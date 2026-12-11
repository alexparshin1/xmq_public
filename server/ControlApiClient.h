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

#include <sptk5/wsdl/WSComplexType.h>

#include <chrono>
#include <cstdint>
#include <filesystem>

namespace xmq {

/**
 * @brief A command-line client of the broker's Control API.
 *
 * The browser talks to the same REST operations; this is the small client a tool needs to do so
 * from a shell. A call signs in with `Login`, keeps the bearer token, and posts JSON to `/<name>`.
 * Every change is made by the broker itself, so no account or permission write needs a SIGHUP to
 * reach a running server.
 */
class XMQ_EXPORT ControlApiClient final
{
public:
    struct Options
    {
        sptk::String              m_host {"127.0.0.1"};       ///< Where the configuration interface listens.
        std::uint16_t             m_port {0};                 ///< Its port; zero is refused.
        sptk::String              m_username;                 ///< Administrator account name.
        sptk::String              m_password;                 ///< Administrator password.
        std::filesystem::path     m_caCertificate;            ///< Trusted certificate for the TLS port.
        bool                      m_encrypted {true};         ///< Whether the interface uses TLS.
        bool                      m_verifyCertificate {true}; ///< Verify the server against @p m_caCertificate.
        std::chrono::milliseconds m_timeout {5000};           ///< Per request timeout.
    };

    explicit ControlApiClient(const Options& options);

    /**
     * @brief Call a Control API operation with the current bearer token.
     *
     * Signs in on the first call. @p output receives the reply, whose `result` the caller checks:
     * the API answers refusals in the body with HTTP 200, not in the status code.
     *
     * @param method Operation name, e.g. "PermissionsControl".
     * @param input  Generated request type.
     * @param output Generated response type.
     * @throws sptk::Exception naming the operation, host and port when the call cannot be made.
     */
    void call(const sptk::String& method, const sptk::WSComplexType& input, sptk::WSComplexType& output);

private:
    void login();
    void post(const sptk::String& method, const sptk::WSComplexType& input, sptk::WSComplexType& output,
              const sptk::String& token);

    Options      m_options;
    sptk::String m_token;
};

} // namespace xmq
