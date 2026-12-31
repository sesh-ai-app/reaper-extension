// CEF's root cache directory, one per load (requirements 1.2, 17.7, 26.7).
//
// `CefSettings::root_cache_path` is where Chromium keeps everything that is not a
// profile's own data, and the parent of any profile that is. Left empty, CEF uses a
// default shared by every CEF application on the machine: `~/Library/Application
// Support/CEF/User Data` on macOS, `~/.config/cef_user_data` on Linux, and
// `AppData\Local\CEF\User Data` on Windows (`GetDefaultUserDataDirectory` in
// libcef/common/resource_util.cc at the pinned commit, g564dd6c). Two problems follow:
//
//   - **The process singleton.** Since CEF 120 a lock keyed on that directory stops a
//     second process from initializing CEF over the same one (include/internal/
//     cef_types.h, `root_cache_path`). A second REAPER, or any other CEF application on
//     the default, would collide with this extension.
//   - **Persistent data in a shared place.** Even with the profile in memory, CEF keeps
//     data here (below), and a default under `~/Library/Application Support` also sends
//     the disk cache of the primary profile to `~/Library/Caches/CEF/User Data`
//     (`GetUserCacheDirectory` in chrome/common/chrome_paths_mac.mm at 154.0.8037.58).
//
// So each load gets a fresh directory under the operating system's temporary directory,
// named `sesh-ai-cef-<process id>-<16 hex digits>` and created with mode 0700 on macOS
// and Linux. CEF is told it as `root_cache_path`, and it is removed after `CefShutdown`,
// in teardown step four (requirement 1.2's "shut down CEF"). The profile itself stays
// in memory: `CefSettings::cache_path` is empty (`ui/cef_browser_host.h`).
//
// ---------------------------------------------------------------------------
// What CEF writes here
//
// From the CEF source at g564dd6c. `OverrideUserDataDir` (libcef/common/resource_util.cc)
// makes `root_cache_path` Chromium's `DIR_USER_DATA` and also its `DIR_CRASH_DUMPS`, and
// puts `DIR_APP_DICTIONARIES` at `<root>/Dictionaries`. Under `DIR_USER_DATA` Chromium
// keeps `Local State` and the process singleton's lock. With `cache_path` empty, the
// browser's profile is an off-the-record profile whose parent is the primary disk
// profile, `<root>/Default` (`ChromeBrowserContext::InitializeAsync` and
// `GetPrimaryUserProfile` in libcef/browser/chrome/chrome_browser_context.cc). That
// parent is created even though no browser uses it, and its disk cache stays inside it
// because the root is not under `~/Library/Application Support`. Nothing in that source
// names a persistent location outside the root. Crash dumps are written only when a
// `crash_reporter.cfg` is present, and none ships.
//
// ---------------------------------------------------------------------------
// Leftovers from a crash
//
// A REAPER that crashed never reached teardown, so its directory stays behind. Before
// creating its own, a load removes every `sesh-ai-cef-*` directory in the temporary
// directory whose process is gone. A directory is only removed when all of these hold:
// its name parses, it is a directory and not a link, it belongs to the current user,
// its process ID is not this process's, and no process with that ID is running. A
// running process with that ID — another REAPER, or an unrelated process that reused
// the ID — keeps it. Removal failures are reported once and are not fatal.
//
// ---------------------------------------------------------------------------
// Seams
//
// Everything the operating system answers goes through `CefRootCacheFilesystem`, so the
// suite drives the decisions with recorders. The real implementation is
// `ui/platform_cef_root_cache_filesystem.h`, which the suite also runs against a
// scratch directory.

