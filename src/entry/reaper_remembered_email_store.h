// The REAPER side of `RememberedEmailStore` (requirement 17.16,
// `entry/remembered_email_persistence.h`): `GetExtState`, `SetExtState`, and
// `DeleteExtState` for section `sesh_ai`, key `remembered_email`, persisted to REAPER's
// `reaper-extstate.ini`.
//
// SDK-free, like `daw/reaper_alias_storage.h`: `reaper_plugin_info_t` is forward-declared
// and the three functions are resolved through its `GetFunc` at construction, so a
// REAPER that lacks one leaves a null pointer this object checks rather than a null call.
// Their signatures use only C types, so the pointers are held here directly.
//
// Main thread only: constructed in the extension's constructor, read once there, and
// written from the tick's publish step.

#ifndef SESH_AI_ENTRY_REAPER_REMEMBERED_EMAIL_STORE_H
#define SESH_AI_ENTRY_REAPER_REMEMBERED_EMAIL_STORE_H

#include <string>
#include <string_view>

#include <entry/remembered_email_persistence.h>

// Defined by the SDK as `typedef struct reaper_plugin_info_t { ... }
// reaper_plugin_info_t;`, so naming the struct here is a forward declaration of the
// same type rather than a second one.
struct reaper_plugin_info_t;

namespace sesh_ai::entry {

	class ReaperRememberedEmailStore final : public RememberedEmailStore {
	public:
		explicit ReaperRememberedEmailStore(reaper_plugin_info_t* plugin_info);

		std::string read() override;
		bool write(std::string_view email) override;
		bool erase() override;

	private:
		using GetExtStateFunction = const char* (*)(const char* section, const char* key);
		using SetExtStateFunction = void (*)(const char* section, const char* key, const char* value, bool persist);
		using DeleteExtStateFunction = void (*)(const char* section, const char* key, bool persist);

		GetExtStateFunction get_ext_state_ = nullptr;
		SetExtStateFunction set_ext_state_ = nullptr;
		DeleteExtStateFunction delete_ext_state_ = nullptr;
	};

}

#endif
