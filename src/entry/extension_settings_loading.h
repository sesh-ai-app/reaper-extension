// Loading the Extension Settings at load: where the settings file is, reading it once,
// and the line written when anything is wrong (task 38.2, requirements 28.1, 28.3, 28.6,
// 28.7, design "Extension Settings").
//
// `entry/extension_settings.h` decides what the six settings resolve to. This header is
// the part around it that has branches: building `<REAPER resource path>/Sesh AI/
// settings.json` from whatever `GetResourcePath` returned, handing the reader that path
// at most once, and building the log line. The three platform calls (`GetResourcePath`,
// opening the file, the environment) are `entry/extension_settings_sources.h`, behind
// seams, so everything here runs in the Catch2 suite with no REAPER and no filesystem.
//
// ---------------------------------------------------------------------------
// Read-only, by construction
//
// The only thing this header does with the file is pass its path to a reader that
// returns text or nothing. There is no seam for writing it, creating it or its
// `Sesh AI` directory, renaming it, or deleting it, and none in the adapter either
// (requirement 28.6). So no code path exists by which a token could reach the file.
//
// ---------------------------------------------------------------------------
// The log line names, never quotes
//
// It carries each problem's setting name and kind and the full path that was looked for,
// and no resolved value. The values are not secret (decision D1), but a line that
// echoed them would make the log a place a misplaced token could be copied to, and the
// name and kind are what a developer needs to fix it. The path is written whether or not
// the file exists, because "there was no file where I thought" is the commonest cause.
#ifndef SESH_AI_ENTRY_EXTENSION_SETTINGS_LOADING_H
#define SESH_AI_ENTRY_EXTENSION_SETTINGS_LOADING_H

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <auth/authorization_request.h>
#include <entry/extension_log.h>
#include <entry/extension_settings.h>

namespace sesh_ai::entry {

	inline constexpr std::string_view settings_directory_name{"Sesh AI"};
	inline constexpr std::string_view settings_file_name{"settings.json"};

	// Reads a file's whole text, opened read-only, or returns empty when it does not
	// exist, is not a regular file, or could not be opened or read. A seam, because the
	// suite has no REAPER resource path to look in;
	// `entry/extension_settings_sources.cpp` is the real one.
	using SettingsFileTextReader = std::function<std::optional<std::string>(const std::string& file_path)>;

	// `<resource path>/Sesh AI/settings.json`, or empty when REAPER gave no resource path.
	//
	// The separator follows the resource path: backslashes when it uses only those, as
	// `GetResourcePath` does on Windows, and forward slashes otherwise, so the logged path
	// reads as the producer would type it. Trailing separators on the resource path are
	// dropped so the join never doubles one.
	inline std::string settings_file_path_for_resource_path(std::string_view resource_path)
	{
		if (resource_path.empty()) {
			return std::string{};
		}

		const bool uses_only_backslashes = resource_path.find('\\') != std::string_view::npos
			&& resource_path.find('/') == std::string_view::npos;
		const char separator = uses_only_backslashes ? '\\' : '/';

		std::size_t kept_length = resource_path.size();

		while (kept_length > 0
			&& (resource_path[kept_length - 1] == '/' || resource_path[kept_length - 1] == '\\')) {
			--kept_length;
		}

		std::string settings_file_path{resource_path.substr(0, kept_length)};
		settings_file_path.push_back(separator);
		settings_file_path.append(settings_directory_name);
		settings_file_path.push_back(separator);
		settings_file_path.append(settings_file_name);

		return settings_file_path;
	}

	// What load produced: the resolution, and the path that was looked for, kept for the
	// log line. The path is empty when REAPER gave no resource path, in which case no file
	// was opened.
	struct LoadedExtensionSettings {
		ResolvedExtensionSettings resolved;
		std::string settings_file_path;
	};

	// Resolves the six settings once (requirement 28.1): builds the path, asks the reader
	// for its text at most once, and hands the text, or the fact that there was none, to
	// the resolver. With no resource path there is nothing to read, which is the same
	// outcome as a file that could not be opened (requirement 28.7).
	//
	// `Document` is `nlohmann::json` in the extension, for the reason
	// `entry/extension_settings.h` gives.
	template <typename Document>
	LoadedExtensionSettings load_extension_settings(
		const auth::configuration_lookup& environment_lookup,
		std::string_view resource_path,
		const SettingsFileTextReader& read_settings_file_text
	)
	{
		LoadedExtensionSettings loaded;
		loaded.settings_file_path = settings_file_path_for_resource_path(resource_path);

		std::optional<std::string> settings_file_text;

		if (!loaded.settings_file_path.empty() && read_settings_file_text) {
			settings_file_text = read_settings_file_text(loaded.settings_file_path);
		}

		loaded.resolved = resolve_extension_settings_from_text<Document>(environment_lookup, settings_file_text);

		return loaded;
	}

	// The one line requirement 28.3 asks for, naming every problem and the path. Built
	// only from setting names, kinds, and the path; the resolved values are not an input.
	inline std::string extension_settings_problems_log_line(
		const std::vector<SettingProblem>& problems,
		std::string_view settings_file_path
	)
	{
		std::string line{"Sesh AI is not configured, so it will not sign in or connect in this REAPER session. "};
		line.append(problems.size() == 1 ? "Setting problem: " : "Setting problems: ");

		bool first_problem = true;

		for (const SettingProblem& problem : problems) {
			if (!first_problem) {
				line.append("; ");
			}

			first_problem = false;

			if (problem.kind == SettingProblemKind::malformed_settings_file) {
				line.append("the settings file is malformed (");
				line.append(setting_problem_kind_wire_name(problem.kind));
				line.append("), so no value was taken from it");
				continue;
			}

			line.append(problem.setting_name);
			line.append(" is ");
			line.append(setting_problem_kind_wire_name(problem.kind));
		}

		line.append(". ");

		if (settings_file_path.empty()) {
			line.append(
				"No settings file was looked for: REAPER did not report its resource path, so only "
				"environment variables and built-in defaults were used."
			);

			return line;
		}

		line.append("Settings file looked for: '");
		line.append(settings_file_path);
		line.append("'. An environment variable of the same name overrides a key in that file.");

		return line;
	}

	// Writes requirement 28.3's line when any problem was reported, and nothing
	// otherwise. True when a line was written.
	inline bool log_extension_settings_problems(const LoadedExtensionSettings& loaded, ExtensionLog& log)
	{
		if (loaded.resolved.configured()) {
			return false;
		}

		log.write(
			LogSeverity::warning,
			extension_settings_problems_log_line(loaded.resolved.problems, loaded.settings_file_path)
		);

		return true;
	}

}

#endif
