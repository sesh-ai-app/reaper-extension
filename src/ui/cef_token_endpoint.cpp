// The CEF calls behind `CefTokenEndpoint`. See `ui/cef_token_endpoint.h`.
//
// Not compiled by the suite. Requirement 29.10 is therefore checked by reading this file,
// and what to look for is:
//
//   - **No client secret.** The body is `auth::token_endpoint_request_body`, which has no
//     such field. Nothing here adds a header or a field.
//   - **No cookies and no stored credentials.** `token_request_flags` does not carry
//     `UR_FLAG_ALLOW_STORED_CREDENTIALS`, which a `static_assert` holds. Without it CEF
//     neither sends cookies nor saves them from the response. `GetAuthCredentials`
//     returns false, which cancels the request rather than answering a challenge.
//   - **The cache disabled**, `UR_FLAG_DISABLE_CACHE`, so a token response is never
//     stored.
//   - **The parsed body scoped to the callback.** The body is collected into
//     `auth::TokenEndpointResponseBody` and read by `auth::read_token_endpoint_response`
//     inside `OnRequestComplete`, which builds no JSON document and clears the body.
//   - **No log line here.** The worker writes the line once the wait returns.

#include <ui/cef_token_endpoint.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>

#include <auth/secret_string.h>
#include <auth/token_endpoint_exchange.h>
#include <auth/token_endpoint_response_reading.h>
#include <auth/token_exchange_completion_slot.h>

#include <include/cef_auth_callback.h>
#include <include/cef_request.h>
#include <include/cef_response.h>
#include <include/cef_task.h>
#include <include/cef_urlrequest.h>

namespace sesh_ai::ui {

	namespace {

		// `UR_FLAG_STOP_ON_REDIRECT` because the token endpoint never redirects, and
		// following one would send the code or the refresh token to wherever it pointed.
		constexpr int token_request_flags = UR_FLAG_DISABLE_CACHE | UR_FLAG_STOP_ON_REDIRECT;

		static_assert(
			(token_request_flags & UR_FLAG_ALLOW_STORED_CREDENTIALS) == 0,
			"the token request must not send cookies or stored credentials (requirement 29.10)"
		);

		// Completes one exchange. Every callback runs on CEF's UI thread, the thread that
		// created the request, so nothing here needs a lock.
		class token_request_client final : public CefURLRequestClient {
		public:
			token_request_client(
				std::shared_ptr<auth::TokenExchangeCompletionSlot> completion_slot,
				auth::token_exchange_identifier identifier)
				: completion_slot_{std::move(completion_slot)}, identifier_{identifier}
			{
			}

			// CEF cancels a request whose `CefURLRequest` is released, so the client
			// holds it until it completes.
			void hold_request(CefRefPtr<CefURLRequest> request)
			{
				request_ = std::move(request);
			}

			void OnRequestComplete(CefRefPtr<CefURLRequest> request) override
			{
				auth::token_endpoint_response response = auth::token_exchange_transport_failure();
				const CefRefPtr<CefResponse> http_response = request->GetResponse();

				if (request->GetRequestStatus() == UR_SUCCESS && http_response.get() != nullptr) {
					response = auth::read_token_endpoint_response(http_response->GetStatus(), body_);
				}

				body_.clear();

				// A completion the slot discards has its tokens cleared there.
				completion_slot_->complete_with_response(identifier_, std::move(response));

				request_ = nullptr;
			}

			void OnUploadProgress(CefRefPtr<CefURLRequest>, int64_t, int64_t) override {}

			void OnDownloadProgress(CefRefPtr<CefURLRequest>, int64_t, int64_t) override {}

			void OnDownloadData(CefRefPtr<CefURLRequest>, const void* data, size_t data_length) override
			{
				body_.append(data, data_length);
			}

			bool GetAuthCredentials(
				bool,
				const CefString&,
				int,
				const CefString&,
				const CefString&,
				CefRefPtr<CefAuthCallback>) override
			{
				return false;
			}

