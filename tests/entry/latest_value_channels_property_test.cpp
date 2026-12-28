// Property 41: Latest-value channels — requests coalesce, the newest state wins
// (task 44.4).
//
// **Validates: Requirements 29.7, 30.5**
//
// Three channels carry "the latest" from another thread to the main-thread tick, and
// each is checked over random sequences of writes between ticks:
//
//   - The snapshot request flag. For any number of requests between two ticks, the
//     second tick builds exactly one snapshot and pushes exactly one
//     `state:project_context`, and a tick with no request since the previous one builds
//     none. Driven through the real Main-Thread Dispatcher with the snapshot step as its
//     requested work, over the real Context Builder.
//   - The Sign-in slot. For any sequence of sign-in view states written between two
//     ticks, the second tick sends exactly one `view:sign_in_state`, carrying the last
//     state written. A tick after the application page finished loading sends the
//     latest state even if it was already sent. A tick with neither sends none.
//   - The connection status slot. For any sequence of statuses presented between two
//     ticks, the tick takes exactly one, the last presented, and a tick with none
//     presented takes nothing.
//
// Catch2 in this build has no generator library, so the inputs come from the seeded
// xorshift source the rest of the suite uses, and each half states a corpus guard so it
// cannot pass vacuously. No JSON library.
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <context/project_context_builder.h>
#include <context/project_context_snapshot_request.h>
#include <entry/main_thread_dispatcher.h>
#include <transport/queue_pair.h>
#include <transport/transport_client.h>
#include <ui/bridge_publishers.h>
#include <ui/sign_in_view.h>

#include "../context/project_context_test_doubles.h"
#include "../ui/main_thread_sign_in_test_doubles.h"

using sesh_ai::context::ProjectContextBuilder;
using sesh_ai::context::ProjectContextSnapshotRequestFlag;
using sesh_ai::context::project_context_state_envelope_type;
using sesh_ai::context::publish_requested_project_context_snapshot;
using sesh_ai::tests::MainThreadSignInHarness;
using sesh_ai::ui::SignInViewState;
using sesh_ai_tests::StubDocument;
using sesh_ai_tests::StubOutboundEnvelope;
using sesh_ai_tests::StubProjectContextSource;
using sesh_ai_tests::plain_reading;

namespace {

	class DeterministicBytes {
	public:
		explicit DeterministicBytes(std::uint32_t seed)
			: state_{seed == 0 ? 0x9e3779b9u : seed}
		{
		}

		std::uint32_t next()
		{
			state_ ^= state_ << 13;
			state_ ^= state_ >> 17;
			state_ ^= state_ << 5;

			return state_;
		}

		std::size_t below(std::size_t bound) { return static_cast<std::size_t>(next() % bound); }

	private:
		std::uint32_t state_;
	};

	constexpr std::uint32_t seed_count = 200;
	constexpr std::size_t maximum_intervals = 12;
	constexpr std::size_t maximum_writes_per_interval = 4;

	struct StubInboundEnvelope {
		std::string type;
	};

	using Builder = ProjectContextBuilder<StubDocument, StubOutboundEnvelope>;
	using Queues = sesh_ai::transport::QueuePair<StubInboundEnvelope, StubOutboundEnvelope>;
	using Dispatcher = sesh_ai::entry::MainThreadDispatcher<StubInboundEnvelope, StubOutboundEnvelope>;

	constexpr SignInViewState every_sign_in_state[] = {
		SignInViewState::signed_out,
		SignInViewState::awaiting_sign_in,
		SignInViewState::exchanging_code,
		SignInViewState::signed_in,
		SignInViewState::refreshing,
		SignInViewState::failed,
		SignInViewState::not_configured,
	};

	constexpr std::size_t sign_in_state_count = sizeof(every_sign_in_state) / sizeof(every_sign_in_state[0]);

	bool payload_carries_state(const std::string& payload, SignInViewState state)
	{
		const std::string expected_prefix =
			std::string{"{\"state\":\""} + std::string{sesh_ai::ui::to_schema_string(state)} + "\"";

		return payload.rfind(expected_prefix, 0) == 0;
	}

}

TEST_CASE("Property 41: snapshot requests between two ticks build exactly one snapshot, and none without a request", "[entry][latest_value_channels][property]")
{
	std::size_t intervals_with_several_requests = 0;
	std::size_t intervals_with_no_request = 0;

	for (std::uint32_t seed = 1; seed <= seed_count; ++seed) {
		DeterministicBytes bytes{seed};

		StubProjectContextSource source;
		source.reading = plain_reading();
		ProjectContextSnapshotRequestFlag request_flag;
		Builder builder{source};
		Queues queues;
		std::vector<StubOutboundEnvelope> sent;

		Dispatcher dispatcher{
			queues,
			[](StubInboundEnvelope) {},
			[&sent](StubOutboundEnvelope envelope) { sent.push_back(std::move(envelope)); },
			[] {},
			sesh_ai::entry::TickBudget{},
			[&request_flag, &builder, &queues] {
				publish_requested_project_context_snapshot(request_flag, builder, queues.outbound());
			}
		};

		const std::size_t interval_count = 1 + bytes.below(maximum_intervals);

		for (std::size_t interval = 0; interval < interval_count; ++interval) {
			const std::size_t request_count = bytes.below(maximum_writes_per_interval + 1);

			for (std::size_t request = 0; request < request_count; ++request) {
				REQUIRE(request_flag.publish_project_context_snapshot());
			}

			if (request_count == 0) {
				++intervals_with_no_request;
			} else if (request_count >= 2) {
				++intervals_with_several_requests;
			}

			const std::size_t reads_before = source.project_reads;
			const std::size_t sent_before = sent.size();

			dispatcher.tick();

			const std::size_t expected = request_count > 0 ? 1 : 0;

			INFO("seed " << seed << ", interval " << interval << ", " << request_count << " requests");
			CHECK(source.project_reads - reads_before == expected);
			REQUIRE(sent.size() - sent_before == expected);

			if (expected == 1) {
				CHECK(sent.back().type == project_context_state_envelope_type);
				CHECK(sent.back().request_id.empty());
			}

			CHECK_FALSE(request_flag.request_pending());
			CHECK(queues.outbound().empty());
		}
	}

	CHECK(intervals_with_several_requests >= 100);
	CHECK(intervals_with_no_request >= 100);
}

