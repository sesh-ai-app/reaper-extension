// CEF's per-load root cache directory (requirements 1.2, 17.7, 26.7).
//
// The decisions are driven through `CefRootCacheFilesystem` with recorders: the name,
// which leftovers a load removes, that nothing is adopted or shared when creation fails,
// and that the directory goes only after `CefShutdown`. The last test runs the platform
// filesystem for real in a scratch directory, so "created 0700, removed after shutdown,
// a crash's leftover swept" rests on the operating system having done it.

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <ui/cef_root_cache_directory.h>
#include <ui/platform_cef_root_cache_filesystem.h>

#if !defined(_WIN32)
#include <sys/stat.h>
#endif

using sesh_ai::ui::CefRootCacheDirectory;
using sesh_ai::ui::CefRootCacheDirectoryEntry;
using sesh_ai::ui::CefRootCacheFilesystem;
using sesh_ai::ui::cef_root_cache_directory_name;
using sesh_ai::ui::cef_root_cache_path_separator;
using sesh_ai::ui::join_cef_root_cache_path;
using sesh_ai::ui::platform_cef_root_cache_filesystem;
using sesh_ai::ui::process_identifier_from_cef_root_cache_directory_name;
using sesh_ai::ui::select_stale_cef_root_cache_directories;

namespace {

	const std::string suffix = "0123456789abcdef";
	const std::string other_suffix = "fedcba9876543210";
	constexpr std::uint64_t own_process = 4242;
	constexpr std::uint64_t running_process = 777;
	constexpr std::uint64_t gone_process = 31337;

	std::string separator()
	{
		return std::string(1, cef_root_cache_path_separator);
	}

	const std::string temporary_directory = cef_root_cache_path_separator == '/' ? "/tmp" : "C:\\Temp";

	std::string in_temporary_directory(const std::string& name)
	{
		return temporary_directory + separator() + name;
	}

	CefRootCacheDirectoryEntry owned(const std::string& name)
	{
		return CefRootCacheDirectoryEntry{name, true};
	}

	// Every operating-system answer, recorded in the order it was asked for.
	struct recording_filesystem {
		std::vector<std::string> calls;
		std::vector<CefRootCacheDirectoryEntry> entries;
		std::vector<std::string> paths_that_refuse_removal;
		bool creation_succeeds = true;
		bool has_temporary_directory = true;
		bool random_source_works = true;

		CefRootCacheFilesystem seam()
		{
			CefRootCacheFilesystem filesystem;

			filesystem.temporary_directory = [this] {
				return has_temporary_directory ? temporary_directory : std::string{};
			};
			filesystem.list_entries = [this](const std::string& parent) {
				calls.push_back("list " + parent);
				return entries;
			};
			filesystem.create_private_directory = [this](const std::string& path) {
				calls.push_back("create " + path);
				return creation_succeeds;
			};
			filesystem.remove_directory_tree = [this](const std::string& path) {
				calls.push_back("remove " + path);

				for (const std::string& refusing : paths_that_refuse_removal) {
					if (refusing == path) {
						return false;
					}
				}

				return true;
			};
			filesystem.process_is_running = [](std::uint64_t process_identifier) {
				return process_identifier == running_process || process_identifier == own_process;
			};
			filesystem.current_process_identifier = [] { return own_process; };
			filesystem.random_suffix = [this]() -> std::optional<std::string> {
				if (!random_source_works) {
					return std::nullopt;
				}

				return suffix;
			};

			return filesystem;
		}
	};

}

