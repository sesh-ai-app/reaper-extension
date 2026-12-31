// Examples for keeping AppKit exceptions non-fatal after `CefInitialize`
// (`ui/application_exception_handling.h`). macOS only; `tests/CMakeLists.txt` adds this
// file on macOS alone.
//
// YES is registered the way Chromium's `InitializeMac()` registers it, so the helper has
// to override a registration rather than a value in the test's application domain. Both
// are in the registration domain, which lives in memory only, so nothing persists after
// the suite exits.

#include <catch2/catch_test_macros.hpp>

#include <ui/application_exception_handling.h>

#import <Foundation/Foundation.h>

namespace {

	bool crash_on_exceptions_reads_as_yes()
	{
		@autoreleasepool {
			NSString* const key = [NSString stringWithUTF8String:sesh_ai::ui::crash_on_exceptions_user_default_name];

			return [NSUserDefaults.standardUserDefaults boolForKey:key] == YES;
		}
	}

	void register_crash_on_exceptions_as_chromium_does()
	{
		@autoreleasepool {
			NSString* const key = [NSString stringWithUTF8String:sesh_ai::ui::crash_on_exceptions_user_default_name];

			[NSUserDefaults.standardUserDefaults registerDefaults:@{key: @YES}];
		}
	}

}

TEST_CASE("application exception handling: a registered YES reads as NO afterwards", "[ui][application_exception_handling][macos]")
{
	register_crash_on_exceptions_as_chromium_does();
	REQUIRE(crash_on_exceptions_reads_as_yes());

	sesh_ai::ui::register_non_fatal_application_exceptions();

	CHECK_FALSE(crash_on_exceptions_reads_as_yes());
}
