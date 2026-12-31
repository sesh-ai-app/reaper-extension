// The REAPER half of `entry/extension_settings_sources.h` (task 38.2, requirements 28.1,
// 28.6, 28.7): `GetResourcePath`, and the three sources put together.
//
// `GetResourcePath` is resolved through the registration table's `GetFunc` rather than
// through `REAPERAPI_IMPLEMENT`, for the reasons `entry/plugin_entry.cpp` gives, and is
// called once per call of `load_extension_settings_from_reaper`, which the plugin entry
// makes once at load on the main thread.
//
// Project headers and nlohmann/json come before `reaper_sdk.h`, as its file comment asks.

#include <entry/extension_settings_sources.h>

#include <string>

#include <nlohmann/json.hpp>

#include <entry/extension_settings_loading.h>

#include <reaper_sdk.h>

namespace sesh_ai::entry {

	std::string reaper_resource_path(reaper_plugin_info_t* plugin_info)
	{
		if (plugin_info == nullptr || plugin_info->GetFunc == nullptr) {
			return {};
		}

		using GetResourcePathFunction = const char* (*)();

		// GetFunc returns void*, so the function pointer has to be cast back. Null for a
		// REAPER build that does not have the function.
		void* const resolved = plugin_info->GetFunc("GetResourcePath");

		if (resolved == nullptr) {
			return {};
		}

		const auto get_resource_path = reinterpret_cast<GetResourcePathFunction>(resolved);
		const char* const resource_path = get_resource_path();

		if (resource_path == nullptr) {
			return {};
		}

		return resource_path;
	}

	LoadedExtensionSettings load_extension_settings_from_reaper(reaper_plugin_info_t* plugin_info)
	{
		return load_extension_settings<nlohmann::json>(
			process_environment_lookup(),
			reaper_resource_path(plugin_info),
			read_settings_file_text_read_only
		);
	}

}
