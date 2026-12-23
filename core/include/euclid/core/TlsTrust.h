// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

// OpenSSL's SSL_CTX, declared rather than included, so that this header needs no OpenSSL include
// path - euclidcore links OpenSSL privately. It is the type asio's ssl::context::native_handle()
// returns.
struct ssl_ctx_st;

namespace Euclid::Core::Tls {

    /**
     * @brief Makes a client TLS context trust the certificate authorities the operating system
     * trusts.
     *
     * @par
     * On Linux and macOS that is what SSL_CTX_set_default_verify_paths() already does: OpenSSL's
     * default certificate file and directory are the system bundle. On Windows they are not.
     * OpenSSL looks under the OPENSSLDIR it was built with ("C:\Program Files\Common Files\SSL"
     * in a vcpkg build), which does not exist on an ordinary machine, and it does not read the
     * Windows certificate store at all - so a context set up with the default paths alone trusts
     * nothing, and every certificate a public CA issued fails with "certificate verify failed".
     * A worker on Windows could therefore reach a master behind a Let's Encrypt certificate only
     * when told to trust that chain by hand with --ca-cert, while the same worker on Linux
     * needed nothing.
     *
     * @par
     * So on Windows this also adds every certificate in the system "ROOT" store - the one
     * Windows, browsers and Schannel decide trust by, including roots an enterprise distributes
     * through Group Policy - to the context's trust store. The default paths are still set
     * first, so SSL_CERT_FILE and SSL_CERT_DIR keep working everywhere. A CA file a caller loads
     * afterwards is trusted in addition, as before.
     *
     * @param ctx the client context to set up; not owned.
     * @return the number of certificates taken from the Windows store, or 0 elsewhere.
     */
    int UseSystemTrustStore(ssl_ctx_st *ctx);

}// namespace Euclid::Core::Tls
