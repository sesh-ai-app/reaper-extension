// The operating system side of `ui/cef_root_cache_directory.h`.
//
// Header-only, like `auth/platform_secure_random.h` and for the same reason: the suite
// compiles no `*.cpp` under src/, and this is the part whose behaviour is worth running
// for real. tests/ui/cef_root_cache_directory_test.cpp drives it in a scratch directory
// on whichever platform the suite is built for.
//
//   temporary directory   std::filesystem::temp_directory_path: `$TMPDIR` (per user on
//                         macOS), `/tmp` or `$TMPDIR` on Linux, `GetTempPathW` on
//                         Windows (per user)
//   private directory     mkdir(2) with mode 0700, then chmod(2) to 0700 so the umask
//                         cannot leave it unwritable. Windows: CreateDirectoryW, which
//                         inherits the per-user temporary directory's ACL
//   ownership             lstat(2): a directory, not a link, and st_uid is the
//                         effective user. Windows: a directory and not a reparse point
//   removal               std::filesystem::remove_all, which removes links rather than
//                         following them
//   process running       kill(pid, 0), where EPERM still means running. Windows:
//                         OpenProcess and GetExitCodeProcess. Any answer other than a
//                         definite "no such process" counts as running, so a directory
//                         is only removed when its process is known to be gone
//   random suffix         `PlatformSecureRandomSource`, the operating system's CSPRNG

#ifndef SESH_AI_UI_PLATFORM_CEF_ROOT_CACHE_FILESYSTEM_H
#define SESH_AI_UI_PLATFORM_CEF_ROOT_CACHE_FILESYSTEM_H

#include <auth/platform_secure_random.h>
#include <ui/cef_root_cache_directory.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

#if defined(_WIN32)
	// `auth/platform_secure_random.h` has already included <windows.h>, with
	// WIN32_LEAN_AND_MEAN and NOMINMAX.
#else
	#include <cerrno>
	#include <climits>
	#include <signal.h>
	#include <sys/stat.h>
	#include <sys/types.h>
	#include <unistd.h>
#endif

namespace sesh_ai::ui {

	namespace platform_cef_root_cache_detail {

		inline std::string path_to_string(const std::filesystem::path& path)
		{
#if defined(_WIN32)
			// UTF-8, which is what CefString's FromString expects. `u8string` is a
			// `std::string` in C++17 and a `std::u8string` in C++20; the suite builds at
			// the first and the extension at the second, and this reads both.
			const auto utf8 = path.u8string();
			return std::string{utf8.begin(), utf8.end()};
#else
			return path.string();
#endif
		}

		inline std::filesystem::path path_from_string(const std::string& path)
		{
#if defined(_WIN32) && defined(__cpp_char8_t)
			return std::filesystem::path{std::u8string{path.begin(), path.end()}};
#elif defined(_WIN32)
			return std::filesystem::u8path(path);
#else
			return std::filesystem::path{path};
#endif
		}

		inline bool is_directory_owned_by_current_user(const std::filesystem::path& path)
		{
#if defined(_WIN32)
			const DWORD attributes = ::GetFileAttributesW(path.c_str());

			if (attributes == INVALID_FILE_ATTRIBUTES) {
				return false;
			}

			return (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0
				&& (attributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0;
#else
			struct stat status {};

			if (::lstat(path.c_str(), &status) != 0) {
				return false;
			}

			return S_ISDIR(status.st_mode) && status.st_uid == ::geteuid();
#endif
		}

	}

	inline CefRootCacheFilesystem platform_cef_root_cache_filesystem()
	{
		namespace detail = platform_cef_root_cache_detail;

		CefRootCacheFilesystem filesystem;

		filesystem.temporary_directory = [] {
			std::error_code error;
			const std::filesystem::path directory = std::filesystem::temp_directory_path(error);

			if (error || directory.empty() || !directory.is_absolute()) {
				return std::string{};
			}

			return detail::path_to_string(directory);
		};

		filesystem.list_entries = [](const std::string& parent) {
			std::vector<CefRootCacheDirectoryEntry> entries;
			std::error_code error;
			std::filesystem::directory_iterator iterator{detail::path_from_string(parent), error};

			if (error) {
				return entries;
			}

			for (const std::filesystem::directory_entry& entry : iterator) {
				const std::string name = detail::path_to_string(entry.path().filename());

				if (name.compare(0, cef_root_cache_directory_prefix.size(), cef_root_cache_directory_prefix) != 0) {
					continue;
				}

				CefRootCacheDirectoryEntry listed;
				listed.name = name;
				listed.is_directory_owned_by_current_user = detail::is_directory_owned_by_current_user(entry.path());
				entries.push_back(std::move(listed));
			}

			return entries;
		};

		filesystem.create_private_directory = [](const std::string& path) {
#if defined(_WIN32)
			return ::CreateDirectoryW(detail::path_from_string(path).c_str(), nullptr) != 0;
#else
			if (::mkdir(path.c_str(), S_IRWXU) != 0) {
				return false;
			}

			return ::chmod(path.c_str(), S_IRWXU) == 0;
#endif
		};

		filesystem.remove_directory_tree = [](const std::string& path) {
			std::error_code error;
			const std::filesystem::path directory = detail::path_from_string(path);
			std::filesystem::remove_all(directory, error);

			if (error) {
				return false;
			}

			return !std::filesystem::exists(std::filesystem::symlink_status(directory, error));
		};

		filesystem.process_is_running = [](std::uint64_t process_identifier) {
#if defined(_WIN32)
			if (process_identifier > 0xffffffffu) {
				return true;
			}

			const HANDLE process = ::OpenProcess(
				PROCESS_QUERY_LIMITED_INFORMATION,
				FALSE,
				static_cast<DWORD>(process_identifier)
			);

			if (process == nullptr) {
				// Access denied means there is a process to deny access to. An identifier
				// with no process is ERROR_INVALID_PARAMETER.
				return ::GetLastError() != ERROR_INVALID_PARAMETER;
			}

			DWORD exit_code = 0;
			const bool still_active = ::GetExitCodeProcess(process, &exit_code) == 0 || exit_code == STILL_ACTIVE;
			::CloseHandle(process);
			return still_active;
#else
			if (process_identifier == 0 || process_identifier > static_cast<std::uint64_t>(INT_MAX)) {
				return true;
			}

			if (::kill(static_cast<pid_t>(process_identifier), 0) == 0) {
				return true;
			}

			return errno != ESRCH;
#endif
		};

		filesystem.current_process_identifier = []() -> std::uint64_t {
#if defined(_WIN32)
			return static_cast<std::uint64_t>(::GetCurrentProcessId());
#else
			return static_cast<std::uint64_t>(::getpid());
#endif
		};

		filesystem.random_suffix = []() -> std::optional<std::string> {
			std::array<unsigned char, cef_root_cache_directory_random_suffix_length / 2> bytes{};
			auth::PlatformSecureRandomSource random_source;

			if (!random_source.fill_random_bytes(bytes.data(), bytes.size())) {
				return std::nullopt;
			}

			return hex_encode_random_bytes(bytes.data(), bytes.size());
		};

		return filesystem;
	}

}

#endif
