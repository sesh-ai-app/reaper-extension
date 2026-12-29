// macOS's "10.16" compatibility mode, turned off for the length of `CefInitialize`
// (follow-up to task 26.2, requirements 1.1 and 15.7).
//
// ---------------------------------------------------------------------------
// The CHECK this avoids
//
// Chromium reads the macOS version once per process, from the sysctl
// `kern.osproductversion`, and stops the process when the answer is a compatibility
// version rather than a real one. `base::mac::MacOSVersion()` caches the value in a
// function-local static, and `ParseOSProductVersion` carries
// `CHECK(macos_version < 10'16'00 || macos_version >= 11'00'00)` (base/mac/mac_util.mm,
// around line 357, at Chromium 154.0.8037.58). The process it stops is REAPER.
//
// REAPER is linked against the macOS 10.12 SDK. For a main executable built against an
// SDK older than 10.16, libSystem turns on the compatibility shim at startup: it reroutes
// reads of SystemVersion.plist and writes 1 to the per-process sysctl
// `kern.system_version_compat` (`__libkernel_init_late` in XNU's
// libsyscall/wrappers/_libkernel_init.c). While that is set, the kernel answers
// `kern.osproductversion` with "10.16" (`sysctl_osproductversion` in
// bsd/kern/kern_sysctl.c). Opening the panel then stopped REAPER inside `CefInitialize`
// on macOS 15.7.9 with REAPER 7.86 and CEF 154.0.28. Launching REAPER with
// `SYSTEM_VERSION_COMPAT=0` got past it, and writing 0 to the sysctl made the next read
// return 15.7.9.
//
// The sysctl is per process, readable and writable by the process itself, with no
// privilege needed (`CTLFLAG_ANYBODY` on `kern.system_version_compat`, in
// `sysctl_system_version_compat`). It controls only what the kernel reports. The
// userspace SystemVersion.plist shim, which is what REAPER's own Cocoa calls see, is not
// touched.
//
// ---------------------------------------------------------------------------
// Why only around CefInitialize
//
// `MacOSVersion()` is called during `CefInitialize`, which is where REAPER stopped, so
// the cached value is the real version from then on, on every thread. The setting is
// restored as soon as `CefInitialize` returns, whatever it returned, so REAPER's own
// threads read what they always read except during that one call. If a future Chromium
// moves the first call later, this stops helping and the CHECK comes back, inside a
// later CEF call rather than inside `CefInitialize`.
//
// ---------------------------------------------------------------------------
// The helpers do not need it
//
// The compatibility mode belongs to a process's main executable, not to its parent.
// libSystem turns it on per process at startup from that executable's SDK (or the
// `SYSTEM_VERSION_COMPAT` environment variable), and XNU starts every new task with no
// task flags (`fork_create_child` in bsd/kern/kern_fork.c passes `TF_NONE` to
// `task_create_internal`), so the flag is not inherited. The five helpers are built by
// this repository against a current SDK (`otool -l` reports `minos 13.0`, `sdk 26.2`
// for every one), so they read the real version without any of this.
//
// ---------------------------------------------------------------------------
// When to remove it
//
// When REAPER's macOS build links against SDK 11 or newer, or when Chromium no longer
// CHECKs for the 10.16 version. Until then a sysctl that cannot be read or written is
// reported in one log line and `CefInitialize` is called anyway, because refusing would
// also lose the panel on a system where the mode is not on.
//
// ---------------------------------------------------------------------------
// Where the pieces are
//
// The decision is here, over a seam the suite drives. The two sysctl calls are in
// `ui/system_version_compatibility_macos.cpp`, which only the macOS build compiles.

#ifndef SESH_AI_UI_SYSTEM_VERSION_COMPATIBILITY_H
#define SESH_AI_UI_SYSTEM_VERSION_COMPATIBILITY_H

#include <functional>
#include <optional>
#include <string>
#include <utility>

namespace sesh_ai::ui {

	inline constexpr char system_version_compatibility_sysctl_name[] = "kern.system_version_compat";

	// The two operations on `kern.system_version_compat`. Either may be empty, which is
	// treated as a sysctl that is not available.
	struct SystemVersionCompatibilityAccess {
		// The current setting, or nothing when it cannot be read.
		std::function<std::optional<int>()> read_setting;

		// True when `setting` was written.
		std::function<bool(int setting)> write_setting;
	};

	// Turns the compatibility mode off when it is constructed and restores the previous
	// setting when `restore` is called or, failing that, when it is destroyed. Only
	// writes when the mode was on, so a process that never had it is left untouched.
	class SystemVersionCompatibilitySuspension {
	public:
		explicit SystemVersionCompatibilitySuspension(SystemVersionCompatibilityAccess access)
			: access_{std::move(access)}
		{
			if (!access_.read_setting || !access_.write_setting) {
				notice_ = unavailable_notice("is not available on this system");
				return;
			}

			const std::optional<int> setting = access_.read_setting();

			if (!setting.has_value()) {
				notice_ = unavailable_notice("could not be read");
				return;
			}

			if (*setting == 0) {
				return;
			}

			if (!access_.write_setting(0)) {
				notice_ = unavailable_notice("could not be set to 0");
				return;
			}

			previous_setting_ = *setting;
		}

		~SystemVersionCompatibilitySuspension()
		{
			restore();
		}

		SystemVersionCompatibilitySuspension(const SystemVersionCompatibilitySuspension&) = delete;
		SystemVersionCompatibilitySuspension& operator=(const SystemVersionCompatibilitySuspension&) = delete;
		SystemVersionCompatibilitySuspension(SystemVersionCompatibilitySuspension&&) = delete;
		SystemVersionCompatibilitySuspension& operator=(SystemVersionCompatibilitySuspension&&) = delete;

		// Writes the previous setting back, once. True when there was nothing to restore
		// or it was restored. A failure is added to `notice`.
		bool restore()
		{
			if (!previous_setting_.has_value()) {
				return true;
			}

			const int previous_setting = *previous_setting_;
			previous_setting_.reset();

			if (access_.write_setting(previous_setting)) {
				return true;
			}

			notice_ = std::string{system_version_compatibility_sysctl_name}
				+ " could not be set back to " + std::to_string(previous_setting)
				+ " after CEF was initialized, so this REAPER process now reads the real macOS "
				"version from the kernel instead of 10.16";

			return false;
		}

		// True while the mode is off because of this object and not yet restored.
		bool suspended() const
		{
			return previous_setting_.has_value();
		}

		// Empty when there is nothing to report. Otherwise one line for the log.
		const std::string& notice() const
		{
			return notice_;
		}

	private:
		static std::string unavailable_notice(const char* what_happened)
		{
			return std::string{system_version_compatibility_sysctl_name} + " " + what_happened
				+ ", so CEF is initialized with it left as it is. If REAPER runs in macOS 10.16 "
				"compatibility mode, Chromium stops REAPER during initialization";
		}

		SystemVersionCompatibilityAccess access_;
		std::optional<int> previous_setting_;
		std::string notice_;
	};

	// The sysctl for this process. macOS only: defined in
	// `ui/system_version_compatibility_macos.cpp`, which no other platform compiles.
	SystemVersionCompatibilityAccess system_version_compatibility_access_for_this_process();

}

#endif
