// Keeps AppKit exceptions in REAPER's own code non-fatal after `CefInitialize` (macOS only;
// found during the manual live test, task 48.2).
//
// ---------------------------------------------------------------------------
// The crash this avoids
//
// `CefInitialize` calls Chromium's `InitializeMac()` (content/app/mac_init.mm, around line
// 19), which registers the user default `NSApplicationCrashOnExceptions = YES`. Chromium
// wants an uncaught Objective-C exception to crash its own processes. In REAPER's process
// the default covers everything, including REAPER's menus: the Shortcut framework's
// Help-menu indexing calls `-[NSMenu _isUpdatedExcludingContentTypes:]`, which can throw,
// and AppKit then stopped REAPER with EXC_BAD_INSTRUCTION in `-[NSApplication run]`
// instead of logging the exception as it otherwise does.
//
// Registering `NO` straight after `CefInitialize` returns puts the registration domain
// back the way AppKit has it by default. The registration domain is in memory only, so
// nothing is written to REAPER's preferences. A value the producer set themselves in
// REAPER's application domain still wins over both registrations, as it would without
// the extension.
//
// ---------------------------------------------------------------------------
// When to remove it
//
// When Chromium no longer registers the default in `InitializeMac()`, or CEF stops
// calling that from `CefInitialize`.
//
// ---------------------------------------------------------------------------
// Where the pieces are
//
// Defined in `ui/application_exception_handling_macos.mm`, which only the macOS build
// compiles. The declaration names no Cocoa type, so `ui/cef_browser_host.cpp` calls it
// without importing Foundation.

#ifndef SESH_AI_UI_APPLICATION_EXCEPTION_HANDLING_H
#define SESH_AI_UI_APPLICATION_EXCEPTION_HANDLING_H

namespace sesh_ai::ui {

#if defined(__APPLE__)
	inline constexpr char crash_on_exceptions_user_default_name[] = "NSApplicationCrashOnExceptions";

	// Registers `NSApplicationCrashOnExceptions = NO` in the standard user defaults'
	// registration domain. Never throws: an Objective-C exception is caught inside.
	void register_non_fatal_application_exceptions() noexcept;
#endif

}

#endif