		private:
			std::shared_ptr<auth::TokenExchangeCompletionSlot> completion_slot_;
			auth::token_exchange_identifier identifier_;
			auth::TokenEndpointResponseBody body_;
			CefRefPtr<CefURLRequest> request_;

			IMPLEMENT_REFCOUNTING(token_request_client);
		};

		// Runs on CEF's UI thread and creates the request. Holds the body as a secret, so
		// a task CEF drops at shutdown without running zeroises it.
		class create_token_request_task final : public CefTask {
		public:
			create_token_request_task(
				std::shared_ptr<auth::TokenExchangeCompletionSlot> completion_slot,
				auth::token_exchange_identifier identifier,
				std::string token_endpoint,
				auth::secret_string body)
				: completion_slot_{std::move(completion_slot)},
				identifier_{identifier},
				token_endpoint_{std::move(token_endpoint)},
				body_{std::move(body)}
			{
			}

			void Execute() override
			{
				CefRefPtr<CefRequest> request = CefRequest::Create();

				request->SetURL(CefString{token_endpoint_});
				request->SetMethod(CefString{"POST"});
				request->SetHeaderByName(
					CefString{"Content-Type"},
					CefString{auth::token_endpoint_request_content_type},
					true
				);
				request->SetHeaderByName(CefString{"Accept"}, CefString{"application/json"}, true);
				request->SetFlags(token_request_flags);

				// CEF copies the bytes, and its copy is beyond this code's reach.
				CefRefPtr<CefPostDataElement> element = CefPostDataElement::Create();
				element->SetToBytes(body_.size(), body_.reveal().data());
				body_.clear();

				CefRefPtr<CefPostData> post_data = CefPostData::Create();
				post_data->AddElement(element);
				request->SetPostData(post_data);

				CefRefPtr<token_request_client> client = new token_request_client{completion_slot_, identifier_};

				// No request context, so the global one: the panel's in-memory profile,
				// whose cookies the flags above keep out of this request.
				CefRefPtr<CefURLRequest> url_request = CefURLRequest::Create(request, client, nullptr);

				if (url_request.get() == nullptr) {
					completion_slot_->complete_with_response(identifier_, auth::token_exchange_transport_failure());
					return;
				}

				client->hold_request(url_request);
			}

		private:
			std::shared_ptr<auth::TokenExchangeCompletionSlot> completion_slot_;
			auth::token_exchange_identifier identifier_;
			std::string token_endpoint_;
			auth::secret_string body_;

			IMPLEMENT_REFCOUNTING(create_token_request_task);
		};

	}

	CefTokenEndpoint::CefTokenEndpoint(
		std::shared_ptr<auth::TokenExchangeCompletionSlot> completion_slot,
		LogEntryWriter write_log_entry)
		: completion_slot_{std::move(completion_slot)},
		write_log_entry_{std::move(write_log_entry)}
	{
	}

	auth::token_endpoint_response CefTokenEndpoint::exchange(const auth::token_endpoint_request& request)
	{
		const auto post_request = [this](
			auth::token_exchange_identifier identifier,
			const std::string& token_endpoint,
			const auth::secret_string& body) {
			return CefPostTask(
				TID_UI,
				new create_token_request_task{completion_slot_, identifier, token_endpoint, body}
			);
		};

		const auto write_log_entry = [this](const auth::token_exchange_log_entry& entry) {
			if (write_log_entry_) {
				write_log_entry_(entry);
			}
		};

		return auth::exchange_through_completion_slot(
			request,
			cef_initialized_.load(),
			*completion_slot_,
			post_request,
			write_log_entry
		);
	}

	void CefTokenEndpoint::mark_cef_initialized()
	{
		cef_initialized_.store(true);
	}

	void CefTokenEndpoint::mark_cef_shut_down()
	{
		cef_initialized_.store(false);
	}

}
