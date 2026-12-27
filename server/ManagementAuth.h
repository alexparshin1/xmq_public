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

#include "base/xmq.h"
#include "service/CManagementAuth.h"

#include <string>
#include <string_view>
#include <vector>

namespace sptk {
class HttpAuthentication;
}

namespace xmq {

/// What a successful identity-provider login established.
struct ManagementIdentity
{
    std::string              username;
    std::vector<std::string> groups; ///< Raw claims/directory groups mapped to XMQ group names.
    std::string              source; ///< "jwt" or "ldap".
};

/**
 * @brief Verifies a management session against the configured identity provider.
 *
 * JWT/OIDC verifies the signature with HS256/RS256/ES256, checks exp, nbf, iss and aud, reads the
 * configured username and groups claims and maps them to XMQ group names. LDAP binds the supplied
 * credentials against the directory, finds the user's entry and checks membership of the mapped
 * directory groups. The XMQ account and its effective permissions are handled by ControlService.
 */
class XMQ_EXPORT ManagementAuth final
{
public:
    ManagementAuth() = delete;

    /// Throws std::invalid_argument naming the configuration key when the section is unusable.
    static void validateConfiguration(const CManagementAuth& configuration);

    /// The configured mode: "local" when the section is absent or empty, otherwise "jwt"/"ldap".
    [[nodiscard]] static std::string mode(const CManagementAuth& configuration);

    /// Whether the text has the three-dot shape of a JWT.
    [[nodiscard]] static bool hasJwtShape(std::string_view token);

    /**
     * @brief Authenticates a management login with a JWT/OIDC token.
     *
     * The token is taken from the Authorization: Bearer header when present, otherwise from the
     * password field when it has JWT shape. Throws sptk::Exception with a clear reason on failure.
     */
    [[nodiscard]] static ManagementIdentity authenticateJwt(const CManagementAuth& configuration,
                                                            sptk::HttpAuthentication* authentication,
                                                            const std::string& presentedUsername,
                                                            const std::string& presentedPassword);

    /**
     * @brief Authenticates a management login against an LDAP/AD directory.
     *
     * Throws sptk::Exception with a clear reason on failure.
     */
    [[nodiscard]] static ManagementIdentity authenticateLdap(const CManagementAuth& configuration,
                                                             const std::string& username,
                                                             const std::string& password);

    /**
     * @brief Maps raw claim or directory group names to XMQ group names.
     *
     * The mapping text is one "source => XMQ group" per line. An empty mapping passes the raw
     * names through unchanged.
     */
    [[nodiscard]] static std::vector<std::string> mapGroups(const std::string& mappings,
                                                            const std::vector<std::string>& rawGroups);
};

} // namespace xmq
