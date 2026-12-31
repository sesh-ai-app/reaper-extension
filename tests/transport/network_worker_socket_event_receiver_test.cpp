// The production SocketEventReceiver (task 40.2).
//
// What matters is that each report from the io thread becomes exactly one inbox item of
// the matching kind, carrying what was reported unchanged, in the order reported, and
// that a report after the inbox closed reaches nothing. The worker's handling of each
// item is task 41's to test.

#include <optional>
#include <string>
#include <variant>

#include <catch2/catch_test_macros.hpp>

#if __has_include(<nlohmann/json.hpp>)
	#define SESH_AI_TESTS_HAVE_JSON 1
#else
	#define SESH_AI_TESTS_HAVE_JSON 0
#endif

#if SESH_AI_TESTS_HAVE_JSON

	#include <transport/network_worker_inbox_items.h>
	#include <transport/network_worker_socket_event_receiver.h>

namespace {

	using namespace sesh_ai::transport;

	// The oldest item, which must be of kind `Item`.
	template <typename Item>
	Item take_item_of_kind(NetworkWorkerInbox& inbox)
	{
		std::optional<NetworkWorkerInboxItem> taken_item = inbox.try_take();

		REQUIRE(taken_item.has_value());
		REQUIRE(std::holds_alternative<Item>(*taken_item));

		return std::get<Item>(std::move(*taken_item));
	}

}

TEST_CASE("each socket report becomes one inbox item, in order, carrying what was reported", "[transport][network_worker_socket_event_receiver]")
{
	NetworkWorkerInbox inbox;
	NetworkWorkerSocketEventReceiver receiver{inbox};

	receiver.certificate_refused("Refused the TLS certificate presented by sesh.example: certificate has expired.");
	receiver.handshake_rejected("expired_token");
	receiver.handshake_rejected("");
	receiver.handshake_accepted();
	receiver.inbound_envelope_text_received(R"({"type":"state:response"})");
	receiver.inbound_envelope_refused(SocketMessageConversionRefusal::too_deep);
	receiver.outbound_envelope_dropped("state:prompt", std::nullopt);
	receiver.outbound_envelope_dropped("tool:result", SocketMessageConversionRefusal::malformed_text);
	receiver.connection_dropped();

	REQUIRE(inbox.size() == 9);

	CHECK(take_item_of_kind<CertificateRefusedItem>(inbox).log_line
		== "Refused the TLS certificate presented by sesh.example: certificate has expired.");

	// The code is passed through unclassified, and an empty one stays empty.
	CHECK(take_item_of_kind<HandshakeRejectedItem>(inbox).server_rejection_code == "expired_token");
	CHECK(take_item_of_kind<HandshakeRejectedItem>(inbox).server_rejection_code.empty());

	take_item_of_kind<SocketConnectedItem>(inbox);

	CHECK(take_item_of_kind<InboundEnvelopeTextItem>(inbox).envelope_text == R"({"type":"state:response"})");

	CHECK(take_item_of_kind<InboundEnvelopeRefusedItem>(inbox).conversion_refusal
		== SocketMessageConversionRefusal::too_deep);

	const OutboundEnvelopeDroppedItem not_connected = take_item_of_kind<OutboundEnvelopeDroppedItem>(inbox);

	CHECK(not_connected.envelope_type == "state:prompt");
	CHECK_FALSE(not_connected.conversion_refusal.has_value());

	const OutboundEnvelopeDroppedItem not_convertible = take_item_of_kind<OutboundEnvelopeDroppedItem>(inbox);

	CHECK(not_convertible.envelope_type == "tool:result");
	REQUIRE(not_convertible.conversion_refusal.has_value());
	CHECK(*not_convertible.conversion_refusal == SocketMessageConversionRefusal::malformed_text);

	take_item_of_kind<SocketDisconnectedItem>(inbox);

	CHECK_FALSE(inbox.try_take().has_value());
}

TEST_CASE("a socket report after the inbox closed reaches nothing", "[transport][network_worker_socket_event_receiver]")
{
	NetworkWorkerInbox inbox;
	NetworkWorkerSocketEventReceiver receiver{inbox};

	REQUIRE(inbox.post(ShutDownItem{}) == inbox_post_outcome::queued);

	// A late close notification during teardown, and an envelope behind it.
	receiver.connection_dropped();
	receiver.inbound_envelope_text_received("{}");

	REQUIRE(inbox.size() == 1);
	take_item_of_kind<ShutDownItem>(inbox);
}

#endif
