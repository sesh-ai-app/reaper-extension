// The child process for tests/ui/application_exception_run_loop_test.mm (task 50.2). macOS
// only; `tests/CMakeLists.txt` builds it as its own executable on macOS alone.
//
// It reproduces the order of events in REAPER's process: the application finishes
// launching, `CefInitialize` later registers `NSApplicationCrashOnExceptions = YES` the
// way Chromium's `InitializeMac()` does, the UI_Host may or may not register NO after it,
// and then an NSException escapes an event that `-[NSApplication run]` dispatches. The
// exception comes out of `-sendEvent:`, the path REAPER's menu exception took. AppKit
// catches it in `-run` and hands it to `-reportException:`, which is where the
// crash-on-exceptions default is read. An exception escaping a block on the main
// dispatch queue would not do for this: libdispatch ends the process on it whatever the
// default says, so the case with the reset would crash too.
//
// The first argument picks the case:
//   --register-non-fatal-application-exceptions  calls the UI_Host's reset after YES
//   --keep-crash-on-exceptions                   skips it (the control case)
//
// Progress goes to standard output one line at a time, written straight to the file
// descriptor so that nothing sits in a buffer when the control case crashes:
//   "crash on exceptions reads YES" or "... NO", just before the exception is raised
//   "exception reported", when AppKit calls -reportException:
//   "second event handled", when the event after the exception arrives
//
// Exit status 0 means the second event was handled and the application stopped. A
// signal means AppKit ended the process. Any other exit status is a fault in this
// program, listed under `ChildProcessExitStatus`.
//
// Headless: the activation policy is prohibited, so the process gets no Dock icon and
// no menu bar, and it opens no windows. Manual reference counting, like the rest of the
// build.
#include <ui/application_exception_handling.h>
#import <AppKit/AppKit.h>
#include <cstring>
#include <unistd.h>
namespace {
	enum ChildProcessExitStatus : int {
		second_event_handled_exit_status = 0,
		unrecognised_argument_exit_status = 2,
		run_returned_without_second_event_exit_status = 3,
	};
	// Plain constants rather than an enumeration, because `NSEvent.subtype` is AppKit's own
	// enumeration type and comparing two enumeration types draws -Wenum-compare.
	constexpr short raise_exception_event_subtype = 1;
	constexpr short stop_application_event_subtype = 2;
	constexpr char register_non_fatal_application_exceptions_argument[] = "--register-non-fatal-application-exceptions";
	constexpr char keep_crash_on_exceptions_argument[] = "--keep-crash-on-exceptions";
	bool should_register_non_fatal_application_exceptions = false;
	bool second_event_was_handled = false;
	void write_progress_line(const char* const line)
	{
		const std::size_t line_length = std::strlen(line);
		(void)write(STDOUT_FILENO, line, line_length);
		(void)write(STDOUT_FILENO, "\n", 1);
	}
	void post_application_defined_event(NSApplication* const application, const short subtype)
	{
		NSEvent* const event = [NSEvent otherEventWithType:NSEventTypeApplicationDefined
			location:NSZeroPoint
			modifierFlags:0
			timestamp:0
			windowNumber:0
			context:nil
			subtype:subtype
			data1:0
			data2:0];
		[application postEvent:event atStart:NO];
	}
}
// Raises from inside event dispatch and records AppKit's report. `-reportException:`
// calls the superclass first, so AppKit's own handling, including the crash when the
// default reads YES, is what runs.
@interface SeshAIApplicationExceptionTestApplication : NSApplication
@end
@implementation SeshAIApplicationExceptionTestApplication
- (void)sendEvent:(NSEvent*)event
{
	if (event.type == NSEventTypeApplicationDefined && static_cast<short>(event.subtype) == raise_exception_event_subtype) {
		[NSException raise:@"SeshAIApplicationExceptionTest" format:@"Raised from -sendEvent: by the run-loop test"];
	}
	if (event.type == NSEventTypeApplicationDefined && static_cast<short>(event.subtype) == stop_application_event_subtype) {
		second_event_was_handled = true;
		write_progress_line("second event handled");
		[self stop:nil];
		return;
	}
	[super sendEvent:event];
}
- (void)reportException:(NSException*)exception
{
	write_progress_line("exception reported");
	[super reportException:exception];
}
@end
// Does the registrations once launching has finished, the same order as in REAPER, so
// AppKit has to read the default when it reports the exception and not only at launch.
// Both events are posted together: the second is queued behind the first, so it is only
// handled if the process survives the first.
@interface SeshAIApplicationExceptionTestDelegate : NSObject <NSApplicationDelegate>
@end
@implementation SeshAIApplicationExceptionTestDelegate
- (void)applicationDidFinishLaunching:(NSNotification*)notification
{
	(void)notification;
	NSString* const key = [NSString stringWithUTF8String:sesh_ai::ui::crash_on_exceptions_user_default_name];
	[NSUserDefaults.standardUserDefaults registerDefaults:@{key: @YES}];
	if (should_register_non_fatal_application_exceptions) {
		sesh_ai::ui::register_non_fatal_application_exceptions();
	}
	const bool crash_on_exceptions_reads_yes = [NSUserDefaults.standardUserDefaults boolForKey:key] == YES;
	write_progress_line(crash_on_exceptions_reads_yes ? "crash on exceptions reads YES" : "crash on exceptions reads NO");
	post_application_defined_event(NSApp, raise_exception_event_subtype);
	post_application_defined_event(NSApp, stop_application_event_subtype);
}
@end
int main(int argument_count, char** arguments)
{
	if (argument_count != 2) {
		return unrecognised_argument_exit_status;
	}
	if (std::strcmp(arguments[1], register_non_fatal_application_exceptions_argument) == 0) {
		should_register_non_fatal_application_exceptions = true;
	} else if (std::strcmp(arguments[1], keep_crash_on_exceptions_argument) != 0) {
		return unrecognised_argument_exit_status;
	}
	@autoreleasepool {
		NSApplication* const application = [SeshAIApplicationExceptionTestApplication sharedApplication];
		[application setActivationPolicy:NSApplicationActivationPolicyProhibited];
		SeshAIApplicationExceptionTestDelegate* const delegate = [[SeshAIApplicationExceptionTestDelegate alloc] init];
		application.delegate = delegate;
		[application run];
		application.delegate = nil;
		[delegate release];
	}
	return second_event_was_handled ? second_event_handled_exit_status : run_returned_without_second_event_exit_status;
}