#ifndef SESH_AI_UI_CEF_ROOT_CACHE_DIRECTORY_H
#define SESH_AI_UI_CEF_ROOT_CACHE_DIRECTORY_H

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sesh_ai::ui {

	inline constexpr std::string_view cef_root_cache_directory_prefix = "sesh-ai-cef-";

	// The length of the random part of the name, in hex digits: 8 bytes of the operating
	// system's CSPRNG. The process ID already separates live instances, so this only has
	// to make the name unguessable and keep a reused process ID from meeting its
	// predecessor's directory.
	inline constexpr std::size_t cef_root_cache_directory_random_suffix_length = 16;

	// The largest process ID a name may carry. A `DWORD` on Windows and a positive
	// `pid_t` elsewhere both fit, and a longer number is not a name this code wrote.
	inline constexpr std::uint64_t cef_root_cache_directory_maximum_process_identifier = 0xffffffffu;

#if defined(_WIN32)
	inline constexpr char cef_root_cache_path_separator = '\\';
#else
	inline constexpr char cef_root_cache_path_separator = '/';
#endif

	// `sesh-ai-cef-<process id>-<suffix>`.
	inline std::string cef_root_cache_directory_name(std::uint64_t process_identifier, std::string_view random_suffix)
	{
		std::string name{cef_root_cache_directory_prefix};
		name.append(std::to_string(process_identifier));
		name.push_back('-');
		name.append(random_suffix);
		return name;
	}

	// The process ID in a name this code would have written, or nothing. Decimal with no
	// leading zero and no sign, between 1 and the maximum above, then `-` and exactly
	// `cef_root_cache_directory_random_suffix_length` lower-case hex digits. Anything
	// else is somebody else's directory and is never touched.
	inline std::optional<std::uint64_t> process_identifier_from_cef_root_cache_directory_name(std::string_view name)
	{
		if (name.substr(0, cef_root_cache_directory_prefix.size()) != cef_root_cache_directory_prefix) {
			return std::nullopt;
		}

		std::string_view rest = name.substr(cef_root_cache_directory_prefix.size());
		const std::size_t separator = rest.find('-');

		if (separator == std::string_view::npos || separator == 0) {
			return std::nullopt;
		}

		const std::string_view digits = rest.substr(0, separator);
		const std::string_view suffix = rest.substr(separator + 1);

		if (digits.front() == '0' || digits.size() > 10) {
			return std::nullopt;
		}

		std::uint64_t process_identifier = 0;

		for (const char digit : digits) {
			if (digit < '0' || digit > '9') {
				return std::nullopt;
			}

			process_identifier = process_identifier * 10 + static_cast<std::uint64_t>(digit - '0');
		}

		if (process_identifier > cef_root_cache_directory_maximum_process_identifier) {
			return std::nullopt;
		}

		if (suffix.size() != cef_root_cache_directory_random_suffix_length) {
			return std::nullopt;
		}

		for (const char character : suffix) {
			const bool decimal_digit = character >= '0' && character <= '9';
			const bool lower_case_hex_letter = character >= 'a' && character <= 'f';

			if (!decimal_digit && !lower_case_hex_letter) {
				return std::nullopt;
			}
		}

		return process_identifier;
	}

	// Lower-case hex, two digits per byte.
	inline std::string hex_encode_random_bytes(const unsigned char* bytes, std::size_t length)
	{
		constexpr char hex_digits[] = "0123456789abcdef";

		std::string encoded;
		encoded.reserve(length * 2);

		for (std::size_t index = 0; index < length; ++index) {
			encoded.push_back(hex_digits[bytes[index] >> 4]);
			encoded.push_back(hex_digits[bytes[index] & 0x0f]);
		}

		return encoded;
	}

	// `parent` and `name` with one separator between them, whether or not `parent`
	// already ends in one. macOS's `$TMPDIR` does, and so does Windows' temporary path.
	inline std::string join_cef_root_cache_path(std::string_view parent, std::string_view name)
	{
		std::string path{parent};

		while (path.size() > 1 && (path.back() == '/' || path.back() == '\\')) {
			path.pop_back();
		}

		if (path.empty() || (path.back() != '/' && path.back() != '\\')) {
			path.push_back(cef_root_cache_path_separator);
		}

		path.append(name);
		return path;
	}

	// One entry of the temporary directory, as the stale-directory decision needs it.
	struct CefRootCacheDirectoryEntry {
		std::string name;

		// A directory, not a symbolic link or a junction, owned by the user this process
		// runs as. On Windows the temporary directory is already per user, so ownership
		// is not checked there and this is "a directory, not a reparse point".
		bool is_directory_owned_by_current_user = false;
	};

	// The names to remove, in the order they were listed.
	inline std::vector<std::string> select_stale_cef_root_cache_directories(
		const std::vector<CefRootCacheDirectoryEntry>& entries,
		std::uint64_t current_process_identifier,
		const std::function<bool(std::uint64_t process_identifier)>& process_is_running)
	{
		std::vector<std::string> stale;

		for (const CefRootCacheDirectoryEntry& entry : entries) {
			if (!entry.is_directory_owned_by_current_user) {
				continue;
			}

			const std::optional<std::uint64_t> process_identifier =
				process_identifier_from_cef_root_cache_directory_name(entry.name);

			if (!process_identifier.has_value() || *process_identifier == current_process_identifier) {
				continue;
			}

			// No answer is not an answer of "gone".
			if (!process_is_running || process_is_running(*process_identifier)) {
				continue;
			}

			stale.push_back(entry.name);
		}

		return stale;
	}

	// What the operating system answers. Every member must be set; the platform one is
	// `platform_cef_root_cache_filesystem()`.
	struct CefRootCacheFilesystem {
		// The directory the per-load directories go in. Empty when there is none.
		std::function<std::string()> temporary_directory;

		// The entries of `parent` whose names start with the prefix. Others may be
		// returned too; the selection ignores them.
		std::function<std::vector<CefRootCacheDirectoryEntry>(const std::string& parent)> list_entries;

		// Creates `path` readable and writable by its owner only. False when it already
		// exists or could not be created: an existing path is never adopted.
		std::function<bool(const std::string& path)> create_private_directory;

		// Removes `path` and everything under it without following links. True when
		// nothing is left at `path`.
		std::function<bool(const std::string& path)> remove_directory_tree;

		std::function<bool(std::uint64_t process_identifier)> process_is_running;

		std::function<std::uint64_t()> current_process_identifier;

		// `cef_root_cache_directory_random_suffix_length` lower-case hex digits, or
		// nothing when the CSPRNG failed.
		std::function<std::optional<std::string>()> random_suffix;
	};

	// The per-load directory: swept and created before `CefInitialize`, removed after
	// `CefShutdown`.
	class CefRootCacheDirectory {
	public:
		explicit CefRootCacheDirectory(CefRootCacheFilesystem filesystem)
			: filesystem_{std::move(filesystem)}
		{
		}

		// Removes stale directories, then creates this load's. False, with
		// `failure_reason()`, when no directory could be created; CEF must then not be
		// initialized, because the fallback is the shared default. A second call after
		// a success does nothing and returns true.
		bool prepare()
		{
			if (!path_.empty()) {
				return true;
			}

			failure_reason_.clear();
			notice_.clear();

			const std::string parent =
				filesystem_.temporary_directory ? filesystem_.temporary_directory() : std::string{};

			if (parent.empty()) {
				failure_reason_ = "there is no temporary directory to keep CEF's data in";
				return false;
			}

			const std::uint64_t own_process_identifier =
				filesystem_.current_process_identifier ? filesystem_.current_process_identifier() : 0;

			remove_stale_directories(parent, own_process_identifier);

			const std::optional<std::string> suffix =
				filesystem_.random_suffix ? filesystem_.random_suffix() : std::nullopt;

			if (!suffix.has_value()) {
				failure_reason_ = "the operating system's random source failed, so CEF's data directory "
					"could not be named";
				return false;
			}

			const std::string path =
				join_cef_root_cache_path(parent, cef_root_cache_directory_name(own_process_identifier, *suffix));

			if (!filesystem_.create_private_directory || !filesystem_.create_private_directory(path)) {
				failure_reason_ = "could not create CEF's data directory '" + path + "'";
				return false;
			}

			path_ = path;
			return true;
		}

		// Empty until `prepare` succeeds, and again after removal.
		const std::string& path() const { return path_; }

		const std::string& failure_reason() const { return failure_reason_; }

		// From `prepare`: stale directories that could not be removed. Empty otherwise.
		const std::string& notice() const { return notice_; }

		// Teardown step four. Runs `shut_down_cef` and only then removes the directory,
		// because CEF holds the singleton lock and its files until `CefShutdown` returns.
		// `shut_down_cef` runs whether or not a directory was prepared. Returns one log
		// line when the removal failed, and empty otherwise. Best effort: a directory
		// left behind is removed by the next load's sweep, once this process is gone.
		std::string shut_down_cef_then_remove(const std::function<void()>& shut_down_cef)
		{
			if (shut_down_cef) {
				shut_down_cef();
			}

			if (path_.empty()) {
				return {};
			}

			const std::string path = std::move(path_);
			path_.clear();

			if (filesystem_.remove_directory_tree && filesystem_.remove_directory_tree(path)) {
				return {};
			}

			return "could not remove CEF's data directory '" + path
				+ "' after shutdown; the next load removes it";
		}

	private:
		void remove_stale_directories(const std::string& parent, std::uint64_t own_process_identifier)
		{
			if (!filesystem_.list_entries) {
				return;
			}

			const std::vector<std::string> stale = select_stale_cef_root_cache_directories(
				filesystem_.list_entries(parent),
				own_process_identifier,
				filesystem_.process_is_running
			);

			std::size_t failures = 0;
			std::string first_failure;

			for (const std::string& name : stale) {
				const std::string path = join_cef_root_cache_path(parent, name);

				if (filesystem_.remove_directory_tree && filesystem_.remove_directory_tree(path)) {
					continue;
				}

				if (failures == 0) {
					first_failure = path;
				}

				++failures;
			}

			if (failures == 0) {
				return;
			}

			notice_ = "could not remove " + std::to_string(failures)
				+ " CEF data director" + (failures == 1 ? "y" : "ies")
				+ " left by an earlier crash, the first '" + first_failure + "'";
		}

		CefRootCacheFilesystem filesystem_;
		std::string path_;
		std::string failure_reason_;
		std::string notice_;
	};

}

#endif
