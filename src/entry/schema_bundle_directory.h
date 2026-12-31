// Where the vendored schema bundle is at runtime, found from where the extension binary
// was loaded (task 45.2, requirements 20.1, 29.4).
//
// The Envelope Codec validates every envelope in both directions against the bundle,
// and `MainThreadSignIn` validates `panel:sign_in` and `view:sign_in_state` against its
// two bridge schemas, so the extension reads the bundle's files when it loads. The
// release archive installs `schemas/` from this repository as `sesh_ai_schemas/` beside
// the binary, and the build places the same copy beside the binary in `bin/`. The files
// are the ones the build verified against `MANIFEST.json` (requirement 20.3), so a
// bundle that fails to load here is a bundle that was not installed with the binary,
// not one that drifted.
//
// Beside the binary for the reasons `entry/panel_asset_directory.h` gives for
// `sesh_ai_ui/`: that is the one directory that is right wherever the producer unpacked
// the archive, and finding it costs no REAPER call.
//
// ---------------------------------------------------------------------------
// Missing is a reported condition
//
// The extension still loads without the bundle. Every envelope is then refused by the
// codec and no sign-in state reaches the panel, so the resolution says what it looked
// for and where, and the plugin entry writes that line at load.

#ifndef SESH_AI_ENTRY_SCHEMA_BUNDLE_DIRECTORY_H
#define SESH_AI_ENTRY_SCHEMA_BUNDLE_DIRECTORY_H

#include <string>
#include <string_view>

#include <entry/panel_asset_directory.h>

namespace sesh_ai::entry {

	// The directory name the release archive gives `schemas/`, beside the binary.
	inline constexpr std::string_view schema_bundle_directory_name{"sesh_ai_schemas"};

	// The file whose presence says the bundle is there. Every bundle has one, and the
	// validator reads the files the manifest lists.
	inline constexpr std::string_view schema_bundle_manifest_file_name{"MANIFEST.json"};

	struct SchemaBundleDirectoryResolution {
		// True only when the manifest is there.
		bool found = false;

		// Where the directory is, or would be. Filled whenever a path could be derived,
		// so the log line can say where it looked.
		std::string schema_directory;

		// Empty when found. Otherwise the line for the log.
		std::string unavailable_reason;
	};

	// Finds `sesh_ai_schemas/` beside the binary at `extension_binary_path`.
	inline SchemaBundleDirectoryResolution resolve_schema_bundle_directory(
		std::string_view extension_binary_path,
		const RegularFileExistence& regular_file_exists)
	{
		SchemaBundleDirectoryResolution resolution;

		if (extension_binary_path.empty()) {
			resolution.unavailable_reason =
				"the extension could not determine where its own binary was loaded from, so it "
				"cannot find the protocol schemas beside it";

			return resolution;
		}

		const std::string_view binary_directory = directory_containing(extension_binary_path);

		if (binary_directory.empty()) {
			resolution.unavailable_reason =
				"the extension binary's path '" + std::string{extension_binary_path}
					+ "' names no directory, so the protocol schemas cannot be found beside it";

			return resolution;
		}

		const char separator = path_separator_used_by(extension_binary_path);

		resolution.schema_directory = std::string{binary_directory};
		resolution.schema_directory.push_back(separator);
		resolution.schema_directory.append(schema_bundle_directory_name);

		std::string manifest_path = resolution.schema_directory;
		manifest_path.push_back(separator);
		manifest_path.append(schema_bundle_manifest_file_name);

		if (!regular_file_exists || !regular_file_exists(manifest_path)) {
			resolution.unavailable_reason =
				"the protocol schemas were not found: '" + manifest_path
					+ "' does not exist. The release archive installs them as "
					+ std::string{schema_bundle_directory_name}
					+ "/ beside the extension binary, and the build places them beside it in bin/";

			return resolution;
		}

		resolution.found = true;

		return resolution;
	}

}

#endif