TEST_CASE("a root cache directory is named for its process and a random suffix", "[ui][cef_root_cache]")
{
	CHECK(cef_root_cache_directory_name(4242, suffix) == "sesh-ai-cef-4242-0123456789abcdef");

	CHECK(process_identifier_from_cef_root_cache_directory_name("sesh-ai-cef-4242-0123456789abcdef") == 4242);
	CHECK(process_identifier_from_cef_root_cache_directory_name("sesh-ai-cef-4294967295-0123456789abcdef")
		== 4294967295u);

	SECTION("anything this code would not have written is somebody else's")
	{
		for (const char* name : {
			"sesh-ai-cef-",
			"sesh-ai-cef-4242",
			"sesh-ai-cef-4242-",
			"sesh-ai-cef--0123456789abcdef",
			"sesh-ai-cef-0-0123456789abcdef",
			"sesh-ai-cef-04242-0123456789abcdef",
			"sesh-ai-cef-+4242-0123456789abcdef",
			"sesh-ai-cef-42a42-0123456789abcdef",
			"sesh-ai-cef-4294967296-0123456789abcdef",
			"sesh-ai-cef-99999999999-0123456789abcdef",
			"sesh-ai-cef-4242-0123456789ABCDEF",
			"sesh-ai-cef-4242-0123456789abcde",
			"sesh-ai-cef-4242-0123456789abcdef0",
			"sesh-ai-cef-4242-0123456789abcdeg",
			"other-cef-4242-0123456789abcdef",
			"Sesh-AI-cef-4242-0123456789abcdef"
		}) {
			INFO(name);
			CHECK_FALSE(process_identifier_from_cef_root_cache_directory_name(name).has_value());
		}
	}
}

TEST_CASE("a root cache path has one separator between parent and name", "[ui][cef_root_cache]")
{
	const std::string expected = temporary_directory + separator() + "name";

	CHECK(join_cef_root_cache_path(temporary_directory, "name") == expected);
	CHECK(join_cef_root_cache_path(temporary_directory + separator(), "name") == expected);
	CHECK(join_cef_root_cache_path(temporary_directory + separator() + separator(), "name") == expected);

	// macOS's `$TMPDIR`, with its trailing slash.
	CHECK(join_cef_root_cache_path("/var/folders/xy/abc/T/", "name") == "/var/folders/xy/abc/T/name");
}

TEST_CASE("only a gone process's own directories are stale", "[ui][cef_root_cache]")
{
	const auto running = [](std::uint64_t process_identifier) {
		return process_identifier == running_process || process_identifier == own_process;
	};

	const std::string gone = cef_root_cache_directory_name(gone_process, suffix);
	const std::string gone_again = cef_root_cache_directory_name(gone_process, other_suffix);
	const std::string live = cef_root_cache_directory_name(running_process, suffix);
	const std::string own = cef_root_cache_directory_name(own_process, other_suffix);

	const std::vector<CefRootCacheDirectoryEntry> entries{
		owned(gone),
		owned(live),
		owned(own),
		// A gone process's name, but a link, or another user's directory.
		CefRootCacheDirectoryEntry{cef_root_cache_directory_name(gone_process + 1, suffix), false},
		owned("sesh-ai-cef-notes"),
		owned("unrelated"),
		owned(gone_again)
	};

	CHECK(select_stale_cef_root_cache_directories(entries, own_process, running)
		== std::vector<std::string>{gone, gone_again});

	SECTION("with no way to ask whether a process runs, nothing is stale")
	{
		CHECK(select_stale_cef_root_cache_directories(entries, own_process, {}).empty());
	}
}

TEST_CASE("preparing sweeps leftovers first, then creates this load's directory", "[ui][cef_root_cache]")
{
	recording_filesystem filesystem;
	const std::string gone = cef_root_cache_directory_name(gone_process, other_suffix);
	const std::string live = cef_root_cache_directory_name(running_process, other_suffix);
	filesystem.entries = {owned(gone), owned(live)};

	CefRootCacheDirectory directory{filesystem.seam()};

	REQUIRE(directory.prepare());

	const std::string expected_path = in_temporary_directory("sesh-ai-cef-4242-" + suffix);

	CHECK(directory.path() == expected_path);
	CHECK(directory.notice().empty());
	CHECK(filesystem.calls == std::vector<std::string>{
		"list " + temporary_directory,
		"remove " + in_temporary_directory(gone),
		"create " + expected_path
	});

	SECTION("a second prepare keeps the same directory and does nothing")
	{
		filesystem.calls.clear();
		REQUIRE(directory.prepare());
		CHECK(directory.path() == expected_path);
		CHECK(filesystem.calls.empty());
	}
}

