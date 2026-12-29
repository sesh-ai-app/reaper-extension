// Hands the key event REAPER is processing to the window of the view it is aimed at
// (macOS only; `entry/panel_keyboard_routing.h` says why).
//
// Defined in `entry/panel_key_event_forwarding_macos.mm`, the one Objective-C++ unit the
// extension compiles of its own. The declaration names no Cocoa type, so
// `entry/plugin_entry.cpp` can call it without importing AppKit.

#ifndef SESH_AI_ENTRY_PANEL_KEY_EVENT_FORWARDING_H
#define SESH_AI_ENTRY_PANEL_KEY_EVENT_FORWARDING_H

namespace sesh_ai::entry {

#if defined(__APPLE__)
	// `[[target_view window] sendEvent:[NSApp currentEvent]]`, for a key-down or key-up
	// event only. True when the event was sent. False, with nothing sent, when the target
	// is not a view in a window or there is no current key event. Never throws: an
	// Objective-C exception is caught inside, because REAPER calls the hook through a C
	// function pointer.
	bool forward_current_key_event_to_window_of(void* target_view) noexcept;
#endif

}

#endif
