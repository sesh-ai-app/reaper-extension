# Catch2 suite over the REAPER-independent logic.
#
# Nothing here links against the extension's shared library. The library is a
# REAPER plugin and loading it outside REAPER is not meaningful, so the logic
# under test is compiled into the test binary directly, from headers and one macOS
# source file below, as the source domains grow
# — envelope codec, schema validator, track resolver, context builder,
# folder-depth arithmetic, unit conversion.

if(NOT TARGET Catch2::Catch2WithMain)
	message(STATUS
		"Sesh AI extension: Catch2 is unavailable, so the test target is not created. Configure with a "
		"vcpkg toolchain, or leave SESH_AI_FETCH_CATCH2 on and allow the source fetch."
	)
	return()
endif()

# Test sources are discovered rather than listed, for the same reason and with the
# same tradeoff as src/ in the top-level CMakeLists.txt: CONFIGURE_DEPENDS makes
# the generator re-check the glob each build, and in exchange the independent
# pieces of work that each add a test file stop colliding over one shared list.
# A file named *_test.cpp anywhere under tests/ is part of the suite.
file(GLOB_RECURSE SESH_AI_TEST_SOURCES CONFIGURE_DEPENDS
	"${CMAKE_CURRENT_SOURCE_DIR}/*.cpp"
)

add_executable(sesh_ai_tests ${SESH_AI_TEST_SOURCES})

# The first of two library sources the suite compiles. It is two sysctl calls with no dependency
# beyond the C library, and tests/ui/system_version_compatibility_test.cpp checks on
# macOS that they reach kern.system_version_compat. Every other platform leaves it out
# of the library too.
if(SESH_AI_PLATFORM_MACOS)
	target_sources(sesh_ai_tests PRIVATE "${SESH_AI_SYSTEM_VERSION_COMPATIBILITY_MACOS_SOURCE}")
endif()
# And one Objective-C++ library source, with its test, which the *.cpp glob above cannot
# collect. The source registers NSApplicationCrashOnExceptions = NO in the standard user
# defaults; tests/ui/application_exception_handling_test.mm checks that it reads back NO
# after a YES was registered. Foundation is all either needs.
if(SESH_AI_PLATFORM_MACOS)
	target_sources(sesh_ai_tests PRIVATE
		"${SESH_AI_APPLICATION_EXCEPTION_HANDLING_MACOS_SOURCE}"
		"${CMAKE_CURRENT_SOURCE_DIR}/ui/application_exception_handling_test.mm"
	)
	target_link_libraries(sesh_ai_tests PRIVATE "-framework Foundation")
