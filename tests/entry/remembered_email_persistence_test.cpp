// The remembered sign-in email's main-thread end: the one ExtState read at load, and
// applying the Network Worker's changes from the slot (requirement 17.16).

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <auth/remembered_email.h>
#include <entry/remembered_email_persistence.h>

using sesh_ai::auth::RememberedEmailChange;
using sesh_ai::entry::MainThreadRememberedEmailPersistence;
using sesh_ai::entry::RememberedEmailSlot;
using sesh_ai::entry::RememberedEmailStore;

namespace {

	// ExtState for the one key, recording every call.
	class RecordingRememberedEmailStore final : public RememberedEmailStore {
	public:
		std::string read() override
		{
			calls.emplace_back("read");

			return stored;
		}

		bool write(std::string_view email) override
		{
			calls.emplace_back("write");
			calling_threads.push_back(std::this_thread::get_id());

			if (!functions_available) {
				return false;
			}

			stored = std::string{email};

			return true;
		}

		bool erase() override
		{
			calls.emplace_back("erase");

			if (!functions_available) {
				return false;
			}

			stored.clear();

			return true;
		}

		std::string stored;
		bool functions_available = true;
		std::vector<std::string> calls;
		std::vector<std::thread::id> calling_threads;
	};

	struct PersistenceFixture {
		PersistenceFixture()
			: slot{[this] { ++publication_request_count; }},
			persistence{slot, store, [this](std::string_view line) { log_lines.emplace_back(line); }}
		{
		}

		bool any_log_line_contains(std::string_view fragment) const
		{
			for (const std::string& line : log_lines) {
				if (line.find(fragment) != std::string::npos) {
					return true;
				}
			}

			return false;
		}

		std::size_t publication_request_count = 0;
		std::vector<std::string> log_lines;
		RecordingRememberedEmailStore store;
		RememberedEmailSlot slot;
		MainThreadRememberedEmailPersistence persistence;
	};

}

TEST_CASE("a valid stored email is read once at load and handed over", "[entry][remembered_email]")
{
	PersistenceFixture fixture;

	fixture.store.stored = "producer@example.com";

	CHECK(fixture.persistence.load_once() == std::optional<std::string>{"producer@example.com"});
	CHECK(fixture.store.calls == std::vector<std::string>{"read"});
	CHECK(fixture.log_lines.empty());
}

TEST_CASE("nothing stored hands over nothing and writes nothing", "[entry][remembered_email]")
{
	PersistenceFixture fixture;

	CHECK_FALSE(fixture.persistence.load_once().has_value());
	CHECK(fixture.store.calls == std::vector<std::string>{"read"});
}

TEST_CASE("an invalid stored value is deleted at load, not handed over, and not logged", "[entry][remembered_email]")
{
	PersistenceFixture fixture;
	const std::string tampered = "producer@example.com\n[other_section]";

	fixture.store.stored = tampered;

	CHECK_FALSE(fixture.persistence.load_once().has_value());
	CHECK(fixture.store.calls == std::vector<std::string>{"read", "erase"});
	CHECK(fixture.store.stored.empty());
	REQUIRE(fixture.log_lines.size() == 1);
	CHECK_FALSE(fixture.any_log_line_contains("producer"));
}

TEST_CASE("a remember change is written to the store only when the main thread applies it", "[entry][remembered_email]")
{
	PersistenceFixture fixture;

	// The worker's side: a write into the slot asks for a publish step and touches no
	// store.
	fixture.slot.write(RememberedEmailChange::remember("producer@example.com"));

	CHECK(fixture.publication_request_count == 1);
	CHECK(fixture.store.calls.empty());

	// The main thread's publish step.
	CHECK(fixture.persistence.apply_pending_change());
	CHECK(fixture.store.calls == std::vector<std::string>{"write"});
	CHECK(fixture.store.stored == "producer@example.com");

	CHECK_FALSE(fixture.persistence.apply_pending_change());
	CHECK(fixture.store.calls.size() == 1);
	CHECK(fixture.log_lines.empty());
}

TEST_CASE("a change written on another thread reaches the store on the applying thread only", "[entry][remembered_email]")
{
	// The Network Worker writes the slot from its own thread; ExtState must be called on
	// REAPER's main thread, which is the thread that runs the publish step.
	PersistenceFixture fixture;
	const std::thread::id applying_thread = std::this_thread::get_id();

	std::thread worker{[&fixture] { fixture.slot.write(RememberedEmailChange::remember("producer@example.com")); }};

	worker.join();

	CHECK(fixture.store.calls.empty());

	fixture.persistence.apply_pending_change();

	REQUIRE(fixture.store.calling_threads.size() == 1);
	CHECK(fixture.store.calling_threads.front() == applying_thread);
}

TEST_CASE("a different email overwrites the stored one, and forget deletes it", "[entry][remembered_email]")
{
	PersistenceFixture fixture;

	fixture.store.stored = "first@example.com";

	fixture.slot.write(RememberedEmailChange::remember("second@example.com"));
	fixture.persistence.apply_pending_change();

	CHECK(fixture.store.stored == "second@example.com");

	fixture.slot.write(RememberedEmailChange::forget());
	fixture.persistence.apply_pending_change();

	CHECK(fixture.store.stored.empty());
	CHECK(fixture.store.calls == std::vector<std::string>{"write", "erase"});
}

TEST_CASE("only the latest change reaches the store", "[entry][remembered_email]")
{
	PersistenceFixture fixture;

	fixture.slot.write(RememberedEmailChange::remember("producer@example.com"));
	fixture.slot.write(RememberedEmailChange::forget());
	fixture.persistence.apply_pending_change();

	CHECK(fixture.store.calls == std::vector<std::string>{"erase"});

	fixture.slot.write(RememberedEmailChange::forget());
	fixture.slot.write(RememberedEmailChange::remember("producer@example.com"));
	fixture.persistence.apply_pending_change();

	CHECK(fixture.store.calls == std::vector<std::string>{"erase", "write"});
	CHECK(fixture.store.stored == "producer@example.com");
}

TEST_CASE("an invalid remember change is not written, and no line quotes the email", "[entry][remembered_email]")
{
	PersistenceFixture fixture;

	fixture.slot.write(RememberedEmailChange::remember("producer@example.com\r\n"));
	fixture.persistence.apply_pending_change();

	CHECK(fixture.store.calls.empty());
	REQUIRE(fixture.log_lines.size() == 1);
	CHECK_FALSE(fixture.any_log_line_contains("producer"));
}

TEST_CASE("a REAPER without the ExtState functions gets a line that names no email", "[entry][remembered_email]")
{
	PersistenceFixture fixture;

	fixture.store.functions_available = false;

	fixture.slot.write(RememberedEmailChange::remember("producer@example.com"));
	fixture.persistence.apply_pending_change();
	fixture.slot.write(RememberedEmailChange::forget());
	fixture.persistence.apply_pending_change();

	CHECK(fixture.log_lines.size() == 2);
	CHECK(fixture.any_log_line_contains("SetExtState"));
	CHECK(fixture.any_log_line_contains("DeleteExtState"));
	CHECK_FALSE(fixture.any_log_line_contains("producer"));
}
