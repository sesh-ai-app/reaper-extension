// The token exchange completion slot (requirement 29.9, design "CEF Token Endpoint").
//
// The CEF Token Endpoint's `exchange` runs on the Network Worker, posts the request to
// CEF's UI thread, and then has to wait for an answer. Three things can supply that
// answer: the response from CEF, the 15-second timeout, and the teardown cancel. This
// slot is the one place they meet, and it accepts exactly one of them per exchange.
//
// ---------------------------------------------------------------------------
// Exactly once, by identifier
//
// `begin_exchange` hands out a fresh identifier and sets the deadline to 15 seconds from
// that moment, which is when the request is sent. The posted CEF task carries the
// identifier, and its client completes with it. The first completion for the current
// identifier is accepted. Anything after it is discarded, and so is any completion for an
// earlier identifier: a late answer to a refresh that already timed out cannot be mistaken
// for the answer to the next one, which is the failure the identifier exists to prevent.
//
// A discarded response never reaches the Token Manager. Its tokens are cleared before the
// call returns, and `secret_string::clear` overwrites the buffer, so a late access token
// does not linger in the process image waiting for a crash dump.
//
// ---------------------------------------------------------------------------
// The timeout and the cancel are transport failures
//
// Both complete as `transport_succeeded = false`, the Token Manager's retryable case. A
// refresh on a dead network therefore leaves the tokens in place and the producer signed
// in, and is tried again 30 seconds later (decision D9).
//
// The teardown cancel is sticky. Teardown step two cancels before it joins the worker, and
// the worker may be just about to begin an exchange rather than already waiting on one. An
// exchange begun after the cancel is completed as a transport failure on the spot, so the
// worker never waits 15 seconds on a CEF pump that has stopped and the join never stalls.
//
// ---------------------------------------------------------------------------
// Threads
//
// `begin_exchange` and `wait_for_completion` are called on the Network Worker,
// `complete_with_response` on CEF's UI thread, and `cancel_for_teardown` on the main
// thread. Everything is under one mutex, and the waiter sleeps on a condition variable
// that every accepted completion notifies. Nothing calls out of the slot while the lock is
// held, so a completion can never deadlock against the waiter.
//
// The slot must outlive every CEF request client that holds a reference to it. That is the
// CEF Token Endpoint's to arrange; nothing here can check it.
//
// The clock is a seam so the deadline is testable. The blocking wait sleeps in real time
// for the remaining interval the clock reports, so a test clock should be moved past the
// deadline before the wait rather than during it.
#ifndef SESH_AI_AUTH_TOKEN_EXCHANGE_COMPLETION_SLOT_H
#define SESH_AI_AUTH_TOKEN_EXCHANGE_COMPLETION_SLOT_H

#include <auth/secret_string.h>
#include <auth/token_manager.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <utility>

namespace sesh_ai::auth
{
	// Requirement 29.9: a token request that has not completed 15 seconds after it was
	// sent completes as a transport failure.
	inline constexpr std::chrono::seconds token_exchange_timeout{15};

	// Zero is never handed out, so a default-constructed identifier matches no exchange.
	using token_exchange_identifier = std::uint64_t;

	// Which of the three possible completions was the one accepted. For the log line the
	// CEF Token Endpoint writes, which names this and never a token.
	enum class token_exchange_completion_source
	{
		response,
		timeout,
		teardown_cancel
	};

	inline const char* describe_token_exchange_completion_source(token_exchange_completion_source source)
	{
		switch (source)
		{
			case token_exchange_completion_source::response: return "response";
			case token_exchange_completion_source::timeout: return "timeout";
			case token_exchange_completion_source::teardown_cancel: return "teardown_cancel";
		}
		return "unknown";
	}

	struct token_exchange_completion
	{
		token_exchange_completion_source source = token_exchange_completion_source::timeout;
		token_endpoint_response response;
	};

	// Clears every token a response carries. `secret_string::clear` overwrites before it
	// empties, so this is the zeroising, not just a reset.
	inline void discard_token_endpoint_response(token_endpoint_response& response)
	{
		response.access_token.clear();
		response.id_token.clear();
		response.refresh_token.clear();
	}

	class TokenExchangeCompletionSlot
	{
	public:
		explicit TokenExchangeCompletionSlot(clock_reader read_clock = {})
			: read_clock_{read_clock ? std::move(read_clock) : clock_reader{[] { return steady_clock::now(); }}}
		{
		}

		TokenExchangeCompletionSlot(const TokenExchangeCompletionSlot&) = delete;
		TokenExchangeCompletionSlot& operator=(const TokenExchangeCompletionSlot&) = delete;
		TokenExchangeCompletionSlot(TokenExchangeCompletionSlot&&) = delete;
		TokenExchangeCompletionSlot& operator=(TokenExchangeCompletionSlot&&) = delete;

