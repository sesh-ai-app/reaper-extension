// What the Network Worker inbox carries, and the inbox type itself.
//
// One alternative per row of the design's inbox table, plus the certificate refused
// item task 41.1 adds. Each is posted by exactly one kind of thread:
//
//   Socket.IO io thread   socket connected, socket disconnected, handshake rejected,
//                         inbound envelope text, certificate refused
//   Main thread           outbound envelope, begin sign-in, sign out, redirect
//                         observed, and shut down at teardown step two
//   CEF UI thread         token exchange completion
//
// An item carries only what its producer saw. Deciding what it means is the worker's
// job, on the worker's thread (requirement 29.1). The io thread does not classify a
// rejection code and the main thread does not encode an envelope.
//
// Anything that can carry credential material holds it in a `secret_string`, so a
// dropped item zeroises what it held when the inbox destroys it: the redirect URL,
// whose query carries the authorization code, and the token exchange completion,
// whose response carries the tokens.

#ifndef SESH_AI_TRANSPORT_NETWORK_WORKER_INBOX_ITEMS_H
#define SESH_AI_TRANSPORT_NETWORK_WORKER_INBOX_ITEMS_H

#include <auth/secret_string.h>
#include <auth/token_manager.h>
#include <transport/envelope.h>
#include <transport/network_worker_inbox.h>

#include <cstdint>
#include <string>
#include <variant>

namespace sesh_ai::transport {

	// The server accepted the handshake. The worker calls `TransportClient::on_connected`.
	struct SocketConnectedItem {};

	// An established connection dropped. No code, because the library's close listener
	// has none to give (see `SocketIoConnection`). A drop that does carry a code arrives
	// as an `error:authentication` envelope, which the worker decodes itself and passes
	// to `on_disconnected`.
	struct SocketDisconnectedItem {};

	// The server refused the handshake. `server_rejection_code` is `data.code` off the
	// Socket.IO error packet, empty when the server sent none, and is passed unchanged
	// to `TransportClient::on_handshake_rejected`.
	struct HandshakeRejectedItem {
		std::string server_rejection_code;
	};

	// The text of one `envelope` event as it came off the socket, not yet decoded or
	// validated.
	struct InboundEnvelopeTextItem {
		std::string envelope_text;
	};

	// The main thread's outbound envelope, not yet encoded or validated.
	struct OutboundEnvelopeItem {
		OutboundEnvelope envelope;
	};

	// The panel asked to sign in. Whether that is allowed is decided on the worker.
	struct BeginSignInItem {};

	struct SignOutItem {};

	// A navigation the UI Host intercepted at the redirect URI, carried from the bridge
	// hand-off. Secret because the query carries the authorization code.
	struct RedirectObservedItem {
		auth::secret_string redirect_url;
	};

	// One completion of a token exchange.
	//
	// `exchange_identifier` names the exchange this completes, so a completion for an
	// earlier, timed-out exchange can be told apart from one for the current exchange
	// (requirement 29.9). Which identifier counts, and that only the first completion
	// for it does, is the token exchange completion slot's decision (task 42.1), not the
	// inbox's. The response is the Token Manager's own type, whose tokens are already
	// `secret_string`.
	struct TokenExchangeCompletionItem {
		std::uint64_t exchange_identifier = 0;
		auth::token_endpoint_response response;
	};

	// The line `describe_certificate_refusal` built on the io thread. The worker writes
	// it to the log, because the extension's log is not safe to call from the io thread.
	struct CertificateRefusedItem {
		std::string log_line;
	};

	// Teardown step two. Posting it closes the inbox (see transport/network_worker_inbox.h).
	struct ShutDownItem {};

	using NetworkWorkerInboxItem = std::variant<
		SocketConnectedItem,
		SocketDisconnectedItem,
		HandshakeRejectedItem,
		InboundEnvelopeTextItem,
		OutboundEnvelopeItem,
		BeginSignInItem,
		SignOutItem,
		RedirectObservedItem,
		TokenExchangeCompletionItem,
		CertificateRefusedItem,
		ShutDownItem>;

	struct ShutDownClosesInbox {
		bool operator()(const NetworkWorkerInboxItem& item) const
		{
			return std::holds_alternative<ShutDownItem>(item);
		}
	};

	using NetworkWorkerInbox = ClosableInbox<NetworkWorkerInboxItem, ShutDownClosesInbox>;

}

#endif
