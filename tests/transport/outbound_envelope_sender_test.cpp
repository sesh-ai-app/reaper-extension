// The filled `OutboundEnvelopeSender` (task 44.2, requirements 4.5, 22.3, 29.1).
//
// The sender posts each outbound envelope to the Network Worker inbox, unchanged and in
// the order the tick drained it, and does nothing else: no encoding and no send. The
// first cases use a stub item and envelope over the real `ClosableInbox`, so they need
// no JSON library. Where nlohmann is installed, the last case binds the production
// types, `OutboundEnvelope` and `OutboundEnvelopeItem` over `NetworkWorkerInbox`.
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <entry/main_thread_dispatcher.h>
#include <transport/network_worker_inbox.h>
#include <transport/outbound_envelope_sender.h>
#include <transport/queue_pair.h>

#if __has_include(<nlohmann/json.hpp>)
	#include <nlohmann/json.hpp>
	#include <transport/envelope.h>
	#include <transport/network_worker_inbox_items.h>
#endif

using sesh_ai::transport::ClosableInbox;
using sesh_ai::transport::outbound_envelope_sender_posting_to;

namespace {

	struct StubInboundEnvelope {
		std::string type;
	};

	struct StubOutboundEnvelope {
		std::string type;
		std::string request_id;
		std::string payload;
	};

	struct StubOutboundEnvelopeItem {
		StubOutboundEnvelope envelope;
	};

	struct StubShutDownItem {};

	using StubInboxItem = std::variant<StubOutboundEnvelopeItem, StubShutDownItem>;

	struct StubShutDownClosesInbox {
		bool operator()(const StubInboxItem& item) const
		{
			return std::holds_alternative<StubShutDownItem>(item);
		}
	};

	using StubInbox = ClosableInbox<StubInboxItem, StubShutDownClosesInbox>;

	std::vector<StubOutboundEnvelope> take_posted_envelopes(StubInbox& inbox)
	{
		std::vector<StubOutboundEnvelope> envelopes;

		while (std::optional<StubInboxItem> item = inbox.try_take()) {
			REQUIRE(std::holds_alternative<StubOutboundEnvelopeItem>(*item));
			envelopes.push_back(std::get<StubOutboundEnvelopeItem>(*item).envelope);
		}

		return envelopes;
	}

}

TEST_CASE("the outbound envelope sender posts the envelope to the inbox unchanged", "[transport][outbound_envelope_sender]")
{
	StubInbox inbox;
	const auto send = outbound_envelope_sender_posting_to<StubOutboundEnvelope, StubOutboundEnvelopeItem>(inbox);

	send(StubOutboundEnvelope{"response:list_tracks", "request-1", "{\"tracks\":[]}"});

	const std::vector<StubOutboundEnvelope> posted = take_posted_envelopes(inbox);

	REQUIRE(posted.size() == 1);
	CHECK(posted[0].type == "response:list_tracks");
	CHECK(posted[0].request_id == "request-1");
	CHECK(posted[0].payload == "{\"tracks\":[]}");
}

TEST_CASE("a tick posts every drained outbound envelope to the inbox in order", "[transport][outbound_envelope_sender][dispatcher]")
{
	using StubQueues = sesh_ai::transport::QueuePair<StubInboundEnvelope, StubOutboundEnvelope>;
	using StubDispatcher = sesh_ai::entry::MainThreadDispatcher<StubInboundEnvelope, StubOutboundEnvelope>;

	StubQueues queues;
	StubInbox inbox;
	StubDispatcher dispatcher{
		queues,
		[](StubInboundEnvelope) {},
		outbound_envelope_sender_posting_to<StubOutboundEnvelope, StubOutboundEnvelopeItem>(inbox),
		[] {}
	};

	queues.outbound().push(StubOutboundEnvelope{"state:project_context", "", "first"});
	queues.outbound().push(StubOutboundEnvelope{"response:get_tempo", "request-2", "second"});
	queues.outbound().push(StubOutboundEnvelope{"stream:end", "request-3", "third"});

	const sesh_ai::entry::TickReport report = dispatcher.tick();

	CHECK(report.outbound_envelopes_sent == 3);
	CHECK(report.outbound_send_failures == 0);
	CHECK(queues.outbound().empty());

	const std::vector<StubOutboundEnvelope> posted = take_posted_envelopes(inbox);

	REQUIRE(posted.size() == 3);
	CHECK(posted[0].payload == "first");
	CHECK(posted[1].payload == "second");
	CHECK(posted[2].payload == "third");
}

TEST_CASE("an envelope sent after the inbox closed reaches nothing", "[transport][outbound_envelope_sender]")
{
	StubInbox inbox;
	const auto send = outbound_envelope_sender_posting_to<StubOutboundEnvelope, StubOutboundEnvelopeItem>(inbox);

	inbox.post(StubShutDownItem{});
	REQUIRE(inbox.is_closed());

	send(StubOutboundEnvelope{"response:list_tracks", "request-1", "{}"});

	CHECK(inbox.size() == 1);
}

#if __has_include(<nlohmann/json.hpp>)

TEST_CASE("the production sender posts an OutboundEnvelopeItem carrying the document unencoded", "[transport][outbound_envelope_sender]")
{
	using sesh_ai::transport::NetworkWorkerInbox;
	using sesh_ai::transport::NetworkWorkerInboxItem;
	using sesh_ai::transport::OutboundEnvelope;
	using sesh_ai::transport::OutboundEnvelopeItem;

	NetworkWorkerInbox inbox;
	const auto send = outbound_envelope_sender_posting_to<OutboundEnvelope, OutboundEnvelopeItem>(inbox);

	OutboundEnvelope envelope;
	envelope.type = "state:project_context";
	envelope.payload = nlohmann::json{{"projectName", "Sesh Test Session"}};

	send(envelope);

	std::optional<NetworkWorkerInboxItem> item = inbox.try_take();

	REQUIRE(item.has_value());
	REQUIRE(std::holds_alternative<OutboundEnvelopeItem>(*item));

	const OutboundEnvelope& posted = std::get<OutboundEnvelopeItem>(*item).envelope;

	CHECK(posted.type == "state:project_context");
	CHECK(posted.request_id.empty());
	CHECK(posted.payload.is_object());
	CHECK(posted.payload == envelope.payload);
	CHECK_FALSE(inbox.try_take().has_value());
}

#endif
