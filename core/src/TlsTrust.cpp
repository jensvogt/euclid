// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Windows includes - before OpenSSL's: wincrypt.h defines X509_NAME and friends as macros, which
// OpenSSL's own headers then undefine for the types of the same name.
#ifdef _WIN32
#include <windows.h>
#include <wincrypt.h>
#endif

// OpenSSL includes
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

// Euclid includes
#include <euclid/core/TlsTrust.h>

namespace Euclid::Core::Tls {

#ifdef _WIN32
    namespace {

        // Copies the certificates of one Windows system store into an OpenSSL trust store.
        //
        // "ROOT" opened through CertOpenSystemStoreW is the logical store: the current user's
        // roots together with the machine's and those Group Policy installs, which is what
        // Windows itself means by "trusted root". A service running as LocalSystem sees the
        // machine's. Intermediate stores are deliberately not read - a certificate placed in an
        // OpenSSL store becomes a trust anchor, and an intermediate is not one; servers send
        // their own chains.
        int addSystemStore(X509_STORE *store, const wchar_t *name) {
            const HCERTSTORE system = CertOpenSystemStoreW(0, name);
            if (system == nullptr) return 0;

            int added = 0;
            PCCERT_CONTEXT context = nullptr;
            while ((context = CertEnumCertificatesInStore(system, context)) != nullptr) {
                const unsigned char *der = context->pbCertEncoded;
                X509 *certificate = d2i_X509(nullptr, &der, static_cast<long>(context->cbCertEncoded));
                if (certificate == nullptr) continue;
                if (X509_STORE_add_cert(store, certificate) == 1) ++added;
                X509_free(certificate);
            }
            CertCloseStore(system, 0);

            // A certificate the store already holds, or one OpenSSL cannot parse, leaves an error
            // on the thread's queue. None of them is a failure of this call, and a stale entry
            // would be reported later as the reason for some unrelated TLS error.
            ERR_clear_error();
            return added;
        }

    }// namespace
#endif

    int UseSystemTrustStore(ssl_ctx_st *ctx) {
        if (ctx == nullptr) return 0;

        SSL_CTX_set_default_verify_paths(ctx);

#ifdef _WIN32
        return addSystemStore(SSL_CTX_get_cert_store(ctx), L"ROOT");
#else
        return 0;
#endif
    }

}// namespace Euclid::Core::Tls