endif()
# And the behaviour behind that value (task 50.2). tests/ui/application_exception_run_loop_test.mm
# runs a small NSApplication in a child process, raises an NSException from -sendEvent:,
# and checks the child survives with the reset and ends on a signal without it. The
# control case crashes by design, which is why it cannot run inside the suite's process.
# The child is its own executable rather than the suite re-running itself, so Catch2's
# signal handlers and main() are not in the process being crashed. It is built beside
# the suite and never installed; the suite finds it through the path compiled in below.
if(SESH_AI_PLATFORM_MACOS)
	add_executable(sesh_ai_application_exception_child_process
		"${CMAKE_CURRENT_SOURCE_DIR}/ui/application_exception_child_process_macos.mm"
		"${SESH_AI_APPLICATION_EXCEPTION_HANDLING_MACOS_SOURCE}"
	)
	target_include_directories(sesh_ai_application_exception_child_process PRIVATE ${SESH_AI_INCLUDE_DIRECTORIES})
	target_link_libraries(sesh_ai_application_exception_child_process PRIVATE
		"-framework AppKit"
		sesh_ai_compiler_warnings
		sesh_ai_platform_floor
	)
	target_sources(sesh_ai_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/ui/application_exception_run_loop_test.mm")
	target_compile_definitions(sesh_ai_tests PRIVATE
		"SESH_AI_APPLICATION_EXCEPTION_CHILD_PROCESS_PATH=\"$<TARGET_FILE:sesh_ai_application_exception_child_process>\""
	)
	add_dependencies(sesh_ai_tests sesh_ai_application_exception_child_process)
endif()

target_include_directories(sesh_ai_tests PRIVATE ${SESH_AI_INCLUDE_DIRECTORIES})

target_link_libraries(sesh_ai_tests PRIVATE Catch2::Catch2WithMain)

# -Wall -Wextra, or /W4 under MSVC. PRIVATE, so the flags apply to this target's
# own translation units and not to Catch2's when vcpkg did not supply it and it
# is built from source here. The suite is held to the same warning level as the
# library on purpose: most of this codebase's logic lives in headers under src/,
# and this target is the only thing that compiles them on a machine without the
# JSON dependencies. See the interface target's comment in the root CMakeLists.
target_link_libraries(sesh_ai_tests PRIVATE sesh_ai_compiler_warnings)

# The declared platform floor, which on Windows means _WIN32_WINNT. Linked for
# the same reason as the warnings: the suite compiles most of this codebase's
# logic, so it should see the same API surface the library does rather than
# whatever the Windows SDK defaults to. PRIVATE, so Catch2 built from source here
# does not inherit it.
target_link_libraries(sesh_ai_tests PRIVATE sesh_ai_platform_floor)

# `/bigobj` under MSVC. This target is the one that needs it: a Debug build of
# tests/entry/extension_composition_test.cpp exceeds COFF's default section limit.
# See the interface target's comment in the root CMakeLists.
target_link_libraries(sesh_ai_tests PRIVATE sesh_ai_object_format)

# The CEF subprocess helper's executable name as the root CMakeLists.txt builds it.
# tests/entry/cef_subprocess_helper_location_test.cpp asserts it is the name the
# extension looks for at run time, which is written separately in src/ui/ui_host.h. If
# the two drifted apart, the helper would build and the extension would never find it,
# and nothing would fail until a producer opened the panel. Defined with or without CEF,
# because the suite builds either way and the drift is possible either way.
target_compile_definitions(sesh_ai_tests PRIVATE
	"SESH_AI_CEF_SUBPROCESS_HELPER_OUTPUT_NAME=\"${SESH_AI_CEF_SUBPROCESS_HELPER_OUTPUT_NAME}\""
)

# The directory the root CMakeLists.txt installs ui/dist as, for the same comparison:
# tests/entry/panel_asset_directory_test.cpp asserts it is the directory the extension
# looks for, which src/entry/panel_asset_directory.h writes separately.
target_compile_definitions(sesh_ai_tests PRIVATE
	"SESH_AI_APPLICATION_ASSET_DIRECTORY_NAME=\"${SESH_AI_APPLICATION_ASSET_DIRECTORY_NAME}\""
)
# And the directory the schema bundle is placed and installed as, for the same
# comparison against src/entry/schema_bundle_directory.h (task 45.2).
target_compile_definitions(sesh_ai_tests PRIVATE
	"SESH_AI_SCHEMA_BUNDLE_DIRECTORY_NAME=\"${SESH_AI_SCHEMA_BUNDLE_DIRECTORY_NAME}\""
)

# The queue pair is the one thing in this codebase whose contract is about threads,
# so the suite actually runs threads against it rather than reasoning about the
# mutex. That needs pthreads linked explicitly on Linux.
set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)
target_link_libraries(sesh_ai_tests PRIVATE Threads::Threads)

# The suite validates envelopes against the vendored schemas, which is also the
# practical check that the digests hold — so it must not be built, let alone run,
# against a bundle that failed verification.
add_dependencies(sesh_ai_tests sesh_ai_verify_schema_bundle)

# The JSON dependencies are optional at this point for the same reason they are
# optional for the library: there is nothing using them yet, and a contributor
# with no vcpkg should still be able to run the suite.
if(TARGET nlohmann_json::nlohmann_json)
	target_link_libraries(sesh_ai_tests PRIVATE nlohmann_json::nlohmann_json)
endif()

if(TARGET nlohmann_json_schema_validator::validator)
	target_link_libraries(sesh_ai_tests PRIVATE nlohmann_json_schema_validator::validator)
endif()

# Registers each Catch2 test case as its own ctest test, so a failure names the
# case rather than the whole binary.
include(Catch)
catch_discover_tests(sesh_ai_tests)