TEST_CASE("a leftover that will not go is reported once and does not stop the load", "[ui][cef_root_cache]")
{
	recording_filesystem filesystem;
	const std::string first = cef_root_cache_directory_name(gone_process, suffix);
	const std::string second = cef_root_cache_directory_name(gone_process + 1, suffix);
	filesystem.entries = {owned(first), owned(second)};
	filesystem.paths_that_refuse_removal = {in_temporary_directory(first), in_temporary_directory(second)};

	CefRootCacheDirectory directory{filesystem.seam()};

	REQUIRE(directory.prepare());
	CHECK(directory.notice().find("could not remove 2 CEF data directories") != std::string::npos);
	CHECK(directory.notice().find(in_temporary_directory(first)) != std::string::npos);
	CHECK_FALSE(directory.path().empty());
}

TEST_CASE("without a directory of its own, CEF is not given the shared default", "[ui][cef_root_cache]")
{
	recording_filesystem filesystem;

	SECTION("creation fails, including because the path already exists")
	{
		filesystem.creation_succeeds = false;
		CefRootCacheDirectory directory{filesystem.seam()};

		CHECK_FALSE(directory.prepare());
		CHECK(directory.path().empty());
		CHECK(directory.failure_reason().find(in_temporary_directory("sesh-ai-cef-4242-" + suffix))
			!= std::string::npos);
	}

	SECTION("there is no temporary directory")
	{
		filesystem.has_temporary_directory = false;
		CefRootCacheDirectory directory{filesystem.seam()};

		CHECK_FALSE(directory.prepare());
		CHECK(directory.path().empty());
		CHECK_FALSE(directory.failure_reason().empty());
		CHECK(filesystem.calls.empty());
	}

	SECTION("the random source fails")
	{
		filesystem.random_source_works = false;
		CefRootCacheDirectory directory{filesystem.seam()};

		CHECK_FALSE(directory.prepare());
		CHECK(directory.path().empty());
		CHECK(directory.failure_reason().find("random") != std::string::npos);
	}
}

TEST_CASE("the directory is removed only after CEF has shut down", "[ui][cef_root_cache][teardown]")
{
	recording_filesystem filesystem;
	CefRootCacheDirectory directory{filesystem.seam()};
	REQUIRE(directory.prepare());

	const std::string path = directory.path();
	filesystem.calls.clear();

	const std::string notice = directory.shut_down_cef_then_remove([&filesystem] {
		filesystem.calls.push_back("CefShutdown");
	});

	CHECK(notice.empty());
	CHECK(filesystem.calls == std::vector<std::string>{"CefShutdown", "remove " + path});
	CHECK(directory.path().empty());

	SECTION("a second teardown shuts down and removes nothing more")
	{
		filesystem.calls.clear();
		CHECK(directory.shut_down_cef_then_remove([&filesystem] { filesystem.calls.push_back("CefShutdown"); })
			.empty());
		CHECK(filesystem.calls == std::vector<std::string>{"CefShutdown"});
	}
}

TEST_CASE("a directory that will not go after shutdown is one log line", "[ui][cef_root_cache][teardown]")
{
	recording_filesystem filesystem;
	CefRootCacheDirectory directory{filesystem.seam()};
	REQUIRE(directory.prepare());

	const std::string path = directory.path();
	filesystem.paths_that_refuse_removal = {path};

	bool cef_shut_down = false;
	const std::string notice = directory.shut_down_cef_then_remove([&cef_shut_down] { cef_shut_down = true; });

	CHECK(cef_shut_down);
	CHECK(notice.find("'" + path + "'") != std::string::npos);
	CHECK(notice.find('\n') == std::string::npos);
}

