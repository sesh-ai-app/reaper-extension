// The production `ProjectContextSnapshotPublisher` (task 44.2, requirements 3.3, 6.3,
// 22.3, 29.7; design "Main-Thread Dispatcher").
//
// The Transport Client asks for a snapshot on every successful connection
// (requirement 3.3), and it asks from the Network Worker. Building a snapshot reads
// REAPER, which only the main-thread tick may do (requirement 22.3). So the request and
// the build are split across the two threads:
//
//   - `ProjectContextSnapshotRequestFlag` is what the Transport Client is given. Its
//     `publish_project_context_snapshot` sets an atomic flag and returns true. The flag
//     is the only thing it touches, so it is safe from the Network Worker.
//   - `publish_requested_project_context_snapshot` runs in the tick, as the dispatcher's
//     `RequestedWork`. It exchanges the flag for false and, if it was set, builds one
//     snapshot with the Context Builder and pushes one `state:project_context` onto the
//     outbound queue.
//
// Any number of requests between two ticks therefore produce one snapshot, and a tick
// with no request since the previous one builds none (Property 41).
//
// The flag returns true before anything is built, so "true" means "requested", not
// "sent". A project the source cannot read is reported by the tick's
// `SnapshotPublication`, which is where the log line belongs, because the network thread
// has nothing to add to it.
//
// The build goes through `ProjectContextBuilder::publish_on_connect`, which is the
// unprompted `state:project_context` with no requestId (requirement 6.3) and also tells
// the debounce a snapshot went out, so the change poll does not send the same project
// again a few ticks later.
//
// No JSON library: the builder is templated on the document and envelope types, and
// `transport/transport_client.h` needs none.
#ifndef SESH_AI_CONTEXT_PROJECT_CONTEXT_SNAPSHOT_REQUEST_H
#define SESH_AI_CONTEXT_PROJECT_CONTEXT_SNAPSHOT_REQUEST_H

#include <atomic>
#include <optional>

#include <context/project_context_builder.h>
#include <transport/queue_pair.h>
#include <transport/transport_client.h>

namespace sesh_ai::context {

	class ProjectContextSnapshotRequestFlag final : public transport::ProjectContextSnapshotPublisher {
	public:
		ProjectContextSnapshotRequestFlag() = default;

		// The Transport Client holds this by reference.
		ProjectContextSnapshotRequestFlag(const ProjectContextSnapshotRequestFlag&) = delete;
		ProjectContextSnapshotRequestFlag& operator=(const ProjectContextSnapshotRequestFlag&) = delete;
		ProjectContextSnapshotRequestFlag(ProjectContextSnapshotRequestFlag&&) = delete;
		ProjectContextSnapshotRequestFlag& operator=(ProjectContextSnapshotRequestFlag&&) = delete;

		// Network Worker, through the Transport Client. Safe from any thread.
		bool publish_project_context_snapshot() override
		{
			requested_.store(true, std::memory_order_release);

			return true;
		}

		// Main thread. True when a snapshot was requested since the last take, and clears
		// the request in the same step, so a request made while the snapshot is being
		// built is kept for the next tick rather than lost.
		bool take_request()
		{
			return requested_.exchange(false, std::memory_order_acq_rel);
		}

		bool request_pending() const
		{
			return requested_.load(std::memory_order_acquire);
		}

	private:
		std::atomic<bool> requested_{false};
	};

	// One tick's share. Empty when no snapshot was requested since the last tick, in
	// which case the builder is not called and REAPER is not read.
	template <typename JsonType, typename OutboundEnvelopeType>
	std::optional<SnapshotPublication> publish_requested_project_context_snapshot(
		ProjectContextSnapshotRequestFlag& request_flag,
		ProjectContextBuilder<JsonType, OutboundEnvelopeType>& builder,
		transport::ConcurrentQueue<OutboundEnvelopeType>& outbound_queue)
	{
		if (!request_flag.take_request()) {
			return std::nullopt;
		}

		return builder.publish_on_connect(outbound_queue);
	}

}

#endif
