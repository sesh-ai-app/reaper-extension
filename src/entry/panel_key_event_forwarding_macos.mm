// The macOS half of the panel's keyboard hook (`entry/panel_keyboard_routing.h`).
//
// `-[NSWindow sendEvent:]` delivers a key event to the window's first responder, which
// is CEF's view when the browser has focus. Sent there directly, the event skips
// `-[SWELLApplication sendEvent:]`, so REAPER's action shortcuts and SWELL's Escape and
// Return handling never see it. ReaImGui forwards its own windows' keys the same way
// (`CocoaWindow::handleAccelerator`).
//
// `[NSApp currentEvent]` is the event `-[NSApplication sendEvent:]` is dispatching, which
// is the one REAPER called the hook for. Its type is checked anyway, so a hook reached
// some other way forwards nothing.
//
// Manual reference counting, like the rest of the build: nothing here retains or
// releases.

#include <entry/panel_key_event_forwarding.h>

#import <Cocoa/Cocoa.h>

namespace sesh_ai::entry {

	bool forward_current_key_event_to_window_of(void* target_view) noexcept
	{
		bool event_sent = false;

		@try {
			const id target = static_cast<id>(target_view);

			if (target == nil || ![target isKindOfClass:[NSView class]]) {
				return false;
			}

			NSView* const view = target;
			NSWindow* const window = [view window];

			if (window == nil) {
				return false;
			}

			NSEvent* const event = [NSApp currentEvent];

			if (event == nil || ([event type] != NSEventTypeKeyDown && [event type] != NSEventTypeKeyUp)) {
				return false;
			}

			event_sent = true;
			[window sendEvent:event];

			return true;
		} @catch (NSException*) {
			// Thrown before the send: nothing reached the window, and the hook passes the
			// key on instead. Thrown during it: the window had the event, and passing it on
			// as well would deliver it twice.
			return event_sent;
		}
	}

}
