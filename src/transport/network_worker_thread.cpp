// The production Network Worker thread (task 41.4). See transport/network_worker_thread.h
// for how it starts and stops, and why the logic is in the header.
//
// This translation unit is where the extension's one thread is compiled: the header
// declares the production instantiation `extern`, so every other translation unit that
// names `ProductionNetworkWorkerThread` links to this one. It also compiles the loop
// over the production components, so the shared library build checks
// `ProductionNetworkWorkerLoop` against the real Transport Client, Token Manager,
// Envelope Codec, and queues.

#include <transport/network_worker_thread.h>

namespace sesh_ai::transport {

	template class NetworkWorkerThread<
		ProductionNetworkWorkerLoop,
		NetworkWorkerInbox,
		auth::TokenExchangeCompletionSlot>;

}
