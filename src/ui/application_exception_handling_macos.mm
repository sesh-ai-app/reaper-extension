// The one Foundation call behind `ui/application_exception_handling.h`, which says why the
// extension makes it. macOS only; `CMakeLists.txt` adds this file on macOS alone.
//
// Manual reference counting, like the rest of the build. The dictionary literal is
// autoreleased, so the call has its own pool for callers that have none.

#include <ui/application_exception_handling.h>

#import <Foundation/Foundation.h>

namespace sesh_ai::ui {

	void register_non_fatal_application_exceptions() noexcept
	{
		@try {
			@autoreleasepool {
				NSString* const key = [NSString stringWithUTF8String:crash_on_exceptions_user_default_name];

				// Chromium's `InitializeMac()` registered YES during `CefInitialize`. REAPER's
				// menu code throws AppKit exceptions that must stay logged rather than fatal.
				[NSUserDefaults.standardUserDefaults registerDefaults:@{key: @NO}];
			}
		} @catch (NSException*) {
			// Nothing to do: the default stays as Chromium left it.
		}
	}

}
