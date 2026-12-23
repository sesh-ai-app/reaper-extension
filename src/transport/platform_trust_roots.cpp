// The trust-root hook, one implementation per platform. See platform_trust_roots.h.
//
// One translation unit with a branch per platform rather than three files, the
// arrangement auth/platform_secure_random.h uses: each branch is a dozen lines, and
// a single file keeps CMakeLists.txt free of a per-platform source list for it.
//
// On Windows, <windows.h> and <wincrypt.h> come before OpenSSL. wincrypt.h defines
// X509_NAME and a few other names OpenSSL also uses, and OpenSSL's headers #undef
// them on Windows, which works only when wincrypt.h was read first.

#include <transport/platform_trust_roots.h>

#if defined(_WIN32)
	#ifndef WIN32_LEAN_AND_MEAN
		#define WIN32_LEAN_AND_MEAN
	#endif
	#ifndef NOMINMAX
		#define NOMINMAX
	#endif
	#include <windows.h>
	#include <wincrypt.h>
#elif defined(__APPLE__)
	#include <CoreFoundation/CoreFoundation.h>
	#include <Security/Security.h>
#endif

#include <openssl/ssl.h>
#include <openssl/x509.h>

namespace sesh_ai::transport {

	namespace {

#if defined(_WIN32) || defined(__APPLE__)
		// One DER-encoded certificate into the store. A certificate OpenSSL cannot
		// parse is skipped: the store keeps every other root, and a server whose root
		// was the unparseable one is refused, which is the safe direction.
		void add_der_certificate(
			X509_STORE* certificate_store,
			const unsigned char* der_bytes,
			long der_length
		)
		{
			const unsigned char* cursor = der_bytes;

			X509* certificate = d2i_X509(nullptr, &cursor, der_length);

			if (certificate == nullptr) {
				return;
			}

			// Fails for a duplicate, which a store can legitimately hold twice under
			// different names. Nothing to do about either outcome.
			X509_STORE_add_cert(certificate_store, certificate);
			X509_free(certificate);
		}
#endif

	}

	void add_platform_trust_roots(ssl_ctx_st* tls_context) noexcept
	{
		if (tls_context == nullptr) {
			return;
		}

#if defined(_WIN32)
		X509_STORE* certificate_store = SSL_CTX_get_cert_store(tls_context);

		HCERTSTORE root_store = CertOpenSystemStoreW(0, L"ROOT");

		if (root_store == nullptr) {
			return;
		}

		PCCERT_CONTEXT root_certificate = nullptr;

		while ((root_certificate = CertEnumCertificatesInStore(root_store, root_certificate)) != nullptr) {
			if ((root_certificate->dwCertEncodingType & X509_ASN_ENCODING) == 0) {
				continue;
			}

			add_der_certificate(
				certificate_store,
				root_certificate->pbCertEncoded,
				static_cast<long>(root_certificate->cbCertEncoded)
			);
		}

		CertCloseStore(root_store, 0);
#elif defined(__APPLE__)
		X509_STORE* certificate_store = SSL_CTX_get_cert_store(tls_context);

		CFArrayRef anchor_certificates = nullptr;

		if (SecTrustCopyAnchorCertificates(&anchor_certificates) != errSecSuccess
			|| anchor_certificates == nullptr) {
			return;
		}

		const CFIndex anchor_count = CFArrayGetCount(anchor_certificates);

		for (CFIndex anchor_index = 0; anchor_index < anchor_count; ++anchor_index) {
			const auto anchor = static_cast<SecCertificateRef>(
				const_cast<void*>(CFArrayGetValueAtIndex(anchor_certificates, anchor_index))
			);

			CFDataRef der_data = SecCertificateCopyData(anchor);

			if (der_data == nullptr) {
				continue;
			}

			add_der_certificate(
				certificate_store,
				CFDataGetBytePtr(der_data),
				static_cast<long>(CFDataGetLength(der_data))
			);

			CFRelease(der_data);
		}

		CFRelease(anchor_certificates);
#else
		// /etc/ssl/cert.pem and /etc/ssl/certs, or SSL_CERT_FILE and SSL_CERT_DIR.
		// A failure leaves the store empty, which refuses every certificate.
		SSL_CTX_set_default_verify_paths(tls_context);
#endif
	}

}
