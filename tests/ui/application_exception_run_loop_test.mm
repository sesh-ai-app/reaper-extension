// What AppKit does with an NSException that escapes event dispatch, with and without
// `register_non_fatal_application_exceptions()` (`ui/application_exception_handling.h`,
// task 50.2, Requirements 31.1 and 31.3). macOS only; `tests/CMakeLists.txt` adds this
// file and builds the child it runs on macOS alone.
//
// tests/ui/application_exception_handling_test.mm checks the value the reset stores. This
// file checks the behaviour, which needs a running NSApplication and, in the control case,
// a process that crashes. So each case runs tests/ui/application_exception_child_process_macos.mm
// as a separate process, which says what the child does and what it prints. The child
// path is compiled in as SESH_AI_APPLICATION_EXCEPTION_CHILD_PROCESS_PATH.
//
// The control case has to crash. If it exits instead, AppKit no longer crashes on the
// default Chromium registers, and the case with the reset proves nothing about REAPER's
// crash, so the control fails rather than passing quietly.
//
// macOS writes a crash report for the control child to ~/Library/Logs/DiagnosticReports.
// The child is not an application bundle and has no Dock icon, so no crash dialog opens.
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <csignal>
#include <fcntl.h>
#include <spawn.h>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
extern char** environ;
namespace {
	// Long enough for a loaded CI machine to launch an application, and short enough that a
	// child stuck in its run loop fails the case instead of holding up the suite.
	constexpr std::chrono::seconds child_process_deadline{30};
	constexpr std::chrono::milliseconds child_process_poll_interval{10};
	struct ChildProcessOutcome {
		bool finished_before_deadline = false;
		bool exited = false;
		int exit_status = -1;
		bool ended_on_signal = false;
		int signal_number = 0;
		std::string standard_output;
	};
	bool output_contains_line(const ChildProcessOutcome& outcome, const std::string& line)
	{
		return outcome.standard_output.find(line + "\n") != std::string::npos;
	}
	// Spawns the child with one argument, collects its standard output through a pipe, and
	// waits for it until the deadline, after which it is killed. Standard error goes to
	// /dev/null, which keeps AppKit's exception log out of the suite's output. The child
	// starts with no signals blocked and default dispositions, so a handler or mask that
	// Catch2 set in this process cannot change how the child ends.
	ChildProcessOutcome run_child_process(const char* const argument)
	{
		ChildProcessOutcome outcome;
		int standard_output_pipe[2] = {-1, -1};
		if (pipe(standard_output_pipe) != 0) {
			FAIL("pipe() failed");
		}
		posix_spawn_file_actions_t file_actions;
		posix_spawn_file_actions_init(&file_actions);
		posix_spawn_file_actions_adddup2(&file_actions, standard_output_pipe[1], STDOUT_FILENO);
		posix_spawn_file_actions_addclose(&file_actions, standard_output_pipe[0]);
		posix_spawn_file_actions_addclose(&file_actions, standard_output_pipe[1]);
		posix_spawn_file_actions_addopen(&file_actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
		posix_spawnattr_t spawn_attributes;
		posix_spawnattr_init(&spawn_attributes);
		sigset_t no_signals;
		sigemptyset(&no_signals);
		sigset_t all_signals;
		sigfillset(&all_signals);
		posix_spawnattr_setsigmask(&spawn_attributes, &no_signals);
		posix_spawnattr_setsigdefault(&spawn_attributes, &all_signals);
		posix_spawnattr_setflags(&spawn_attributes, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);
		char child_process_path[] = SESH_AI_APPLICATION_EXCEPTION_CHILD_PROCESS_PATH;
		std::string argument_copy = argument;
		char* child_arguments[] = {child_process_path, argument_copy.data(), nullptr};
		pid_t child_process_identifier = -1;
		const int spawn_result = posix_spawn(&child_process_identifier, child_process_path, &file_actions, &spawn_attributes, child_arguments, environ);
		posix_spawn_file_actions_destroy(&file_actions);
		posix_spawnattr_destroy(&spawn_attributes);
		close(standard_output_pipe[1]);
		if (spawn_result != 0) {
			close(standard_output_pipe[0]);
			FAIL("posix_spawn() failed for " << child_process_path << " with error " << spawn_result);
		}
		const auto deadline = std::chrono::steady_clock::now() + child_process_deadline;
		int wait_status = 0;
		while (true) {
			const pid_t wait_result = waitpid(child_process_identifier, &wait_status, WNOHANG);
			if (wait_result == child_process_identifier) {
				outcome.finished_before_deadline = true;
				break;
			}
			if (std::chrono::steady_clock::now() >= deadline) {
				kill(child_process_identifier, SIGKILL);
				waitpid(child_process_identifier, &wait_status, 0);
				break;
			}
			std::this_thread::sleep_for(child_process_poll_interval);
		}
		// The child has ended, so its end of the pipe is closed and the read reaches the end
		// of the file. Its output is a few short lines, well under the pipe's buffer.
		char read_buffer[256];
		ssize_t bytes_read = 0;
		while ((bytes_read = read(standard_output_pipe[0], read_buffer, sizeof read_buffer)) > 0) {
			outcome.standard_output.append(read_buffer, static_cast<std::size_t>(bytes_read));
		}
		close(standard_output_pipe[0]);
		if (outcome.finished_before_deadline) {
			outcome.exited = WIFEXITED(wait_status);
			outcome.exit_status = outcome.exited ? WEXITSTATUS(wait_status) : -1;
			outcome.ended_on_signal = WIFSIGNALED(wait_status);
			outcome.signal_number = outcome.ended_on_signal ? WTERMSIG(wait_status) : 0;
		}
		return outcome;
	}
}
TEST_CASE("application exception run loop: with the reset, an exception escaping -sendEvent: is reported and the next event is handled", "[ui][application_exception_handling][macos]")
{
	const ChildProcessOutcome outcome = run_child_process("--register-non-fatal-application-exceptions");
	INFO("child standard output:\n" << outcome.standard_output);
	REQUIRE(outcome.finished_before_deadline);
	INFO("exited: " << outcome.exited << ", exit status: " << outcome.exit_status << ", signal: " << outcome.signal_number);
	CHECK(output_contains_line(outcome, "crash on exceptions reads NO"));
	CHECK(output_contains_line(outcome, "exception reported"));
	CHECK(output_contains_line(outcome, "second event handled"));
	CHECK(outcome.exited);
	CHECK(outcome.exit_status == 0);
}
TEST_CASE("application exception run loop: without the reset, the same exception ends the process on a signal (control)", "[ui][application_exception_handling][macos]")
{
	const ChildProcessOutcome outcome = run_child_process("--keep-crash-on-exceptions");
	INFO("child standard output:\n" << outcome.standard_output);
	REQUIRE(outcome.finished_before_deadline);
	INFO("exited: " << outcome.exited << ", exit status: " << outcome.exit_status << ", signal: " << outcome.signal_number);
	INFO("If the control child exits rather than ending on a signal, this test no longer reproduces REAPER's crash, and the case with the reset shows nothing about it");
	CHECK(output_contains_line(outcome, "crash on exceptions reads YES"));
	CHECK(output_contains_line(outcome, "exception reported"));
	CHECK_FALSE(output_contains_line(outcome, "second event handled"));
	CHECK(outcome.ended_on_signal);
}
