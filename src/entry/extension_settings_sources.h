// The platform calls behind the Extension Settings (task 38.2, requirements 28.1, 28.6,
// 28.7).
//
// Three of them: REAPER's resource path, the settings file's text, and the process
// environment. Declared without any platform header or the SDK, the same split as
// `entry/extension_binary_location.h`. What the answers mean, the path built from the
// resource path and the line written about the result, is decided in
// `entry/extension_settings_loading.h`, where the suite can reach it.
//
// `entry/reaper_resource_path.cpp` is the one file here that includes the SDK, for
// `GetResourcePath`. `entry/extension_settings_sources.cpp` reads the file and the
// environment and includes neither the SDK nor a JSON library.
//
// Nothing declared here, or defined behind it, creates, writes, renames, or deletes the
// settings file or its `Sesh AI` directory (requirement 28.6).
#ifndef SESH_AI_ENTRY_EXTENSION_SETTINGS_SOURCES_H
#define SESH_AI_ENTRY_EXTENSION_SETTINGS_SOURCES_H

#include <optional>
#include <string>

#include <auth/authorization_request.h>
#include <entry/extension_settings_loading.h>

// Defined by the SDK as `typedef struct reaper_plugin_info_t { ... }
// reaper_plugin_info_t;`. See `entry/reaper_timer_registrar.h`.
struct reaper_plugin_info_t;

namespace sesh_ai::entry {

	// REAPER's resource path, UTF-8 encoded, from `GetResourcePath` resolved through the
	// registration table's `GetFunc`. Empty when the table, the function, or its answer is
	// missing. A REAPER API call, so main thread only (requirement 22.3).
	std::string reaper_resource_path(reaper_plugin_info_t* plugin_info);

	// The whole text of the regular file at a UTF-8 path, opened for reading only, or
	// empty when it does not exist, is not a regular file, or could not be opened or read
	// to the end. The `SettingsFileTextReader` the extension uses.
	std::optional<std::string> read_settings_file_text_read_only(const std::string& file_path);

	// The process environment as a `configuration_lookup`. Empty for a variable that is
	// not set; an empty value is returned as is, and the resolver falls through on it.
	auth::configuration_lookup process_environment_lookup();

	// The adapter in one call, for the plugin entry at load, on the main thread, once
	// (requirement 28.1): `GetResourcePath` once, the settings file read at most once,
	// the environment, resolved with `nlohmann::json`.
	LoadedExtensionSettings load_extension_settings_from_reaper(reaper_plugin_info_t* plugin_info);

}

#endif
