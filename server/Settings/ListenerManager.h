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
