// The file and environment halves of `entry/extension_settings_sources.h` (task 38.2,
// requirements 28.6, 28.7).
//
// Neither is in the REAPER C API, and this file includes neither the SDK nor a JSON
// library. `GetResourcePath` and the composition of the three sources are in
// `entry/reaper_resource_path.cpp`.
//
// ---------------------------------------------------------------------------
// Read-only
//
// The file is opened with `std::ios::in | std::ios::binary` and nothing else, once per
// call, and closed when the stream goes out of scope. Nothing here creates, writes,
// renames, or deletes it or its directory (requirement 28.6). A path that names a
// directory, or nothing, is "could not be opened", which the resolver treats as no file
// and no problem (requirement 28.7).
//
// UTF-8 paths, as everywhere else in the extension. On Windows the path is widened and
// handed to `std::filesystem::path` as UTF-16, because the narrow constructor would read
// it in the ANSI code page; `std::filesystem::u8path` is the portable spelling and is
// deprecated in C++20. Elsewhere a `std::string` path is already the native encoding.

#include <entry/extension_settings_sources.h>

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

#ifdef _WIN32
	#ifndef NOMINMAX
		#define NOMINMAX
	#endif
	#include <windows.h>
#else
	#include <cstdlib>
#endif

namespace {

#ifdef _WIN32

	std::wstring wide_from_utf8(std::string_view utf8)
	{
		if (utf8.empty()) {
			return {};
		}

		const int utf8_length = static_cast<int>(utf8.size());
		const int wide_length =
			MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), utf8_length, nullptr, 0);

		if (wide_length <= 0) {
			return {};
		}

		std::wstring wide(static_cast<std::size_t>(wide_length), L'\0');
		MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), utf8_length, &wide[0], wide_length);

		return wide;
	}

	std::string utf8_from_wide(const std::wstring& wide)
	{
		if (wide.empty()) {
			return {};
		}

		const int wide_length = static_cast<int>(wide.size());
		const int utf8_length =
			WideCharToMultiByte(CP_UTF8, 0, wide.data(), wide_length, nullptr, 0, nullptr, nullptr);

		if (utf8_length <= 0) {
			return {};
		}

		std::string utf8(static_cast<std::size_t>(utf8_length), '\0');
		WideCharToMultiByte(CP_UTF8, 0, wide.data(), wide_length, &utf8[0], utf8_length, nullptr, nullptr);

		return utf8;
	}

#endif

	std::optional<std::filesystem::path> native_path_from_utf8(const std::string& utf8_path)
	{
		if (utf8_path.empty()) {
			return std::nullopt;
		}

#ifdef _WIN32
		const std::wstring wide_path = wide_from_utf8(utf8_path);

		if (wide_path.empty()) {
			return std::nullopt;
		}

		return std::filesystem::path{wide_path};
#else
		return std::filesystem::path{utf8_path};
#endif
	}

	std::optional<std::string> environment_variable(std::string_view name)
	{
#ifdef _WIN32
		// `GetEnvironmentVariableW` rather than `getenv`, which MSVC deprecates and which
		// answers in the ANSI code page. The size call reports the length including the
		// terminator, and zero for a variable that is not set or is set to empty; the
		// resolver treats both as no value.
		const std::wstring wide_name = wide_from_utf8(name);

		if (wide_name.empty()) {
			return std::nullopt;
		}

		const DWORD required_length = GetEnvironmentVariableW(wide_name.c_str(), nullptr, 0);

		if (required_length == 0) {
			return std::nullopt;
		}

		std::wstring wide_value(static_cast<std::size_t>(required_length), L'\0');
		const DWORD copied_length = GetEnvironmentVariableW(wide_name.c_str(), &wide_value[0], required_length);

		if (copied_length == 0 || copied_length >= required_length) {
			return std::nullopt;
		}

		wide_value.resize(copied_length);

		return utf8_from_wide(wide_value);
#else
		// Called on the main thread at load, before the Network Worker exists, so nothing
		// in the extension is changing the environment at the same time.
		const std::string terminated_name{name};
		const char* const value = std::getenv(terminated_name.c_str());

		if (value == nullptr) {
			return std::nullopt;
		}

		return std::string{value};
#endif
	}

}

namespace sesh_ai::entry {

	std::optional<std::string> read_settings_file_text_read_only(const std::string& file_path)
	{
		const std::optional<std::filesystem::path> native_path = native_path_from_utf8(file_path);

		if (!native_path.has_value()) {
			return std::nullopt;
		}

		// Inspecting the path changes nothing. It is here because a directory can be
		// "opened" as a stream on some platforms and then reads as empty text, which the
		// resolver would report as a malformed file.
		std::error_code status_error;

		if (!std::filesystem::is_regular_file(*native_path, status_error) || status_error) {
			return std::nullopt;
		}

		std::ifstream settings_file{*native_path, std::ios::in | std::ios::binary};

		if (!settings_file.is_open()) {
			return std::nullopt;
		}

		std::string text{std::istreambuf_iterator<char>{settings_file}, std::istreambuf_iterator<char>{}};

		if (settings_file.bad()) {
			return std::nullopt;
		}

		return text;
	}

	auth::configuration_lookup process_environment_lookup()
	{
		return [](std::string_view key) -> std::optional<std::string> {
			return environment_variable(key);
		};
	}

}
