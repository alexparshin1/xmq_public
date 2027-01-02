/*
╔══════════════════════════════════════════════════════════════════════════════╗
║                       XMQ Message QUEUE                                      ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  copyright            © 1999-2026 by Alexey Parshin                          ║
║  email                alexeyp@gmail.com                                      ║
╚══════════════════════════════════════════════════════════════════════════════╝
*/

#pragma once

#include "base/xmq.h"
#include <chrono>
#include <string>

namespace xmq {

/// Fetch a certificate's OCSP response from an HTTP(S) responder and validate it.
///
/// The request is built from the certificate and its issuer: the issuer is found in the chain
/// (the peer certificate followed by what it supplied), or in the CA file when the chain does not
/// carry it. The response is validated the way a stapled response must be before it is handed to
/// a client: DER parses, the status is successful, exactly one single response covers the
/// certificate, its validity window is current, and its signature verifies against the issuer.
/// Throws std::runtime_error on any problem, with a message naming the URL and the kind of
/// failure; never returns an unvalidated response.
XMQ_EXPORT std::string fetchOcspResponseDer(const std::string& responderUrl, const std::string& certificatePem,
                                            const std::string& chainPem, const std::string& caFile);

/// Fetch a CRL from an HTTP(S) distribution point, or read it from a file path, and return it as PEM.
///
/// crlUrl is an http:// or https:// URL, or a file path: the same refresh cycle covers both, so a
/// list an operator replaces on disk is picked up without a restart. The bytes are PEM or DER;
/// they are validated as a CRL - it parses and carries a current, unexpired validity window - and
/// returned re-encoded as PEM, which is what the CONNECT check feeds to the trust store.
/// Throws std::runtime_error on any problem, naming the URL or path and the kind of failure.
XMQ_EXPORT std::string fetchCrlPem(const std::string& crlUrl);

/// Check a client certificate against its OCSP responder and decide whether to refuse the CONNECT.
///
/// chainPem is the peer certificate followed by the chain it supplied, caFile the configured CA
/// file (may be empty). The responder must answer: an unreachable responder, a response that does
/// not cover the certificate, an expired response or a signature the issuer does not make are all
/// refusals - the check never fails open. A GOOD or REVOKED answer is cached for cacheValidFor
/// keyed by the certificate's fingerprint and the responder URL, so a client that reconnects
/// within the window is not asked twice and a different responder gets its own check. UNKNOWN is
/// not cached and is asked again. Throws std::runtime_error on any refusal condition.
XMQ_EXPORT void checkCertificateOcsp(const std::string& responderUrl, const std::string& chainPem,
                                     const std::string& caFile, std::chrono::seconds cacheValidFor);

} // namespace xmq