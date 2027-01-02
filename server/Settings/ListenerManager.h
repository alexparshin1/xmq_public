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

#include "SerialId.h"
#include "service/CListener.h"
#include <sptk5/cutils>

namespace xmq {

class Settings;

/**
 * @brief Refuse per-listener security values the broker cannot honour.
 *
 * Shared by the control API and the configuration loader so both reject the same values with the
 * same words. Only the fields that carry a choice are checked here: protocol_versions must be a
 * comma-separated subset of 3, 4, 5 without repeats, and clientid_prefixes must be non-empty
 * prefixes without spaces. The booleans and auto_id_prefix accept anything their type allows.
 *
 * @param listener          The listener whose fields are checked.
 * @param keyPrefix         What the message names the field by, e.g. "connections.listener[0]".
 * @throws std::invalid_argument naming the field and the value that was refused.
 */
XMQ_EXPORT void validateListenerSecurityFields(const CListener& listener, const std::string& keyPrefix);

/**
 * @brief Refuse per-listener TLS material values the broker cannot honour.
 *
 * Shared by the control API and the configuration loader so both reject the same values with the
 * same words. certfile and keyfile are one pair: setting either without the other names half a
 * credential. verify_depth must be a non-negative integer. A TLS file on a listener that is not
 * MQTT+SSL or MQTT+WSS is a mistake nobody sees at run time - the port never offers TLS - so any
 * of certfile, keyfile, cafile or crlfile on a plain protocol is refused.
 *
 * @param listener          The listener whose fields are checked.
 * @param keyPrefix         What the message names the field by, e.g. "connections.listener[0]".
 * @throws std::invalid_argument naming the field and the value that was refused.
 */
XMQ_EXPORT void validateListenerTlsFields(const CListener& listener, const std::string& keyPrefix);

/**
 * @brief Refuse a revocation-automation URL the fetch path will not accept.
 *
 * Empty or absent is allowed and means "use the global ssl_keys value". Anything else must be an
 * http:// or https:// URL carrying a host: the responder URLs and the CRL URL are fetched at run
 * time, and a scheme or value the fetcher refuses is refused here, before the value is stored.
 *
 * @param value             The configured string to check.
 * @param key               What the message names the field by, e.g. "connections.ssl_keys.ocsp_url".
 * @throws std::invalid_argument naming the key and the value that was refused.
 */
XMQ_EXPORT void validateOcspUrlValue(const std::string& value, const std::string& key);

/**
 * @brief Refuse a crl_url the fetch path will not accept.
 *
 * The CRL source is a URL or a file path: http:// and https:// are URLs checked like any other,
 * anything else is a path (empty is allowed and means "no fetched CRL"). A path naming nothing
 * fails at the fetch with the refresh cycle's one-line log; a scheme that is not http(s) is
 * refused here.
 *
 * @param value             The configured string to check.
 * @param key               What the message names the field by, e.g. "connections.ssl_keys.crl_url".
 * @throws std::invalid_argument naming the key and the value that was refused.
 */
XMQ_EXPORT void validateCrlUrlValue(const std::string& value, const std::string& key);

/**
 * @brief Refuse a refresh interval that is not a non-negative integer.
 *
 * The value is read as seconds: absent or 0 means the default, 3600. Anything that is not a
 * non-negative integer - including a negative one - would be read as an interval and never fire.
 *
 * @param value             The configured string to check.
 * @param key               What the message names the field by, e.g.
 *                          "connections.ssl_keys.ocsp_refresh_seconds".
 * @throws std::invalid_argument naming the key and the value that was refused.
 */
XMQ_EXPORT void validateOcspRefreshSecondsValue(const std::string& value, const std::string& key);

/**
 * @brief Refuse a listener address the broker cannot bind.
 *
 * A listener is either a TCP port or a Unix-domain socket path, never both and never neither.
 * A path must be absolute, its directory must exist, it must fit the platform's socket path
 * limit, and it may not be combined with anything that only a network socket can carry: TLS
 * material, the PROXY protocol or an IP allow list. Those are refused rather than ignored,
 * because a setting that silently does nothing is worse than one that is rejected.
 *
 * Shared by the control API and the configuration loader so both reject the same values with the
 * same words, and so `--check-config` answers before a port is opened.
 *
 * @param listener          The listener whose address is checked.
 * @param keyPrefix         What the message names the field by, e.g. "connections.listener[0]".
 * @throws std::invalid_argument naming the field and the value that was refused.
 */
XMQ_EXPORT void validateListenerAddress(const CListener& listener, const std::string& keyPrefix);

/**
 * @brief Refuse a listener list in which two enabled listeners name one address.
 *
 * A socket path can be served by one listener only, and a port on one address by one listener
 * only. Checked across the list rather than per listener, because no single listener can see that
 * another one already took its address. The message names both listeners and the address, which is
 * what an operator needs to find the second one - `bind()` says only that the path or port is in
 * use, and a port would say that at start, after the interface has come up.
 *
 * A disabled listener binds nothing and therefore collides with nothing.
 *
 * Shared by the configuration loader, `--check-config` and the server start, so a configuration
 * that cannot serve is refused with one message in all three.
 *
 * @param listeners         The listeners to check, in configuration order.
 * @throws std::invalid_argument naming both listeners and their shared address.
 */
XMQ_EXPORT void validateListenersAreDistinct(const sptk::WSArray<CListener>& listeners);

class XMQ_EXPORT ListenerManager final : SerialId
{
public:
    using OnChangeEvent = std::function<void()>;

    /**
     * @brief Constructor.
     */
    ListenerManager(Settings* settings, const OnChangeEvent& onChange);

    /**
     * @brief Constructor.
     */
    ListenerManager(const ListenerManager& onChange) = default;

    /**
     * @brief Destructor.
     */
    ~ListenerManager() = default;

    void     initialize(bool& changed);
    uint64_t control(const std::string& action, const CListener& listener);

private:
    Settings*     m_settings {nullptr};
    OnChangeEvent m_onChange;
};

} // namespace xmq
