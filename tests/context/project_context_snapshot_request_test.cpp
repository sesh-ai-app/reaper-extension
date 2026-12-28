// The production `ProjectContextSnapshotPublisher` and the tick that answers it
// (tasks 44.2 and 44.5, requirements 3.3, 6.3, 22.3, 29.7).
//
// The Transport Client's request sets a flag and returns true; the tick exchanges the
// flag and, if it was set, builds one snapshot and pushes one `state:project_context`.
// These cases drive the real Main-Thread Dispatcher, with the snapshot step as its
// requested work, over the real Context Builder and a project written by hand. The
// coalescing property itself is Property 41, in
// `tests/entry/latest_value_channels_property_test.cpp`.
//
// No REAPER and no JSON.
#include <cstddef>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <context/project_context_builder.h>
#include <context/project_context_snapshot_request.h>
#include <entry/main_thread_dispatcher.h>
#include <transport/queue_pair.h>
#include <transport/transport_client.h>

#include "project_context_test_doubles.h"

using sesh_ai::context::ProjectContextBuilder;
using sesh_ai::context::ProjectContextSnapshotRequestFlag;
using sesh_ai::context::SnapshotPublication;
using sesh_ai::context::project_context_state_envelope_type;
using sesh_ai::context::publish_requested_project_context_snapshot;
using sesh_ai_tests::StubDocument;
using sesh_ai_tests::StubOutboundEnvelope;
using sesh_ai_tests::StubProjectContextSource;
using sesh_ai_tests::plain_reading;

namespace {

	struct StubInboundEnvelope {
		std::string type;
	};

	using Builder = ProjectContextBuilder<StubDocument, StubOutboundEnvelope>;
	using Queues = sesh_ai::transport::QueuePair<StubInboundEnvelope, StubOutboundEnvelope>;
	using Dispatcher = sesh_ai::entry::MainThreadDispatcher<StubInboundEnvelope, StubOutboundEnvelope>;

	// The tick as the composition root will wire it: the snapshot step as the requested
	// work, and a sender that records what reached it.
	class SnapshotTickHarness {
	public:
		SnapshotTickHarness()
			: builder{source},
			dispatcher{
				queues,
				[](StubInboundEnvelope) {},
				[this](StubOutboundEnvelope envelope) { sent.push_back(std::move(envelope)); },
				[] {},
				sesh_ai::entry::TickBudget{},
				[this] {
					last_publication = publish_requested_project_context_snapshot(
						request_flag,
						builder,
						queues.outbound()
					);
				}
			}
		{
			source.reading = plain_reading();
		}

		SnapshotTickHarness(const SnapshotTickHarness&) = delete;
		SnapshotTickHarness& operator=(const SnapshotTickHarness&) = delete;
		SnapshotTickHarness(SnapshotTickHarness&&) = delete;
		SnapshotTickHarness& operator=(SnapshotTickHarness&&) = delete;

		StubProjectContextSource source;
		ProjectContextSnapshotRequestFlag request_flag;
		Builder builder;
		Queues queues;
		std::vector<StubOutboundEnvelope> sent;
		std::optional<SnapshotPublication> last_publication;
		Dispatcher dispatcher;
	};

}

TEST_CASE("a snapshot request sets the flag and returns true without building anything", "[context][snapshot_request]")
{
	StubProjectContextSource source;
	source.reading = plain_reading();
	ProjectContextSnapshotRequestFlag request_flag;
	sesh_ai::transport::ProjectContextSnapshotPublisher& publisher = request_flag;

	CHECK_FALSE(request_flag.request_pending());
	CHECK(publisher.publish_project_context_snapshot());
	CHECK(request_flag.request_pending());

	CHECK(source.project_reads == 0);
	CHECK(source.change_count_reads == 0);

	CHECK(request_flag.take_request());
	CHECK_FALSE(request_flag.request_pending());
	CHECK_FALSE(request_flag.take_request());
}

TEST_CASE("a tick with no snapshot request builds none", "[context][snapshot_request][dispatcher]")
{
	// Requirement 29.7, the 44.5 example: nothing requested, so REAPER is not read and
	// nothing is queued.
	SnapshotTickHarness harness;

	const sesh_ai::entry::TickReport report = harness.dispatcher.tick();

	CHECK_FALSE(report.requested_work_failed);
	CHECK_FALSE(harness.last_publication.has_value());
	CHECK(harness.source.project_reads == 0);
	CHECK(harness.source.change_count_reads == 0);
	CHECK_FALSE(harness.builder.has_built_a_snapshot());
	CHECK(harness.sent.empty());
}

TEST_CASE("a requested snapshot leaves as one state:project_context on the same tick", "[context][snapshot_request][dispatcher]")
{
	SnapshotTickHarness harness;

	harness.request_flag.publish_project_context_snapshot();

	const sesh_ai::entry::TickReport report = harness.dispatcher.tick();

	REQUIRE(harness.last_publication.has_value());
	CHECK(harness.last_publication->published);
	CHECK(harness.source.project_reads == 1);

	// Pushed before the outbound drain, so the same tick hands it to the sender.
	CHECK(report.outbound_envelopes_sent == 1);
	REQUIRE(harness.sent.size() == 1);
	CHECK(harness.sent[0].type == project_context_state_envelope_type);
	CHECK(harness.sent[0].request_id.empty());

	CHECK_FALSE(harness.request_flag.request_pending());

	// The request was answered, so the next tick builds none.
	harness.last_publication.reset();
	harness.dispatcher.tick();

	CHECK_FALSE(harness.last_publication.has_value());
	CHECK(harness.source.project_reads == 1);
	CHECK(harness.sent.size() == 1);
}

TEST_CASE("an unreadable project clears the request and queues nothing", "[context][snapshot_request][dispatcher]")
{
	// The request is answered with "could not read", not retried every tick. The next
	// connection asks again.
	SnapshotTickHarness harness;
	harness.source.reading.readable = false;

	harness.request_flag.publish_project_context_snapshot();
	harness.dispatcher.tick();

	REQUIRE(harness.last_publication.has_value());
	CHECK_FALSE(harness.last_publication->published);
	CHECK_FALSE(harness.last_publication->project_readable);
	CHECK(harness.sent.empty());
	CHECK_FALSE(harness.request_flag.request_pending());
}

TEST_CASE("requests from the network thread between two ticks produce one snapshot", "[context][snapshot_request][dispatcher]")
{
	SnapshotTickHarness harness;

	std::thread network_worker{[&harness] {
		for (int request = 0; request < 1000; ++request) {
			harness.request_flag.publish_project_context_snapshot();
		}
	}};

	network_worker.join();

	harness.dispatcher.tick();

	CHECK(harness.source.project_reads == 1);
	CHECK(harness.sent.size() == 1);
}
