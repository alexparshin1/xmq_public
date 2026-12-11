/*
╔══════════════════════════════════════════════════════════════════════════════╗
║                       XMQ Message QUEUE                                      ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  copyright            © 1999-2026 by Alexey Parshin                          ║
║  email                alexeyp@gmail.com                                      ║
║  code review                                                                 ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  This Source Code Form is subject to the terms of the Mozilla Public         ║
║  License, v. 2.0. If a copy of the MPL was not distributed with this         ║
║  file, You can obtain one at https://mozilla.org/MPL/2.0/.                   ║
╚══════════════════════════════════════════════════════════════════════════════╝
*/

#pragma once

#include "base/xmq.h"
#include <openssl/asn1.h>
#include <string>
#include <vector>

namespace xmq {

class CSSLKeys;

/// One problem with a TLS file, already formatted: "<file>: <kind>; <detail>".
///
/// The file is the path exactly as configured, the kind is one of the closed vocabulary
/// (file not found, path is a directory not a file, file is empty, file is not readable,
/// no PEM certificate/private key/CA certificate/certificate revocation list in the file,
/// private key does not match the certificate, certificate expired, certificate not valid yet,
/// certificate revocation list expired, certificate revocation list not current yet,
/// certificate revocation list update time missing), and the detail follows a semicolon where
/// the kind alone cannot say enough (the not-after date, the errno text).
using TlsMaterialProblem = std::string;

/// Format an ASN1_TIME as "not after 2026-11-02T10:00:00Z" or "next update 2026-12-01T00:00:00Z".
///
/// The label is "not after", "not before", "next update" or "last update"; the time is the
/// certificate's or CRL's validity date. Returns an empty string when the time is null.
XMQ_EXPORT std::string timeDetail(const ASN1_TIME* time, const char* label);

/// Check one TLS material set and return one problem per issue, in the order the set is read.
///
/// The set is a listener's resolved TLS material: certfile and keyfile are what the port presents,
/// cafile the authorities it trusts, crlfile the revocation list a CONNECT consults. Nothing here
/// throws for a file problem - the list is the answer, and an empty one means the set is usable.
/// The caller prefixes each line with the context: "Listener '<name>' (MQTT+SSL port <port>)" or
/// "Server TLS material".
XMQ_EXPORT std::vector<TlsMaterialProblem> checkTlsMaterial(const CSSLKeys& keys);

/// The same check on the global set, with the rule a start applies to it.
///
/// A certificate and key the global configuration names but which are not on disk are not a
/// problem: the start issues a self-signed pair at those paths. Everything else the global set
/// names - a CA, a CRL, a file that exists but cannot be used - is checked as usual.
XMQ_EXPORT std::vector<TlsMaterialProblem> checkGlobalTlsMaterial(const CSSLKeys& keys);

/// Check material the interface is about to install, supplied as the content of an upload.
///
/// The bytes are what the page sent, not an installed path, so the messages name the field the
/// content came from - certfile, keyfile - rather than a file that does not exist yet. Empty
/// content means the form did not carry that field, and is skipped.
XMQ_EXPORT std::vector<TlsMaterialProblem> checkTlsMaterialContent(const std::string& certfile,
                                                                   const std::string& keyfile);

/// The same check on the raw paths, for callers that resolve the files themselves.
XMQ_EXPORT std::vector<TlsMaterialProblem> checkTlsMaterial(const std::string& certfile,
                                                            const std::string& keyfile,
                                                            const std::string& cafile,
                                                            const std::string& crlfile);

} // namespace xmq
