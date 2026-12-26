// The operating system side of the trust-root seam (decision D7).
//
// The Socket.IO connection's TLS is OpenSSL, and OpenSSL trusts nothing until it is
// told what to trust. The certificate patch applied to socket.io-client-cpp at fetch
// time (cmake/patches/socket-io-client-verify-peer.patch) sets `verify_peer`, checks
// the host name, and calls a hook with each new TLS context. This is that hook. It
// adds the roots the operating system already trusts:
//
//   macOS    the system keychain's anchor certificates (SecTrustCopyAnchorCertificates)
//   Windows  the `ROOT` system certificate store (CertOpenSystemStoreW)
//   Linux    OpenSSL's default verify paths (SSL_CTX_set_default_verify_paths)
//
// No CA bundle ships with the extension. A bundle would go stale between releases,
// and the operating system's store is the one the producer's administrator and the
// operating system's updates already maintain.
//
// ---------------------------------------------------------------------------
// It fails closed, and has no way not to
//
// The hook returns nothing. Verification does not depend on it succeeding: the patch
// sets `verify_peer` whatever happens here, so a hook that finds no store, or adds no
// certificate, leaves an empty trust store and every certificate is refused, with the
// refusal reported like any other. There is no fallback to an unverified connection
// to reach.
//
// ---------------------------------------------------------------------------
// What each platform's store does and does not hold
//
// macOS: the anchors are the system's built-in roots. A root an administrator added
// to the System keychain or a user added to their login keychain is not among them,
// so a TLS-intercepting corporate proxy is refused. The Sesh AI server presents a
// publicly trusted certificate, so that is a limitation with no use case today.
//
// Windows: the `ROOT` store is filled on demand. Windows adds a root from its
// update service the first time something on the machine needs it, and OpenSSL
// reading the store does not count. On a machine that has never met the server's
// root, the store can lack it until something else (a browser visit to any site
// under that root) brings it in. Recorded in DEPENDENCIES.md.
//
// Linux: OpenSSL's default paths are the `cert.pem` file and the `certs` directory
// under OPENSSLDIR, which vcpkg configures as /etc/ssl. Debian and Ubuntu provide the
// directory, Fedora and Arch the file. `SSL_CERT_FILE` and `SSL_CERT_DIR` override
// both, as they do for every OpenSSL program.
//
// ---------------------------------------------------------------------------
// Why a .cpp the suite does not compile
//
// It includes OpenSSL, and the Catch2 suite is built with no OpenSSL at all, which is
// a property CMakeLists.txt protects. The other half of the behaviour, the line
// written when a certificate is refused, is pure and lives in transport_client.h,
// where the suite tests it.
#ifndef SESH_AI_TRANSPORT_PLATFORM_TRUST_ROOTS_H
#define SESH_AI_TRANSPORT_PLATFORM_TRUST_ROOTS_H

// OpenSSL's SSL_CTX, named the way the patched sio_client.h names it, so this header
// includes no OpenSSL either.
struct ssl_ctx_st;

namespace sesh_ai::transport {

	// Adds the operating system's trust roots to `tls_context`'s certificate store.
	// Called on the Socket.IO client's io thread, once per connection attempt. Does
	// nothing for a null context. Throws nothing.
	void add_platform_trust_roots(ssl_ctx_st* tls_context) noexcept;

}

#endif
