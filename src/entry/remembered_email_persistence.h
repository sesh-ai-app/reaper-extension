// Where the remembered sign-in email is kept between launches, and the one thread that
// touches it (requirement 17.16, `auth/remembered_email.h`).
//
// ---------------------------------------------------------------------------
// REAPER's ExtState, not the settings file
//
// The email is stored with REAPER's own `SetExtState(section, key, value, persist=true)`
// under section `sesh_ai`, key `remembered_email`, which REAPER writes to
// `reaper-extstate.ini` in its resource path. That is REAPER's file, not the Extension
// Settings' `Sesh AI/settings.json`, which the extension only ever reads (requirement
// 28.6 is untouched). It is plain text: anyone who can read the producer's REAPER
// configuration can read the email. Nothing else Sesh AI holds is written there.
//
// ---------------------------------------------------------------------------
// Main thread only
//
// REAPER's API, ExtState included, is called on the main thread. The Network Worker owns
// the Token Manager and learns the email when a sign-in completes, so the two meet in
// a latest-value channel, the same arrangement as the Sign-in slot
// (`ui/bridge_publishers.h`):
//
//   load        The main thread reads ExtState once, in the extension's constructor,
//               validates the value, and hands it to the Network Worker's constructor.
//               The worker thread has not started yet, so the hand-over needs no lock.
//               An invalid stored value is deleted then and there, and not handed over.
//   remember    The worker writes `RememberedEmailChange::remember` into the slot when a
//               sign-in completes with an email different from the one it holds.
//   forget      The worker writes `RememberedEmailChange::forget` on an explicit sign-out
//               and on a forget command.
//   apply       The tick's publish step takes the latest change and calls ExtState.
//
// Only the latest change matters, so a remember the worker replaced with a forget before
// the tick ran is never written, and the reverse. The worker never calls the store: it
// is given a callable that writes into the slot, and only
// `MainThreadRememberedEmailPersistence` holds the store.
//
// ---------------------------------------------------------------------------
// Never logged
//
// Every line here says what happened to "the remembered sign-in email" and never quotes
// it.
//
// The REAPER-backed store is `entry/reaper_remembered_email_store.cpp`. This header names
// no REAPER type, so the suite drives all of it over a recording store.

#ifndef SESH_AI_ENTRY_REMEMBERED_EMAIL_PERSISTENCE_H
#define SESH_AI_ENTRY_REMEMBERED_EMAIL_PERSISTENCE_H

#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <auth/remembered_email.h>

namespace sesh_ai::entry {

	inline constexpr char remembered_email_extstate_section[] = "sesh_ai";
	inline constexpr char remembered_email_extstate_key[] = "remembered_email";

	// REAPER's ExtState for the one key. Main thread only.
	class RememberedEmailStore {
	public:
		virtual ~RememberedEmailStore() = default;

		// The stored value, or empty when there is none or the store cannot be read.
		virtual std::string read() = 0;

		// Persisted. False when REAPER did not supply the function.
		virtual bool write(std::string_view email) = 0;

		// Persisted. False when REAPER did not supply the function.
		virtual bool erase() = 0;
	};

	// The Network Worker writes, the main thread's publish step takes. Latest value only.
	class RememberedEmailSlot {
	public:
		explicit RememberedEmailSlot(std::function<void()> request_ui_state_publication = {})
			: request_ui_state_publication_{std::move(request_ui_state_publication)}
		{
		}

		RememberedEmailSlot(const RememberedEmailSlot&) = delete;
		RememberedEmailSlot& operator=(const RememberedEmailSlot&) = delete;
		RememberedEmailSlot(RememberedEmailSlot&&) = delete;
		RememberedEmailSlot& operator=(RememberedEmailSlot&&) = delete;

		// Network Worker. Asks the dispatcher for a publish step, outside the lock,
		// because the dispatcher runs one only when asked.
		void write(auth::RememberedEmailChange change)
		{
			{
				const std::lock_guard<std::mutex> held{slot_mutex_};
				pending_change_ = std::move(change);
			}

			if (request_ui_state_publication_) {
				request_ui_state_publication_();
			}
		}

		// Main thread. Empty when nothing was written since the last take.
		std::optional<auth::RememberedEmailChange> take()
		{
			const std::lock_guard<std::mutex> held{slot_mutex_};
			std::optional<auth::RememberedEmailChange> taken = std::move(pending_change_);

			pending_change_.reset();

			return taken;
		}

	private:
		std::function<void()> request_ui_state_publication_;
		std::mutex slot_mutex_;
		std::optional<auth::RememberedEmailChange> pending_change_;
	};

	using RememberedEmailLogWriter = std::function<void(std::string_view)>;

	// The main thread's end: the one read at load, and applying the worker's changes.
	class MainThreadRememberedEmailPersistence {
	public:
		// Both references must outlive this object.
		MainThreadRememberedEmailPersistence(
			RememberedEmailSlot& slot,
			RememberedEmailStore& store,
			RememberedEmailLogWriter write_log_line = {})
			: slot_{slot},
			store_{store},
			write_log_line_{std::move(write_log_line)}
		{
		}

		MainThreadRememberedEmailPersistence(const MainThreadRememberedEmailPersistence&) = delete;
		MainThreadRememberedEmailPersistence& operator=(const MainThreadRememberedEmailPersistence&) = delete;

		// Main thread, once at load, before the Network Worker is constructed. A stored
		// value that fails `validated_remembered_email` is deleted and not returned.
		std::optional<std::string> load_once()
		{
			const std::string stored = store_.read();

			if (stored.empty()) {
				return std::nullopt;
			}

			std::optional<std::string> validated = auth::validated_remembered_email(stored);

			if (!validated.has_value()) {
				store_.erase();
				write_log(
					"Deleted the remembered sign-in email from REAPER's extension state: the stored value "
					"was not a usable email address."
				);
			}

			return validated;
		}

		// Main thread, in the tick's publish step. True when a change was taken.
		bool apply_pending_change()
		{
			std::optional<auth::RememberedEmailChange> change = slot_.take();

			if (!change.has_value()) {
				return false;
			}

			if (change->kind == auth::RememberedEmailChangeKind::remember) {
				// Validated again: the slot is the boundary into a file anything can read.
				const std::optional<std::string> validated = auth::validated_remembered_email(change->email);

				if (!validated.has_value()) {
					write_log("Did not remember the sign-in email: it was not a usable email address.");
				} else if (!store_.write(*validated)) {
					write_log("Could not remember the sign-in email: REAPER's SetExtState is not available.");
				}

				return true;
			}

			if (!store_.erase()) {
				write_log("Could not forget the remembered sign-in email: REAPER's DeleteExtState is not available.");
			}

			return true;
		}

	private:
		void write_log(std::string_view line)
		{
			if (write_log_line_) {
				write_log_line_(line);
			}
		}

		RememberedEmailSlot& slot_;
		RememberedEmailStore& store_;
		RememberedEmailLogWriter write_log_line_;
	};

}

#endif
