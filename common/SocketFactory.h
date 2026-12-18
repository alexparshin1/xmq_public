/*
╔══════════════════════════════════════════════════════════════════════════════╗
║                       XMQ Message QUEUE                                      ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  copyright            © 1999-2026 by Alexey Parshin                          ║
║  email                alexeyp@gmail.com                                      ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  This Source Code Form is subject to the terms of the Mozilla Public         ║
║  License, v. 2.0. If a copy of the MPL was not distributed with this         ║
║  file, You can obtain one at https://mozilla.org/MPL/2.0/.                   ║
╚══════════════════════════════════════════════════════════════════════════════╝
*/

#pragma once

#include <sptk5/net/SSLKeys.h>
#include <sptk5/net/SSLSocket.h>
#include <sptk5/net/TCPSocket.h>

namespace xmq {

class SocketFactory
{
public:
    /// Client-side TLS options a caller may attach to a socket it is about to open.
    struct ClientTlsOptions
    {
        std::string m_peerName;                ///< DNS name or IP the peer is reached by.
        bool        m_verifyHostName {false};  ///< Check the peer certificate against m_peerName.
        bool        m_insecure {false};        ///< Send SNI but skip the host name check.
        std::string m_alpn;                    ///< ALPN protocol name to offer; empty means none.
        bool        m_requireOcsp {false};     ///< Require a stapled OCSP response.
    };

    static std::shared_ptr<sptk::TCPSocket> createSocket(const std::shared_ptr<sptk::SSLKeys>& sslKeys)
    {
        return createSocket(sslKeys, ClientTlsOptions {});
    }

    static std::shared_ptr<sptk::TCPSocket> createSocket(const std::shared_ptr<sptk::SSLKeys>& sslKeys,
                                                         const ClientTlsOptions& options)
    {
        if (sslKeys)
        {
            // PSK suites are left in the list: whether a pre-shared key handshake can complete is
            // decided by the key set, which needs a PSK file to answer one. Excluding them here is
            // what made a configured PSK file unusable.
            const auto sslSocket = std::make_shared<sptk::SSLSocket>("HIGH:PSK:!aNULL:!kRSA:!SRP:!MD5:!RC4", true);
            sslSocket->loadKeys(*sslKeys);
            if (!options.m_peerName.empty() && (options.m_verifyHostName || options.m_insecure))
            {
                sslSocket->configureClientHostName(options.m_peerName,
                                                   options.m_verifyHostName && !options.m_insecure);
            }
            if (!options.m_alpn.empty())
            {
                sslSocket->setALPNProtocols(options.m_alpn);
            }
            if (options.m_requireOcsp)
            {
                sslSocket->requireOCSPStapling(true);
            }
            return sslSocket;
        }

        return std::make_shared<sptk::TCPSocket>();
    }
};

} // namespace xmq
