// Finding the vendored schema bundle beside the extension binary (task 45.2,
// requirement 20.1).
//
// The Envelope Codec and the sign-in gate load the bundle from `sesh_ai_schemas/` beside
// the binary. What is pinned here: where it is looked for, on both separators; that the
// manifest is what is asked about; that every way of not finding it is a reason naming
// the path; and that the directory name is the one the build places and installs.
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <entry/panel_asset_directory.h>
#include <entry/schema_bundle_directory.h>

using sesh_ai::entry::RegularFileExistence;
using sesh_ai::entry::SchemaBundleDirectoryResolution;
using sesh_ai::entry::resolve_schema_bundle_directory;
using sesh_ai::entry::schema_bundle_directory_name;

namespace {

	// The files that exist, and every path asked about.
	struct RecordingFilesystem {
		std::vector<std::string> existing_files;
		std::vector<std::string> paths_asked_about;

		RegularFileExistence seam()
		{
			return [this](const std::string& file_path) {
				paths_asked_about.push_back(file_path);

				for (const std::string& existing : existing_files) {
					if (existing == file_path) {
						return true;
					}
				}

				return false;
			};
		}
	};

	const std::string installed_binary =
		"/Users/producer/Library/Application Support/REAPER/UserPlugins/reaper_sesh_ai.dylib";
	const std::string installed_schema_directory =
		"/Users/producer/Library/Application Support/REAPER/UserPlugins/sesh_ai_schemas";

}

TEST_CASE("the schema bundle is sesh_ai_schemas beside the extension binary", "[entry][schema_bundle_directory]")
{
	RecordingFilesystem filesystem;
	filesystem.existing_files.push_back(installed_schema_directory + "/MANIFEST.json");

	const SchemaBundleDirectoryResolution resolution =
		resolve_schema_bundle_directory(installed_binary, filesystem.seam());

	CHECK(resolution.found);
	CHECK(resolution.schema_directory == installed_schema_directory);
	CHECK(resolution.unavailable_reason.empty());
	CHECK(filesystem.paths_asked_about == std::vector<std::string>{installed_schema_directory + "/MANIFEST.json"});
}

TEST_CASE("a Windows binary path keeps its backslashes", "[entry][schema_bundle_directory]")
{
	const std::string windows_binary = "C:\\Users\\producer\\AppData\\Roaming\\REAPER\\UserPlugins\\reaper_sesh_ai.dll";
	const std::string windows_directory = "C:\\Users\\producer\\AppData\\Roaming\\REAPER\\UserPlugins\\sesh_ai_schemas";

	RecordingFilesystem filesystem;
	filesystem.existing_files.push_back(windows_directory + "\\MANIFEST.json");

	const SchemaBundleDirectoryResolution resolution =
		resolve_schema_bundle_directory(windows_binary, filesystem.seam());

	CHECK(resolution.found);
	CHECK(resolution.schema_directory == windows_directory);
}

TEST_CASE("a missing bundle is a reason naming the manifest that was looked for", "[entry][schema_bundle_directory]")
{
	RecordingFilesystem filesystem;

	const SchemaBundleDirectoryResolution resolution =
		resolve_schema_bundle_directory(installed_binary, filesystem.seam());

	CHECK_FALSE(resolution.found);
	CHECK(resolution.schema_directory == installed_schema_directory);
	CHECK(resolution.unavailable_reason.find(installed_schema_directory + "/MANIFEST.json") != std::string::npos);
}

TEST_CASE("no binary path, or one naming no directory, asks the filesystem nothing", "[entry][schema_bundle_directory]")
{
	RecordingFilesystem filesystem;

	const SchemaBundleDirectoryResolution no_path = resolve_schema_bundle_directory("", filesystem.seam());
	const SchemaBundleDirectoryResolution no_directory =
		resolve_schema_bundle_directory("reaper_sesh_ai.dylib", filesystem.seam());

	CHECK_FALSE(no_path.found);
	CHECK_FALSE(no_path.unavailable_reason.empty());
	CHECK_FALSE(no_directory.found);
	CHECK(no_directory.unavailable_reason.find("reaper_sesh_ai.dylib") != std::string::npos);
	CHECK(filesystem.paths_asked_about.empty());
}

TEST_CASE("the directory name is the one the build places and installs", "[entry][schema_bundle_directory]")
{
	CHECK(schema_bundle_directory_name == std::string_view{SESH_AI_SCHEMA_BUNDLE_DIRECTORY_NAME});
}