TEST_CASE("Property 41: states written to the Sign-in slot between two ticks send one view:sign_in_state carrying the last", "[entry][latest_value_channels][ui][main_thread_sign_in][property]")
{
	std::size_t intervals_with_several_writes = 0;
	std::size_t intervals_resent_after_page_load = 0;
	std::size_t quiet_intervals = 0;

	for (std::uint32_t seed = 1; seed <= seed_count; ++seed) {
		DeterministicBytes bytes{seed};
		MainThreadSignInHarness harness;

		// A browser to publish into. The first publish step is the one that considers
		// the automatic sign-in; nothing was written yet, so it sends no view.
		harness.create_browser();
		harness.publish();
		REQUIRE(harness.sign_in_state_messages() == 0);

		// Before the worker writes anything, the latest state is the one a launch with no
		// setting problem starts in.
		SignInViewState latest_state = SignInViewState::signed_out;
		const std::size_t interval_count = 1 + bytes.below(maximum_intervals);

		for (std::size_t interval = 0; interval < interval_count; ++interval) {
			const std::size_t write_count = bytes.below(maximum_writes_per_interval + 1);

			for (std::size_t write = 0; write < write_count; ++write) {
				const SignInViewState state = every_sign_in_state[bytes.below(sign_in_state_count)];

				harness.worker_writes(state);
				latest_state = state;
			}

			// A page load with nothing new written is the resend case.
			const bool page_loaded = bytes.below(4) == 0;

			if (page_loaded) {
				harness.main_thread_sign_in.note_application_page_loaded();
			}

			const std::size_t messages_before = harness.sign_in_state_messages();

			harness.publish();

			const bool something_to_send = write_count > 0 || page_loaded;
			const std::size_t messages_sent = harness.sign_in_state_messages() - messages_before;

			INFO("seed " << seed << ", interval " << interval << ", " << write_count << " writes, page loaded "
				<< page_loaded);

			if (write_count >= 2) {
				++intervals_with_several_writes;
			} else if (write_count == 0 && page_loaded) {
				++intervals_resent_after_page_load;
			} else if (write_count == 0) {
				++quiet_intervals;
			}

			if (!something_to_send) {
				CHECK(messages_sent == 0);
				continue;
			}

			REQUIRE(messages_sent == 1);
			CHECK(payload_carries_state(
				harness.browser_host.payloads_of(sesh_ai::ui::sign_in_state_bridge_message_name).back(),
				latest_state
			));
			CHECK(harness.main_thread_sign_in.current_state() == latest_state);
		}
	}

	CHECK(intervals_with_several_writes >= 100);
	CHECK(intervals_resent_after_page_load >= 20);
	CHECK(quiet_intervals >= 50);
}

TEST_CASE("Property 41: statuses presented between two ticks leave the connection status slot as the last one", "[entry][latest_value_channels][ui][property]")
{
	std::size_t intervals_with_several_statuses = 0;
	std::size_t intervals_with_no_status = 0;

	for (std::uint32_t seed = 1; seed <= seed_count; ++seed) {
		DeterministicBytes bytes{seed};
		std::size_t publication_requests = 0;
		sesh_ai::ui::DeferredConnectionStatePresenter presenter{[&publication_requests] { ++publication_requests; }};
		std::size_t next_attempt_count = 0;

		const std::size_t interval_count = 1 + bytes.below(maximum_intervals);

		for (std::size_t interval = 0; interval < interval_count; ++interval) {
			const std::size_t status_count = bytes.below(maximum_writes_per_interval + 1);
			std::optional<std::size_t> last_attempt_count;

			for (std::size_t status_index = 0; status_index < status_count; ++status_index) {
				sesh_ai::transport::connection_status status;

				// Distinct per write, so "the last one" is observable.
				status.consecutive_failed_attempts = ++next_attempt_count;
				status.state = bytes.below(2) == 0
					? sesh_ai::transport::connection_state::reconnecting
					: sesh_ai::transport::connection_state::connected;

				presenter.present_connection_status(status);
				last_attempt_count = status.consecutive_failed_attempts;
			}

			if (status_count == 0) {
				++intervals_with_no_status;
			} else if (status_count >= 2) {
				++intervals_with_several_statuses;
			}

			const std::optional<sesh_ai::transport::connection_status> taken = presenter.take_pending_status();

			INFO("seed " << seed << ", interval " << interval << ", " << status_count << " statuses");

			if (!last_attempt_count.has_value()) {
				CHECK_FALSE(taken.has_value());
				continue;
			}

			REQUIRE(taken.has_value());
			CHECK(taken->consecutive_failed_attempts == *last_attempt_count);
			CHECK_FALSE(presenter.take_pending_status().has_value());
		}

		CHECK(publication_requests == next_attempt_count);
	}

	CHECK(intervals_with_several_statuses >= 100);
	CHECK(intervals_with_no_status >= 100);
}
