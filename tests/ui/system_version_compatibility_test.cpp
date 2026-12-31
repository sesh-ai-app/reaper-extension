// Examples for turning macOS's 10.16 compatibility mode off around `CefInitialize`
// (`ui/system_version_compatibility.h`).
//
// The seam is driven by a recorder standing in for `kern.system_version_compat`, so the
// decision is checked on every platform. The sysctl calls themselves are in the macOS
// translation unit, and the last case reaches them on macOS.

#include <optional>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <ui/system_version_compatibility.h>

using sesh_ai::ui::SystemVersionCompatibilityAccess;
using sesh_ai::ui::SystemVersionCompatibilitySuspension;

namespace {

	// One process's sysctl: its current setting, whether reads and writes succeed, and
	// every value written in order.
	struct RecordedSysctl {
		std::optional<int> setting;
		bool writes_succeed = true;
		std::vector<int> writes;

		SystemVersionCompatibilityAccess access()
		{
			SystemVersionCompatibilityAccess result;
			result.read_setting = [this] { return setting; };
			result.write_setting = [this](int value) {
				writes.push_back(value);

				if (!writes_succeed) {
					return false;
				}

				setting = value;
				return true;
			};
			return result;
		}
	};

}

TEST_CASE("system version compatibility: a mode that is on is off during the call and restored after it", "[ui][system_version_compatibility]")
{
	RecordedSysctl sysctl;
	sysctl.setting = 1;

	{
		SystemVersionCompatibilitySuspension suspension{sysctl.access()};

		CHECK(suspension.suspended());
		CHECK(sysctl.setting == 0);

		CHECK(suspension.restore());
		CHECK_FALSE(suspension.suspended());
		CHECK(sysctl.setting == 1);
		CHECK(suspension.notice().empty());
	}

	// Restored once, not again by the destructor.
	CHECK(sysctl.writes == std::vector<int>{0, 1});
}

TEST_CASE("system version compatibility: the destructor restores when restore was never called", "[ui][system_version_compatibility]")
{
	// What an exception out of the call between construction and `restore` looks like.
	RecordedSysctl sysctl;
	sysctl.setting = 1;

	{
		SystemVersionCompatibilitySuspension suspension{sysctl.access()};
		CHECK(sysctl.setting == 0);
	}

	CHECK(sysctl.setting == 1);
	CHECK(sysctl.writes == std::vector<int>{0, 1});
}

TEST_CASE("system version compatibility: a mode that is off is never written", "[ui][system_version_compatibility]")
{
	RecordedSysctl sysctl;
	sysctl.setting = 0;

	{
		SystemVersionCompatibilitySuspension suspension{sysctl.access()};

		CHECK_FALSE(suspension.suspended());
		CHECK(suspension.restore());
		CHECK(suspension.notice().empty());
	}

	CHECK(sysctl.writes.empty());
}

TEST_CASE("system version compatibility: an unreadable sysctl is one notice and no write", "[ui][system_version_compatibility]")
{
	RecordedSysctl sysctl;

	SystemVersionCompatibilitySuspension suspension{sysctl.access()};

	CHECK_FALSE(suspension.suspended());
	CHECK(suspension.notice().find("kern.system_version_compat could not be read") == 0);
	CHECK(sysctl.writes.empty());
}

TEST_CASE("system version compatibility: no access at all is one notice", "[ui][system_version_compatibility]")
{
	SystemVersionCompatibilitySuspension suspension{SystemVersionCompatibilityAccess{}};

	CHECK_FALSE(suspension.suspended());
	CHECK(suspension.restore());
	CHECK(suspension.notice().find("kern.system_version_compat is not available") == 0);
}

TEST_CASE("system version compatibility: a refused write is one notice and nothing to restore", "[ui][system_version_compatibility]")
{
	RecordedSysctl sysctl;
	sysctl.setting = 1;
	sysctl.writes_succeed = false;

	{
		SystemVersionCompatibilitySuspension suspension{sysctl.access()};

		CHECK_FALSE(suspension.suspended());
		CHECK(suspension.notice().find("kern.system_version_compat could not be set to 0") == 0);
	}

	CHECK(sysctl.setting == 1);
	CHECK(sysctl.writes == std::vector<int>{0});
}

TEST_CASE("system version compatibility: a refused restore is reported", "[ui][system_version_compatibility]")
{
	RecordedSysctl sysctl;
	sysctl.setting = 1;

	SystemVersionCompatibilitySuspension suspension{sysctl.access()};
	REQUIRE(suspension.suspended());

	sysctl.writes_succeed = false;

	CHECK_FALSE(suspension.restore());
	CHECK(suspension.notice().find("could not be set back to 1") != std::string::npos);

	// Tried once. A second call has nothing left to restore.
	CHECK(suspension.restore());
	CHECK(sysctl.writes == std::vector<int>{0, 1});
}

#if defined(__APPLE__)
TEST_CASE("system version compatibility: the sysctl reads, and writing its own value back is accepted", "[ui][system_version_compatibility][macos]")
{
	SystemVersionCompatibilityAccess access = sesh_ai::ui::system_version_compatibility_access_for_this_process();

	const std::optional<int> setting = access.read_setting();
	REQUIRE(setting.has_value());

	// The suite is built against a current SDK, so libSystem never turned the mode on.
	CHECK(*setting == 0);

	CHECK(access.write_setting(*setting));
	CHECK(access.read_setting() == setting);
}
#endif
