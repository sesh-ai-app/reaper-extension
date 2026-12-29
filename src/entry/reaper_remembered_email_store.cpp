// See `entry/reaper_remembered_email_store.h`.
//
// Project headers come before `reaper_sdk.h`, as its file comment asks.

#include <entry/reaper_remembered_email_store.h>

#include <string>
#include <string_view>

#include <reaper_sdk.h>

namespace sesh_ai::entry {

	namespace {

		template <typename FunctionPointer>
		FunctionPointer resolve(reaper_plugin_info_t* plugin_info, const char* name)
		{
			if (plugin_info == nullptr || plugin_info->GetFunc == nullptr) {
				return nullptr;
			}

			// GetFunc returns void*, so the function pointer has to be cast back. Null for
			// a REAPER build that does not have the function.
			return reinterpret_cast<FunctionPointer>(plugin_info->GetFunc(name));
		}

	}

	ReaperRememberedEmailStore::ReaperRememberedEmailStore(reaper_plugin_info_t* plugin_info)
		: get_ext_state_{resolve<GetExtStateFunction>(plugin_info, "GetExtState")},
		set_ext_state_{resolve<SetExtStateFunction>(plugin_info, "SetExtState")},
		delete_ext_state_{resolve<DeleteExtStateFunction>(plugin_info, "DeleteExtState")}
	{
	}

	std::string ReaperRememberedEmailStore::read()
	{
		if (get_ext_state_ == nullptr) {
			return {};
		}

		// REAPER answers an empty string, never null, for a key it does not hold. Checked
		// anyway, because a null here would be a crash inside the producer's session.
		const char* const stored = get_ext_state_(remembered_email_extstate_section, remembered_email_extstate_key);

		return stored == nullptr ? std::string{} : std::string{stored};
	}

	bool ReaperRememberedEmailStore::write(std::string_view email)
	{
		if (set_ext_state_ == nullptr) {
			return false;
		}

		const std::string value{email};

		set_ext_state_(remembered_email_extstate_section, remembered_email_extstate_key, value.c_str(), true);

		return true;
	}

	bool ReaperRememberedEmailStore::erase()
	{
		if (delete_ext_state_ == nullptr) {
			return false;
		}

		delete_ext_state_(remembered_email_extstate_section, remembered_email_extstate_key, true);

		return true;
	}

}