TEST_CASE("with no directory prepared, teardown still shuts CEF down", "[ui][cef_root_cache][teardown]")
{
	recording_filesystem filesystem;
	CefRootCacheDirectory directory{filesystem.seam()};

	bool cef_shut_down = false;
	CHECK(directory.shut_down_cef_then_remove([&cef_shut_down] { cef_shut_down = true; }).empty());
	CHECK(cef_shut_down);
	CHECK(filesystem.calls.empty());
}

TEST_CASE("the platform filesystem creates, sweeps and removes for real", "[ui][cef_root_cache][platform]")
{
	namespace fs = std::filesystem;

	CefRootCacheFilesystem filesystem = platform_cef_root_cache_filesystem();

	const std::optional<std::string> random_suffix = filesystem.random_suffix();
	REQUIRE(random_suffix.has_value());
	CHECK(process_identifier_from_cef_root_cache_directory_name(
		cef_root_cache_directory_name(1, *random_suffix)) == 1u);

	const std::string system_temporary_directory = filesystem.temporary_directory();
	REQUIRE_FALSE(system_temporary_directory.empty());

	// A scratch parent, so the sweep sees only what this test put there.
	const fs::path scratch = fs::path{system_temporary_directory}
		/ ("sesh-ai-cef-root-cache-test-" + *random_suffix);
	std::error_code error;
	fs::remove_all(scratch, error);
	REQUIRE(fs::create_directory(scratch));
	filesystem.temporary_directory = [scratch] { return scratch.string(); };

	const std::uint64_t own_process_identifier = filesystem.current_process_identifier();
	CHECK(filesystem.process_is_running(own_process_identifier));

	// Far above any pid_max, and checked rather than assumed.
	std::uint64_t gone_process_identifier = 2000000000;

	while (filesystem.process_is_running(gone_process_identifier)) {
		++gone_process_identifier;
	}

	const fs::path left_by_crash = scratch / cef_root_cache_directory_name(gone_process_identifier, suffix);
	const fs::path own_earlier = scratch / cef_root_cache_directory_name(own_process_identifier, other_suffix);
	const fs::path unrelated = scratch / "sesh-ai-cef-unrelated";
	REQUIRE(fs::create_directories(left_by_crash / "Default"));
	std::ofstream{left_by_crash / "Local State"} << "{}";
	REQUIRE(fs::create_directory(own_earlier));
	REQUIRE(fs::create_directory(unrelated));

	CefRootCacheDirectory directory{filesystem};
	REQUIRE(directory.prepare());

	const fs::path created{directory.path()};
	CHECK(created.parent_path() == scratch);
	CHECK(fs::is_directory(created));
	CHECK(process_identifier_from_cef_root_cache_directory_name(created.filename().string()) == own_process_identifier);

	CHECK_FALSE(fs::exists(left_by_crash));
	CHECK(fs::exists(own_earlier));
	CHECK(fs::exists(unrelated));

#if !defined(_WIN32)
	struct stat status {};
	REQUIRE(::stat(created.c_str(), &status) == 0);
	CHECK((status.st_mode & 0777) == 0700);
#endif

	// An existing path is never adopted.
	CHECK_FALSE(filesystem.create_private_directory(directory.path()));

	// What CEF would have left in it.
	REQUIRE(fs::create_directory(created / "Default"));
	std::ofstream{created / "Default" / "Preferences"} << "{}";

	bool cef_shut_down = false;
	CHECK(directory.shut_down_cef_then_remove([&cef_shut_down] { cef_shut_down = true; }).empty());
	CHECK(cef_shut_down);
	CHECK_FALSE(fs::exists(created));

	fs::remove_all(scratch, error);
	CHECK_FALSE(error);
}
