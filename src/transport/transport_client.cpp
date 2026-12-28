// The socket.io-client-cpp half of the Transport Client.
//
// This is the only translation unit in the extension that includes the Socket.IO
// client, websocketpp, or asio. Everything worth testing is in transport_client.h,
// behind `SocketConnection` — see that header for why, and for the four properties it
// makes structural. What is left here is the library call sequence, the posting of every
// library call onto the io thread, and the translation of the library's callbacks into
// `SocketEventReceiver` reports, which the production receiver posts to the Network
// Worker inbox.
//
// ---------------------------------------------------------------------------
// It is compiled into the shared library only, and always in full
//
// CMakeLists.txt fetches the Socket.IO client at commit
// 3b7be7e4173b5bdeed393966e3274f65d513a280 in the configure that creates the shared
// library, and in no other. The Catch2 suite does not compile this file, so a
// contributor with no vcpkg and no OpenSSL still configures, builds, and runs it.
//
// The includes below are unconditional. This file used to sit behind
// `__has_include(<sio_client.h>)` and compiled to an empty object while the dependency
// was unpopulated, which meant the transport could vanish from the extension with
// nothing failing. Now a library build that cannot find `sio_client.h` is a compile
// error here, and CMakeLists.txt stops configuration before that when the fetch did not
// produce the header or the TLS target.
//
// ---------------------------------------------------------------------------
// The pin is an untagged `master` commit, and the handshake `auth` is why
//
// Requirement 3.1 puts the access token, `clientType`, and `protocolVersion` in the
// Socket.IO handshake `auth`, and the server reads exactly that — `socket.handshake.auth`
// in `readHandshakeAuth`, with no fallback to the query string or the headers.
//
// No tagged release of this library can do that. At tag 3.1.0 — released 2021-10-12 and
// still the newest tag upstream has cut — `sio::client::connect` has three overloads and
// none of them takes an auth message; `query` arrives as `socket.handshake.query` and
// `http_extra_headers` as `socket.handshake.headers`, neither of which the server reads.
// The overloads taking `const message::ptr& auth` landed on `master` six weeks after that
// tag, in upstream #335, and have never been released.
//
// So the pin is an untagged `master` commit, 3b7be7e (tip of master, 2025-08-28), rather
// than a release. `src/sio_client.h` at that commit declares the overload this file calls:
//
//     void connect(const std::string& uri, const std::map<std::string,std::string>& query,
//                  const std::map<std::string,std::string>& http_extra_headers,
//                  const message::ptr& auth);
//
// which is the signature `SocketIoConnection::open` calls below, in that argument order
// and with that const-ness — checked against the header at the pinned commit rather than
// taken from a changelog. Empty maps for `query` and `http_extra_headers`: the three
// fields requirement 3.1 names belong in `auth` and nowhere else, and a token in a query
// string is a token in the server's access log. DEPENDENCIES.md records what pinning past
// a release costs, and the forking alternative that was rejected.
//
// ---------------------------------------------------------------------------
// TLS is a compile-time property of this library, so it is checked at compile time
//
// Requirement 26.3 is TLS on every outbound connection. `SecureEndpoint` makes a
// plaintext URL unconstructable, and on its own that would not be enough: this library
// selects the scheme from the `SIO_TLS` build define and *rewrites* whatever URL it is
// given, so a non-TLS build silently connects `ws://` to the `https://` URL it was
// handed. A runtime assertion would not see it, because from this side the URL still
// says `https`.
//
// So the check is `#error`. A build without `SIO_TLS` does not produce a plaintext
// extension; it produces no extension.
//
// ---------------------------------------------------------------------------
// The server's certificate is verified, by a patch to the library
//
// At the pin the library's TLS setup sets no verify mode and loads no trust roots, so
// OpenSSL would complete the handshake with any certificate and the `auth` carrying
// the access token would go to whoever answered (DEPENDENCIES.md, "What the pinned
// commit does with TLS and threads"). CMakeLists.txt applies
// cmake/patches/socket-io-client-verify-peer.patch when it fetches the library. The
// patch sets `verify_peer`, checks the host name with
// `asio::ssl::rfc2818_verification`, and adds two `sio::client_options` hooks, which
// the constructor below fills: the operating system's trust roots
// (transport/platform_trust_roots.h) and a report of a refusal. SNI needs nothing:
// websocketpp already sends the URL's host.
//
// A refused certificate fails the TLS handshake, so the WebSocket never opens and the
// Socket.IO CONNECT packet that carries the `auth` is never written. The library then
// calls the fail listener with no error packet before it, so the TransportClient sees
// an empty code, `network_or_timeout`, and backs off. The `sio::client_options`
// fields do not exist in an unpatched library, so this file does not compile against
// one.
//
// ---------------------------------------------------------------------------
// The library's own reconnection is switched off
//
// `set_reconnect_attempts(0)`. The library reconnects by replaying the URL and query
// string it was first given, so an internally-reconnected socket presents the token
// from the original handshake — the stale handshake requirement 3.2 exists to prevent.
// Every attempt originates in `TransportClient`, which builds a fresh auth each time.
//
// The transport is WebSocket only, which is this library's single documented limitation
// and is fine here: the extension connects from the producer's own machine rather than
// through a corporate proxy, and the URL it builds carries `transport=websocket` with no
// long-polling fallback.
//
// ---------------------------------------------------------------------------
// Everything the library is asked to do happens on its io thread
//
// Task 35.1 found `sio::socket::emit` unsafe off the io thread: a close there can null
// the socket's client pointer while an `emit` from another thread is using it
// (DEPENDENCIES.md, "What the pinned commit does with TLS and threads"). So the client is
// constructed with an `io_context` this connection owns (transport/socket_io_executor.h),
// and `send_envelope` and `close` post their work onto it. `open` posts the handshake's
// preparation and then calls `connect`, which only records the URL and starts the loop.
// The Network Worker never calls `emit`, and never touches the state below, which is
// read and written on the io thread alone.
//
// ---------------------------------------------------------------------------
// The handshake `auth` is one object, refilled for each attempt
//
// The library gives each namespace socket the `auth` the client held when the socket was
// created, and sends that object in every CONNECT the socket ever writes. A socket
// survives a dropped transport, so passing a new `auth` to the next `connect` would not
// reach it: the reconnection would present the token of the handshake that created the
// socket, the stale handshake requirement 3.2 exists to prevent. Creating the socket
// before the first `connect` is worse, because it then holds no `auth` at all and the
// server refuses it with `missing_token`.
//
// So every `connect` is given the same object, `LibrarySide::handshake_auth_message`, and
// every socket the library creates holds it. `open` posts this attempt's token into it
// ahead of `connect`, so the write runs on the io thread before the library's connection
// work, and the token is erased again when the transport opens, by which point every
// CONNECT packet has been serialized. Between those two moments the token lives in that
// object, and in the posted work as a `secret_string`. The `auth` is
// `{ token, clientType: "extension", protocolVersion }`, which is what the server's
// `readHandshakeAuth` and `resolveClientType` read. The server checks `token` and
// `clientType`, does not yet compare `protocolVersion` (open question 4), and defaults the
// optional `locale` to `en` (open question 22). `token` is the Cognito access token,
// because `middleware/jwt-auth.js` requires `token_use` of `access`, a valid `iss`, and an
// unexpired `exp`.
//
// ---------------------------------------------------------------------------
// How an attempt ends
//
// Read against the pinned commit, not assumed:
//
//   - A middleware refusal is a CONNECT_ERROR packet carrying
//     `{ message, data: { code } }`. The library hands it to the socket's error listener
//     and does nothing else. The transport stays open, and the fail listener does not
//     fire, because that listener is for a transport that never opened. So the refusal
//     is reported from the error listener, with `data.code`, and the transport is closed
//     there, since the next `connect` does nothing while one is open.
//   - A transport that never opened (DNS, TCP, TLS, a refused certificate) reaches the
//     fail listener, with no code.
//   - A connection the server ends reaches the close listener with
//     `close_reason_normal`, the same reason this side's own close produces, and a
//     DISCONNECT packet reaches the socket close listener first. So the reason is not
//     read. The io thread keeps a phase instead: a requested close sets it to idle
//     before closing, and a close that finds the phase idle reports nothing.
//
// Each attempt `open` started therefore ends in exactly one report, and an accepted one
// in exactly one drop, whichever listeners fire.
//
// The next `connect` joins the previous connection's loop, so it waits for that loop to
// end. At the pin a CONNECT packet starts a 20 second timer on the socket that only the
// server's CONNECT answer cancelled, and a close a 3 second one, and either kept the loop
// running after the transport closed. The patch in cmake/patches/ cancels both when a
// CONNECT_ERROR arrives or the transport closes (DEPENDENCIES.md, "The connection
// timer"), so the retry after a refused handshake (requirement 3.6) waits only for the
// WebSocket close.
//
// An attempt requested while the previous transport is still open, which is the usual
// case after `expired_token` (requirement 17.6), closes it first and then connects, as
// one attempt with no backoff. transport/socket_io_attempt_start.h says how.

