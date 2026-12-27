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
     * @brief Options for the configuration interface a configuration file describes.
     *
     * Every command-line tool that talks to the interface needs the same resolution: the port
     * from `--api-port` or the file, whether the interface serves TLS, and the certificate the
     * file names or the node certificate beside it. One implementation, so a tool cannot disagree
     * with another about which port it was asking.
     *
     * @param configuration     The configuration file, already resolved.
     * @param host              Host the interface listens on.
     * @param port              Port from the command line, or zero to take the configured one.
     * @param username          Administrator account.
     * @param password          Administrator password.
     * @param certificateFile   Trusted certificate, or empty to take the configured one.
     * @param insecure          Whether to skip verifying the interface's certificate.
     * @throws sptk::Exception naming the configuration when it names no usable interface port.
     */
    static Options fromConfiguration(const std::filesystem::path& configuration, const sptk::String& host,
                                     int port, const sptk::String& username, const sptk::String& password,
                                     const sptk::String& certificateFile, bool insecure);

    /**
     * @brief Call a Control API operation with the current bearer token.
     *
     * Signs in on the first call. @p output receives the reply, whose `result` the caller checks.
     * A refusal that is a refusal in the HTTP sense - unauthenticated, missing a permission,
     * bad input, unknown operation - is answered with a non-200 status and the server's own
     * reason in the fault body, which is what the exception carries.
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