		// Starts a new exchange: a fresh identifier, and a deadline 15 seconds from now.
		// Any earlier exchange is superseded, and a completion it was still holding is
		// discarded. After `cancel_for_teardown`, the new exchange is completed at once as
		// a teardown cancel.
		token_exchange_identifier begin_exchange()
		{
			const std::lock_guard<std::mutex> lock{mutex_};

			discard_held_completion();
			current_identifier_ += 1;
			current_deadline_ = read_clock_() + token_exchange_timeout;
			current_accepted_ = false;

			if (cancelled_for_teardown_)
			{
				accept(transport_failure(token_exchange_completion_source::teardown_cancel));
			}

			return current_identifier_;
		}

		// The CEF response. True when accepted; false when discarded, in which case the
		// response's tokens have been cleared before this returns.
		bool complete_with_response(token_exchange_identifier identifier, token_endpoint_response&& response)
		{
			{
				const std::lock_guard<std::mutex> lock{mutex_};

				if (is_open(identifier))
				{
					token_exchange_completion completion;
					completion.source = token_exchange_completion_source::response;
					completion.response = std::move(response);
					accept(std::move(completion));
				}
				else
				{
					discard_token_endpoint_response(response);
					return false;
				}
			}

			completed_.notify_all();
			return true;
		}

		// Teardown step two. Completes the pending exchange, if there is one, as a
		// transport failure, and every exchange begun afterwards the same way.
		void cancel_for_teardown()
		{
			{
				const std::lock_guard<std::mutex> lock{mutex_};

				cancelled_for_teardown_ = true;

				if (is_open(current_identifier_))
				{
					accept(transport_failure(token_exchange_completion_source::teardown_cancel));
				}
			}

			completed_.notify_all();
		}

		// Completes the exchange as a timeout if its deadline has passed and nothing else
		// completed it first. True when this call was the one that completed it. The
		// blocking wait does this itself; it is exposed for a caller that polls.
		bool complete_if_past_deadline(token_exchange_identifier identifier)
		{
			bool timed_out = false;

			{
				const std::lock_guard<std::mutex> lock{mutex_};
				timed_out = time_out_if_due(identifier);
			}

			if (timed_out)
			{
				completed_.notify_all();
			}

			return timed_out;
		}

		// Blocks until the exchange is completed, by whichever comes first, and hands the
		// accepted completion over. Reaching the deadline is itself the timeout completion.
		// Asking for an identifier that is not the current one, or for one whose
		// completion was already taken, returns a transport failure without waiting, so a
		// caller cannot be left blocked on an exchange nothing will complete.
		token_exchange_completion wait_for_completion(token_exchange_identifier identifier)
		{
			std::unique_lock<std::mutex> lock{mutex_};

			if (identifier == 0 || identifier != current_identifier_ || (current_accepted_ && !held_completion_))
			{
				return transport_failure(token_exchange_completion_source::timeout);
			}

			while (!held_completion_)
			{
				if (time_out_if_due(identifier))
				{
					break;
				}

				completed_.wait_for(lock, current_deadline_ - read_clock_());
			}

			token_exchange_completion completion = std::move(*held_completion_);
			held_completion_.reset();
			return completion;
		}

	private:
		static token_exchange_completion transport_failure(token_exchange_completion_source source)
		{
			token_exchange_completion completion;
			completion.source = source;
			completion.response.transport_succeeded = false;
			return completion;
		}

		// Called with the lock held.
		bool is_open(token_exchange_identifier identifier) const
		{
			return identifier != 0 && identifier == current_identifier_ && !current_accepted_;
		}

		// Called with the lock held.
		void accept(token_exchange_completion&& completion)
		{
			current_accepted_ = true;
			held_completion_ = std::move(completion);
		}

		// Called with the lock held.
		bool time_out_if_due(token_exchange_identifier identifier)
		{
			if (!is_open(identifier) || read_clock_() < current_deadline_)
			{
				return false;
			}

			accept(transport_failure(token_exchange_completion_source::timeout));
			return true;
		}

		// Called with the lock held. A completion nobody waited for is still a token set.
		void discard_held_completion()
		{
			if (held_completion_)
			{
				discard_token_endpoint_response(held_completion_->response);
				held_completion_.reset();
			}
		}

		clock_reader read_clock_;
		std::mutex mutex_;
		std::condition_variable completed_;
		token_exchange_identifier current_identifier_ = 0;
		steady_clock::time_point current_deadline_{};
		bool current_accepted_ = false;
		bool cancelled_for_teardown_ = false;
		std::optional<token_exchange_completion> held_completion_;
	};
}

#endif