#include <transport/transport_client.h>
#include <transport/platform_trust_roots.h>
#include <transport/socket_io_attempt_start.h>
#include <transport/socket_io_executor.h>
#include <transport/socket_message_conversion.h>

#ifndef SIO_TLS
#error "The Sesh AI extension requires socket.io-client-cpp built with SIO_TLS. Without it the client rewrites every URL to ws:// and requirement 26.3 (TLS on every outbound connection) cannot hold. See DEPENDENCIES.md."
#endif

#include <nlohmann/json.hpp>
#include <sio_client.h>
#include <sio_message.h>
#include <sio_socket.h>

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sesh_ai::transport {

	namespace {

		// `sio::message` as the minimal message interface that
		// transport/socket_message_conversion.h is written over. The readers forward to
		// the library's getters and are reached only for the kind `kind_of` named, so
		// none of the base class's `assert(false)` getters is called. Every flag the
		// pinned commit defines is mapped, and anything else is `unrecognised` and
		// refused.
		struct SioMessageAdapter {
			using message_pointer = sio::message::ptr;

			static SocketMessageKind kind_of(const message_pointer& message)
			{
				switch (message->get_flag()) {
					case sio::message::flag_null:
						return SocketMessageKind::null;
					case sio::message::flag_boolean:
						return SocketMessageKind::boolean;
					case sio::message::flag_integer:
						return SocketMessageKind::integer;
					case sio::message::flag_double:
						return SocketMessageKind::floating_point;
					case sio::message::flag_string:
						return SocketMessageKind::string;
					case sio::message::flag_binary:
						return SocketMessageKind::binary;
					case sio::message::flag_array:
						return SocketMessageKind::array;
					case sio::message::flag_object:
						return SocketMessageKind::object;
				}

				return SocketMessageKind::unrecognised;
			}

			static bool boolean_value(const message_pointer& message)
			{
				return message->get_bool();
			}

			static std::int64_t integer_value(const message_pointer& message)
			{
				return message->get_int();
			}

			static double floating_point_value(const message_pointer& message)
			{
				return message->get_double();
			}

			static const std::string& string_value(const message_pointer& message)
			{
				return message->get_string();
			}

			// Through a const reference, so the const overloads are the ones called.
			static const std::vector<message_pointer>& array_elements(const message_pointer& message)
			{
				const sio::message& read_only_message = *message;
				return read_only_message.get_vector();
			}

			static const std::map<std::string, message_pointer>& object_members(
				const message_pointer& message
			)
			{
				const sio::message& read_only_message = *message;
				return read_only_message.get_map();
			}

			static message_pointer make_null()
			{
				return sio::null_message::create();
			}

			static message_pointer make_boolean(const bool value)
			{
				return sio::bool_message::create(value);
			}

			static message_pointer make_integer(const std::int64_t value)
			{
				return sio::int_message::create(value);
			}

			static message_pointer make_floating_point(const double value)
			{
				return sio::double_message::create(value);
			}

			static message_pointer make_string(std::string value)
			{
				return sio::string_message::create(std::move(value));
			}

			static message_pointer make_array(std::vector<message_pointer> elements)
			{
				message_pointer array = sio::array_message::create();
				array->get_vector() = std::move(elements);
				return array;
			}

			static message_pointer make_object(std::map<std::string, message_pointer> members)
			{
				message_pointer object = sio::object_message::create();
				object->get_map() = std::move(members);
				return object;
			}
		};

	}

	// The conversion's production types, instantiated here so that a library or JSON
	// change that breaks the adapter fails this build now, rather than at task 40.2's
	// first use of it. envelope_codec.cpp's explicit instantiations do the same for the
	// codec.
	template SocketMessageToTextOutcome
		convert_socket_message_to_json_text<nlohmann::json, SioMessageAdapter>(
			const sio::message::ptr&
		) noexcept;
	template TextToSocketMessageOutcome<sio::message::ptr>
		convert_json_text_to_socket_message<nlohmann::json, SioMessageAdapter>(
			std::string_view
		) noexcept;

	namespace {

		// The server attaches its stable rejection code as `data.code` on the
		// CONNECT_ERROR payload. Read defensively: this is untrusted input arriving
		// before the connection is established, and every shape that is not the one
		// expected reads as "no code", which classifies as a network failure and backs
		// off.
		std::string read_server_rejection_code(const sio::message::ptr& error_message)
		{
			if (!error_message || error_message->get_flag() != sio::message::flag_object) {
				return std::string{};
			}

			const std::map<std::string, sio::message::ptr>& fields = error_message->get_map();

			const auto data_field = fields.find("data");

			if (data_field == fields.end()
				|| !data_field->second
				|| data_field->second->get_flag() != sio::message::flag_object) {
				return std::string{};
			}

			const std::map<std::string, sio::message::ptr>& data = data_field->second->get_map();

			const auto code_field = data.find("code");

			if (code_field == data.end()
				|| !code_field->second
				|| code_field->second->get_flag() != sio::message::flag_string) {
				return std::string{};
			}

			return code_field->second->get_string();
		}

		// Where the current attempt stands, as the io thread has seen it. See "How an
		// attempt ends" in the file comment.
		enum class connection_phase {
			// No attempt this side is waiting on: before the transport opens, after an
			// attempt ended, and after a requested close.
			idle,

			// The transport opened and the CONNECT packet carrying the `auth` was sent.
			// The server's middleware has not answered.
			handshake_in_flight,

			// The middleware accepted the handshake.
			connected
		};

		// Every listener body runs inside this. An exception escaping into the
		// library's io loop would end `run` and, from the thread it runs on,
		// `std::terminate` REAPER. What can throw here is an allocation in a receiver
		// post, and losing that one report is the lesser harm.
		template <typename Work>
		void run_without_throwing(Work&& work) noexcept
		{
			try {
				work();
			} catch (...) {
			}
		}

	}

	struct SocketIoConnection::LibrarySide {
		explicit LibrarySide(SocketEventReceiver& receiver)
			: event_receiver{receiver}
		{
		}

		SocketEventReceiver& event_receiver;

		// Declared before the client, so it is destroyed after it: the `io_context`
		// must outlive the client (task 35.1).
		SocketIoExecutor executor;

		std::unique_ptr<sio::client> client;

		// The handshake `auth` object, one for the life of the client. See "The
		// handshake `auth` is one object" in the file comment. Its fields are written and
		// cleared on the io thread only.
		const sio::message::ptr handshake_auth_message = sio::object_message::create();

		// Read and written on the io thread only, so they need no lock.
		connection_phase phase = connection_phase::idle;
		bool is_closing_at_request = false;
		sio::socket::ptr socket;

		// Posted by `open` ahead of `connect`, so it runs before the library's own
		// connection work. Fills the shared `auth` object with this attempt's token.
		void prepare_handshake(const auth::secret_string& access_token)
		{
			is_closing_at_request = false;

			std::map<std::string, sio::message::ptr>& fields = handshake_auth_message->get_map();

			// `reveal()` is the one route to a `secret_string`'s characters. This is
			// the legitimate use of it: the server reads the token from here.
			fields[std::string{handshake_auth_token_field}] =
				sio::string_message::create(access_token.reveal());
			fields[std::string{handshake_auth_client_type_field}] =
				sio::string_message::create(std::string{HandshakeAuth::client_type()});
			fields[std::string{handshake_auth_protocol_version_field}] =
				sio::string_message::create(std::string{HandshakeAuth::protocol_version()});
		}

		// The token is needed only until the CONNECT packet is serialized, which
		// happens inside the library's open handler before the open listener runs.
		void clear_handshake_token()
		{
			handshake_auth_message->get_map().erase(std::string{handshake_auth_token_field});
		}

		// The transport opened. Every socket has sent its CONNECT packet by now, so the
		// token goes, and the socket that sent it gets this side's listeners. They are
		// installed here, on every connection, because the library replaces the socket
		// after a namespace close and a replacement has none.
		void on_transport_opened()
		{
			clear_handshake_token();

			if (is_closing_at_request) {
				client->close();

				return;
			}

			socket = client->socket();

			socket->on_error([this](const sio::message::ptr& error_message) {
				run_without_throwing([&] { on_handshake_refused(error_message); });
			});

			socket->on(std::string{envelope_event_name}, [this](sio::event& event) {
				run_without_throwing([&] { on_envelope_event(event); });
			});

			phase = connection_phase::handshake_in_flight;
		}

		void on_handshake_accepted()
		{
			if (phase != connection_phase::handshake_in_flight) {
				return;
			}

			phase = connection_phase::connected;
			event_receiver.handshake_accepted();
		}

		// The middleware refused the handshake. The library reports this through the
		// socket's error listener only: the transport stays open, so the fail listener
		// never fires for it. The transport is closed here, because the next attempt's
		// `connect` does nothing while one is open.
		void on_handshake_refused(const sio::message::ptr& error_message)
		{
			if (phase != connection_phase::handshake_in_flight) {
				return;
			}

			phase = connection_phase::idle;
			socket.reset();

			event_receiver.handshake_rejected(read_server_rejection_code(error_message));

			client->close();
		}

		// The transport never opened: DNS, TCP, a refused certificate, a refused
		// WebSocket upgrade. No server code is possible.
		void on_transport_failed()
		{
			clear_handshake_token();

			if (is_closing_at_request) {
				return;
			}

			phase = connection_phase::idle;
			socket.reset();

			event_receiver.handshake_rejected(std::string{});
		}

		// The transport closed, or the namespace did. Both listeners come here, and
		// whichever is first reports, because the phase is idle for the second.
		//
		// The close reason is not read. The library calls a server-initiated close
		// `close_reason_normal` as well as this side's own, so it cannot tell a drop from
		// a requested close. The phase can: a requested close set it to idle first.
		void on_connection_ended()
		{
			const connection_phase phase_before = phase;

			phase = connection_phase::idle;
			socket.reset();
			clear_handshake_token();

			if (phase_before == connection_phase::connected) {
				event_receiver.connection_dropped();
			} else if (phase_before == connection_phase::handshake_in_flight) {
				event_receiver.handshake_rejected(std::string{});
			}

			// A namespace can close under an open transport: the library's 20 second
			// wait for the server's CONNECT answer, or a DISCONNECT packet. Closed so
			// the next `connect` is not a no-op.
			if (phase_before != connection_phase::idle && client->opened()) {
				client->close();
			}
		}

		void close_at_request()
		{
			is_closing_at_request = true;
			phase = connection_phase::idle;
			socket.reset();
			clear_handshake_token();

			if (client->opened()) {
				client->close();
			}
		}

		// Requirement 29.6, the second check. The connection is read here, on the io
		// thread, when the send runs, which may be long after it was posted. The library
		// would queue an `emit` on an unconnected socket and replay it on the next
		// connection, so an envelope that finds no connection is dropped and reported.
		void send_envelope(const std::string& envelope_type, const std::string& envelope_text)
		{
			if (phase != connection_phase::connected || !socket) {
				event_receiver.outbound_envelope_dropped(envelope_type, std::nullopt);

				return;
			}

			TextToSocketMessageOutcome<sio::message::ptr> converted =
				convert_json_text_to_socket_message<nlohmann::json, SioMessageAdapter>(envelope_text);

			if (converted.refusal.has_value()) {
				event_receiver.outbound_envelope_dropped(envelope_type, converted.refusal);

				return;
			}

			socket->emit(std::string{envelope_event_name}, sio::message::list{converted.message});
		}

		// One inbound `envelope` event, turned into text and posted. Nothing else: the
		// worker decodes and validates it (requirement 29.4). An event that arrives
		// after a requested close is not reported, by the rule on SocketEventReceiver.
		void on_envelope_event(const sio::event& event)
		{
			if (phase != connection_phase::connected) {
				return;
			}

			SocketMessageToTextOutcome converted =
				convert_socket_message_to_json_text<nlohmann::json, SioMessageAdapter>(event.get_message());

			if (converted.refusal.has_value()) {
				event_receiver.inbound_envelope_refused(*converted.refusal);

				return;
			}

			event_receiver.inbound_envelope_text_received(std::move(converted.text));
		}
	};

	SocketIoConnection::SocketIoConnection(SocketEventReceiver& event_receiver)
		: library_side_{std::make_unique<LibrarySide>(event_receiver)}
	{
		LibrarySide* const side = library_side_.get();

		sio::client_options options;

		// The posting mechanism task 35.1 found. The library runs its connection loop
		// on this `io_context`, so work posted to the executor runs on the io thread.
		options.io_context = side->executor.io_context();

		// The two hooks the certificate patch adds (decision D7). The patch sets
		// verify_peer and the host name check itself, whatever is supplied here; these
		// supply the trust roots and hear about a refusal.
		options.load_tls_trust_roots = &add_platform_trust_roots;

		// The patch catches anything thrown from here, because the call arrives
		// through OpenSSL's C callback. Catching here as well keeps that a backstop.
		options.tls_certificate_refused = [side](const std::string& host, const std::string& reason) {
			run_without_throwing([&] {
				side->event_receiver.certificate_refused(describe_certificate_refusal(host, reason));
			});
		};

		side->client = std::make_unique<sio::client>(options);

		// See the file comment. Reconnection belongs to TransportClient because only
		// TransportClient builds a fresh token for it.
		side->client->set_reconnect_attempts(0);

		// The library's default logging writes the connection URL, and the URL is
		// assembled with a query string. Quiet rather than default so that nothing this
		// library decides to log can carry anything from the handshake (requirement
		// 26.4).
		side->client->set_logs_quiet();

		// The transport opened. `set_open_listener` fires on the engine.io transport
		// opening, before the server's middleware has seen the `auth`.
		side->client->set_open_listener([side] {
			run_without_throwing([&] { side->on_transport_opened(); });
		});

		// The namespace is connected, which is after the server's handshake middleware
		// accepted the token and the client type.
		side->client->set_socket_open_listener([side](const std::string&) {
			run_without_throwing([&] { side->on_handshake_accepted(); });
		});

		side->client->set_fail_listener([side] {
			run_without_throwing([&] { side->on_transport_failed(); });
		});

		side->client->set_close_listener([side](const sio::client::close_reason&) {
			run_without_throwing([&] { side->on_connection_ended(); });
		});

		side->client->set_socket_close_listener([side](const std::string&) {
			run_without_throwing([&] { side->on_connection_ended(); });
		});
	}

	SocketIoConnection::~SocketIoConnection()
	{
		if (!library_side_ || !library_side_->client) {
			return;
		}

		sio::client& client = *library_side_->client;

		client.clear_con_listeners();
		client.clear_socket_listeners();
		client.sync_close();

		// The client goes before the executor, which the member order would also
		// ensure. Explicit because it is the one ordering here that must not change.
		library_side_->client.reset();
	}

	bool SocketIoConnection::open(
		const SecureEndpoint& endpoint,
		const HandshakeAuth& handshake_auth
	)
	{
		LibrarySide* const side = library_side_.get();

		// A copy, carried in the posted work and zeroised when that work is destroyed.
		// The `HandshakeAuth` itself stays the caller's local.
		const auth::secret_string access_token = handshake_auth.access_token();

		// The library's `connect` does nothing while a transport is open, so a
		// transport still open from the previous connection is closed on the io thread
		// first, and this waits for that close before connecting.
		// transport/socket_io_attempt_start.h.
		SocketIoAttemptSteps steps;

		steps.transport_is_open = [side] { return side->client->opened(); };

		steps.post_to_io_thread = [side](std::function<void()> work) {
			side->executor.post(std::move(work));
		};

		steps.close_at_request = [side] {
			run_without_throwing([&] { side->close_at_request(); });
		};

		steps.prepare_handshake = [side, access_token] {
			run_without_throwing([&] { side->prepare_handshake(access_token); });
		};

		// No query string and no extra headers. The three fields requirement 3.1 names
		// go in the `auth` object and nowhere else: a token in the query string is a
		// token in the server's access log.
		steps.connect = [side, &endpoint] {
			side->client->connect(
				endpoint.url(),
				std::map<std::string, std::string>{},
				std::map<std::string, std::string>{},
				side->handshake_auth_message
			);
		};

		return start_socket_io_attempt(std::move(steps));
	}

	void SocketIoConnection::close()
	{
		LibrarySide* const side = library_side_.get();

		// Idempotent, as SocketConnection's contract requires. On the io thread, because
		// the library's close emits a DISCONNECT packet through the socket, which is the
		// call task 35.1 found unsafe anywhere else. A close posted while no connection
		// loop runs waits for the next `connect`, finds no open transport, and only
		// marks the phase, which that attempt's preparation then clears.
		side->executor.post([side] {
			run_without_throwing([&] { side->close_at_request(); });
		});
	}

	void SocketIoConnection::send_envelope(std::string envelope_type, std::string envelope_text)
	{
		LibrarySide* const side = library_side_.get();

		// Never `emit` from here. This runs on the Network Worker, and the io thread
		// both checks the connection and sends.
		side->executor.post(
			[side, envelope_type = std::move(envelope_type), envelope_text = std::move(envelope_text)] {
				run_without_throwing([&] { side->send_envelope(envelope_type, envelope_text); });
			}
		);
	}

}
