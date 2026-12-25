/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#pragma once

#include "base/xmq.h"

#include <cstdint>
#include <optional>
#include <string>

namespace xmq {

/// The OTLP/HTTP default port, used when the endpoint names none.
inline constexpr uint16_t OtlpDefaultPort = 4318;

/**
 * @brief The parts of an OTLP/HTTP endpoint the exporter connects to.
 */
struct OtlpEndpoint
{
    bool        encrypted {false};          ///< true for https://
    std::string host;                       ///< Host name or IP address, without IPv6 brackets.
    uint16_t    port {OtlpDefaultPort};     ///< Explicit port, or OtlpDefaultPort when none is named.
    std::string basePath;                   ///< Path prefix without a trailing slash; empty for none.
};

/**
 * @brief Parse an OTLP/HTTP endpoint as the exporter and the configuration validator do.
 *
 * The endpoint is http(s)://host[:port][/path]. A bracketed IPv6 literal is accepted; the host
 * is returned without the brackets, because that is what the socket constructor takes. The
 * default port is OtlpDefaultPort. The path is kept as a prefix for the /v1/metrics and
 * /v1/logs signals, with any trailing slashes removed.
 *
 * @param endpoint  The configured endpoint.
 * @param error     Receives a short reason when the endpoint cannot be used.
 * @return The parsed parts, or nothing when the endpoint is not usable.
 */
XMQ_EXPORT std::optional<OtlpEndpoint> parseOtlpEndpoint(const std::string& endpoint, std::string& error);

} // namespace xmq
