// The Main-Thread Dispatcher's `OutboundEnvelopeSender`, filled (task 44.2,
// requirements 4.5, 22.3, 29.1; design "Main-Thread Dispatcher").
//
// The tick drains the outbound queue and hands each envelope to this sender, which posts
// it to the Network Worker inbox as an outbound envelope item. It does not encode,
// validate, or send. Those happen on the Network Worker (requirements 4.5, 29.4), and
// the main thread never calls into the Transport Client (requirement 29.1). Posting is a
// lock and a push, so the tick does not wait on the network.
//
// An envelope posted after the inbox closed at teardown is dropped by the inbox
// (requirement 29.11). In practice none is, because the timer is unregistered before the
// Network Worker is stopped.
//
// Templated on the envelope, the item, and the inbox, because the production item type
// is in `transport/network_worker_inbox_items.h`, which includes `transport/envelope.h`
// and so nlohmann. This header needs no JSON library, so the suite builds it without
// one. The production binding is
//
//   outbound_envelope_sender_posting_to<transport::OutboundEnvelope, transport::OutboundEnvelopeItem>(
//       network_worker_inbox)
//
// The inbox must outlive the dispatcher holding the sender.
#ifndef SESH_AI_TRANSPORT_OUTBOUND_ENVELOPE_SENDER_H
#define SESH_AI_TRANSPORT_OUTBOUND_ENVELOPE_SENDER_H

#include <functional>
#include <utility>

namespace sesh_ai::transport {

	template <typename OutboundEnvelopeType, typename OutboundEnvelopeItemType, typename Inbox>
	std::function<void(OutboundEnvelopeType)> outbound_envelope_sender_posting_to(Inbox& inbox)
	{
		return [&inbox](OutboundEnvelopeType envelope) {
			inbox.post(OutboundEnvelopeItemType{std::move(envelope)});
		};
	}

}

#endif
