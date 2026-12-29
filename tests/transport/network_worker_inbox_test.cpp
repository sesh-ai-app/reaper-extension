// The Network Worker inbox (task 41.1, requirements 22.1, 29.1, 29.2, 29.11).
//
// The queue is driven with a stub item it fully controls, and real threads, because
// its contract is about threads: several producers post while one consumer waits,
// each producer's items come out in its own order, and nothing posted after the
// closing item reaches the consumer. The real item set is checked at the end against
// the real inbox type, which needs the JSON dependency `OutboundEnvelope` brings.

#include <atomic>
#include <chrono>
#include <cstddef>
#include <optional>
#include <thread>
#include <variant>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <transport/network_worker_inbox.h>

#if __has_include(<nlohmann/json.hpp>)
	#define SESH_AI_TESTS_HAVE_JSON 1
#else
	#define SESH_AI_TESTS_HAVE_JSON 0
#endif

#if SESH_AI_TESTS_HAVE_JSON
	#include <transport/network_worker_inbox_items.h>
#endif

namespace {

	using sesh_ai::transport::ClosableInbox;
	using sesh_ai::transport::inbox_post_outcome;

	// Move-only, so the tests fail to compile if the inbox copies an item.
	struct StubItem {
		explicit StubItem(int producer_index_value = 0, int sequence_number_value = 0, bool closes_value = false)
			: producer_index{producer_index_value},
			  sequence_number{sequence_number_value},
			  closes{closes_value}
		{
		}

		StubItem(const StubItem&) = delete;
		StubItem& operator=(const StubItem&) = delete;
		StubItem(StubItem&&) = default;
		StubItem& operator=(StubItem&&) = default;

		int producer_index;
		int sequence_number;
		bool closes;
	};

	struct StubItemCloses {
		bool operator()(const StubItem& item) const { return item.closes; }
	};

	using StubInbox = ClosableInbox<StubItem, StubItemCloses>;

	using steady_clock = std::chrono::steady_clock;

}

TEST_CASE("the inbox hands items out oldest first", "[network_worker_inbox]")
{
	StubInbox inbox;

	REQUIRE(inbox.post(StubItem{0, 1}) == inbox_post_outcome::queued);
	REQUIRE(inbox.post(StubItem{0, 2}) == inbox_post_outcome::queued);
	REQUIRE(inbox.post(StubItem{0, 3}) == inbox_post_outcome::queued);

	REQUIRE(inbox.size() == 3);
	REQUIRE(inbox.try_take()->sequence_number == 1);
	REQUIRE(inbox.try_take()->sequence_number == 2);
	REQUIRE(inbox.try_take()->sequence_number == 3);
	REQUIRE_FALSE(inbox.try_take().has_value());
}

TEST_CASE("the closing item closes the inbox and every later post is dropped", "[network_worker_inbox]")
{
	StubInbox inbox;

	inbox.post(StubItem{0, 1});
	REQUIRE_FALSE(inbox.is_closed());

	REQUIRE(inbox.post(StubItem{0, 2, true}) == inbox_post_outcome::queued);
	REQUIRE(inbox.is_closed());

	REQUIRE(inbox.post(StubItem{0, 3}) == inbox_post_outcome::dropped_after_close);
	REQUIRE(inbox.post(StubItem{0, 4, true}) == inbox_post_outcome::dropped_after_close);

	// What was queued before the close, and the closing item itself, still come out in
	// order. Nothing after it does.
	REQUIRE(inbox.size() == 2);
	REQUIRE(inbox.try_take()->sequence_number == 1);

	const auto closing_item = inbox.try_take();
	REQUIRE(closing_item.has_value());
	REQUIRE(closing_item->closes);

	REQUIRE_FALSE(inbox.try_take().has_value());
}

TEST_CASE("a wait with a deadline returns false once the deadline passes with no item", "[network_worker_inbox]")
{
	StubInbox inbox;

	const auto wait_started_at = steady_clock::now();
	const auto deadline = wait_started_at + std::chrono::milliseconds{50};

	REQUIRE_FALSE(inbox.wait_for_item(deadline));
	REQUIRE(steady_clock::now() >= deadline);

	SECTION("a deadline already past returns at once")
	{
		REQUIRE_FALSE(inbox.wait_for_item(steady_clock::now() - std::chrono::seconds{1}));
	}
}

TEST_CASE("a wait returns true at once when an item is already pending", "[network_worker_inbox]")
{
	StubInbox inbox;
	inbox.post(StubItem{0, 1});

	REQUIRE(inbox.wait_for_item(std::nullopt));
	REQUIRE(inbox.wait_for_item(steady_clock::now() - std::chrono::seconds{1}));

	// Waiting does not take the item.
	REQUIRE(inbox.size() == 1);
}

TEST_CASE("a closed, empty inbox does not wait", "[network_worker_inbox]")
{
	StubInbox inbox;
	inbox.post(StubItem{0, 1, true});
	inbox.try_take();

	// With no deadline this would otherwise wait forever.
	REQUIRE_FALSE(inbox.wait_for_item(std::nullopt));
}

