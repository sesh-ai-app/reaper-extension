// The production `SocketEventReceiver`: one Network Worker inbox item per report.
//
// `SocketIoConnection` calls this on the Socket.IO client's io thread. Each call posts
// the matching item and does nothing else, so the io thread calls into no component
// (requirement 29.1) and the reports reach the worker in the order the io thread made
// them (requirement 29.2). Posting takes the inbox's lock for as long as a push takes
// and never waits for the worker. A post after the inbox has closed is dropped there
// (requirement 29.11), so a late close notification during teardown needs no check of
// its own.
//
// What each item means is decided on the worker: the rejection code is passed through
// unclassified, the envelope text undecoded, and the two log items are written to the
// log by the worker with `describe_outbound_envelope_dropped` and
// `describe_inbound_envelope_refused`, because the extension's log is not safe to call
// from the io thread.

#ifndef SESH_AI_TRANSPORT_NETWORK_WORKER_SOCKET_EVENT_RECEIVER_H
#define SESH_AI_TRANSPORT_NETWORK_WORKER_SOCKET_EVENT_RECEIVER_H

#include <transport/network_worker_inbox_items.h>
#include <transport/socket_message_conversion.h>
#include <transport/transport_client.h>

#include <optional>
#include <string>
#include <utility>

namespace sesh_ai::transport {

	class NetworkWorkerSocketEventReceiver final : public SocketEventReceiver {
	public:
		explicit NetworkWorkerSocketEventReceiver(NetworkWorkerInbox& inbox)
			: inbox_{inbox}
		{
		}

		void handshake_accepted() override
		{
			inbox_.post(SocketConnectedItem{});
		}

		void handshake_rejected(std::string server_rejection_code) override
		{
			inbox_.post(HandshakeRejectedItem{std::move(server_rejection_code)});
		}

		void connection_dropped() override
		{
			inbox_.post(SocketDisconnectedItem{});
		}

		void inbound_envelope_text_received(std::string envelope_text) override
		{
			inbox_.post(InboundEnvelopeTextItem{std::move(envelope_text)});
		}

		void inbound_envelope_refused(SocketMessageConversionRefusal conversion_refusal) override
		{
			inbox_.post(InboundEnvelopeRefusedItem{conversion_refusal});
		}

		void outbound_envelope_dropped(
			std::string envelope_type,
			std::optional<SocketMessageConversionRefusal> conversion_refusal
		) override
		{
			inbox_.post(OutboundEnvelopeDroppedItem{std::move(envelope_type), conversion_refusal});
		}

		void certificate_refused(std::string log_line) override
		{
			inbox_.post(CertificateRefusedItem{std::move(log_line)});
		}

	private:
		NetworkWorkerInbox& inbox_;
	};

}

#endif
