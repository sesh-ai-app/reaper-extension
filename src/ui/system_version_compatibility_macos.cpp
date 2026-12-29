// The two sysctl calls behind `ui/system_version_compatibility.h`, which says why the
// extension makes them. macOS only; `CMakeLists.txt` leaves this file out elsewhere.

#include <ui/system_version_compatibility.h>

#include <sys/sysctl.h>
#include <sys/types.h>

#include <cstddef>
#include <optional>

namespace sesh_ai::ui {

	SystemVersionCompatibilityAccess system_version_compatibility_access_for_this_process()
	{
		SystemVersionCompatibilityAccess access;

		access.read_setting = []() -> std::optional<int> {
			int setting = 0;
			std::size_t setting_size = sizeof(setting);

			if (::sysctlbyname(system_version_compatibility_sysctl_name, &setting, &setting_size, nullptr, 0) != 0
				|| setting_size != sizeof(setting)) {
				return std::nullopt;
			}

			return setting;
		};

		access.write_setting = [](int setting) {
			return ::sysctlbyname(system_version_compatibility_sysctl_name, nullptr, nullptr, &setting, sizeof(setting)) == 0;
		};

		return access;
	}

}