TEST_CASE("a wait wakes when another thread posts", "[network_worker_inbox][threads]")
{
	StubInbox inbox;

	// Far enough away that waking by the deadline would fail the timing check below.
	const auto wait_started_at = steady_clock::now();
	const auto distant_deadline = wait_started_at + std::chrono::seconds{30};

	SECTION("with a deadline")
	{
		std::thread poster{[&inbox] {
			std::this_thread::sleep_for(std::chrono::milliseconds{20});
			inbox.post(StubItem{1, 1});
		}};

		REQUIRE(inbox.wait_for_item(distant_deadline));
		poster.join();
	}

	SECTION("with no deadline")
	{
		std::thread poster{[&inbox] {
			std::this_thread::sleep_for(std::chrono::milliseconds{20});
			inbox.post(StubItem{1, 1});
		}};

		REQUIRE(inbox.wait_for_item(std::nullopt));
		poster.join();
	}

	REQUIRE(steady_clock::now() < distant_deadline);
	REQUIRE(inbox.try_take()->producer_index == 1);
}

TEST_CASE("several producers posting to one waiting consumer: each producer's order holds", "[network_worker_inbox][threads]")
{
	// Three producers, as in production: the io thread, the main thread, and the CEF UI
	// thread. The consumer waits and takes the way the worker loop does.
	//
	// `static` so the lambdas read it without capturing it (MSVC C3493; see
	// queue_pair_test.cpp).
	constexpr int producer_thread_count = 3;
	static constexpr int items_per_producer = 500;
	constexpr int total_item_count = producer_thread_count * items_per_producer;

	StubInbox inbox;
	std::atomic<int> dropped_item_count{0};

	std::vector<std::thread> producer_threads;
	producer_threads.reserve(producer_thread_count);

	for (int producer_index = 0; producer_index < producer_thread_count; ++producer_index) {
		producer_threads.emplace_back([&inbox, &dropped_item_count, producer_index] {
			for (int sequence_number = 0; sequence_number < items_per_producer; ++sequence_number) {
				if (inbox.post(StubItem{producer_index, sequence_number}) != inbox_post_outcome::queued) {
					dropped_item_count.fetch_add(1, std::memory_order_relaxed);
				}
			}
		});
	}

	std::vector<int> next_expected_sequence_number(producer_thread_count, 0);
	int taken_item_count = 0;

	while (taken_item_count < total_item_count) {
		if (!inbox.wait_for_item(steady_clock::now() + std::chrono::seconds{10})) {
			break;
		}

		const auto taken_item = inbox.try_take();
		REQUIRE(taken_item.has_value());
		REQUIRE(taken_item->sequence_number == next_expected_sequence_number[taken_item->producer_index]);

		++next_expected_sequence_number[taken_item->producer_index];
		++taken_item_count;
	}

	for (auto& producer_thread : producer_threads) {
		producer_thread.join();
	}

	REQUIRE(dropped_item_count.load() == 0);
	REQUIRE(taken_item_count == total_item_count);

	for (const int sequence_number_reached : next_expected_sequence_number) {
		REQUIRE(sequence_number_reached == items_per_producer);
	}

	// A post racing the close is either queued ahead of the closing item or dropped,
	// never queued after it.
	inbox.post(StubItem{0, items_per_producer, true});
	REQUIRE(inbox.post(StubItem{1, items_per_producer}) == inbox_post_outcome::dropped_after_close);
	REQUIRE(inbox.try_take()->closes);
	REQUIRE_FALSE(inbox.try_take().has_value());
}

#if SESH_AI_TESTS_HAVE_JSON
TEST_CASE("the real inbox is closed by the shut-down item and by no other", "[network_worker_inbox]")
{
	using namespace sesh_ai::transport;

	NetworkWorkerInbox inbox;

	inbox.post(SocketConnectedItem{});
	inbox.post(SocketDisconnectedItem{});
	inbox.post(HandshakeRejectedItem{"expired_token"});
	inbox.post(InboundEnvelopeTextItem{"{}"});
	inbox.post(OutboundEnvelopeItem{OutboundEnvelope{"state:prompt", "", {}, ""}});
	inbox.post(BeginSignInItem{});
	inbox.post(SignOutItem{});
	inbox.post(ForgetRememberedEmailItem{});
	inbox.post(RedirectObservedItem{sesh_ai::auth::secret_string{"https://localhost/callback?code=abc"}});
	inbox.post(TokenExchangeCompletionItem{7, {}});
	inbox.post(CertificateRefusedItem{"Refused the TLS certificate presented by example.invalid: certificate has expired."});
	inbox.post(OutboundEnvelopeDroppedItem{"state:prompt", std::nullopt});
	inbox.post(InboundEnvelopeRefusedItem{SocketMessageConversionRefusal::binary_value});

	REQUIRE_FALSE(inbox.is_closed());
	REQUIRE(inbox.post(ShutDownItem{}) == inbox_post_outcome::queued);
	REQUIRE(inbox.is_closed());

	// A late completion from the CEF UI thread is dropped by the inbox itself.
	REQUIRE(inbox.post(TokenExchangeCompletionItem{8, {}}) == inbox_post_outcome::dropped_after_close);

	REQUIRE(inbox.size() == 14);

	std::size_t expected_index = 0;
	while (const auto taken_item = inbox.try_take()) {
		REQUIRE(taken_item->index() == expected_index);
		++expected_index;
	}
	REQUIRE(expected_index == std::variant_size_v<NetworkWorkerInboxItem>);
}
#endif
