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

#include "base/Message.h"
#include "base/MessageProperties.h"
#include "base/ReasonCode.h"

#include <sstream>
#include <string>

namespace xmq {

/**
 * @brief MQTT 5 AUTH packet (frame type 0xF0).
 *
 * The AUTH packet carries an Authenticate Reason Code (0x00 Success, 0x18 Continue authentication,
 * 0x19 Re-authenticate) and, when the broker or the client has to say more, the Authentication
 * Method and the Authentication Data it carries. It is sent only in MQTT 5 and is used in two
 * places: the challenge/response exchange between CONNECT and CONNACK (the enhanced authentication
 * of MQTT 5 §4.12), and the re-authentication exchange on a live connection (§4.12.1). See
 * common/mqtt/MessageReader.cpp and common/mqtt/MessageWriter.cpp for the codec.
 */
class XMQ_EXPORT AuthMessage final
    : public Message
{
public:
    /**
     * @brief Default constructor.
     * @param reasonCode        Authenticate reason code (0x00/0x18/0x19).
     */
    explicit AuthMessage(const ReasonCode reasonCode = ReasonCode::Success)
        : Message(Type::Auth, 0)
        , m_reasonCode(reasonCode)
    {
        setQos(Qos::Qos0);
    }

    AuthMessage(const AuthMessage&) = default;
    AuthMessage(AuthMessage&&) noexcept = default;
    AuthMessage& operator=(const AuthMessage&) = default;
    AuthMessage& operator=(AuthMessage&&) noexcept = default;

    ~AuthMessage() override = default;

    /**
     * @brief String representation of the message.
     */
    [[nodiscard]] std::string toString() const override
    {
        std::stringstream str;
        str << name() << " reason='" << xmq::toString(m_reasonCode) << "'";
        if (const auto properties = getProperties())
        {
            const auto method = getAuthenticationMethod();
            if (!method.empty())
            {
                str << " method='" << method << "'";
            }
        }
        return str.str();
    }

    [[nodiscard]] ReasonCode getReasonCode() const
    {
        return m_reasonCode;
    }

    void setReasonCode(const ReasonCode reasonCode)
    {
        m_reasonCode = reasonCode;
    }

    /**
     * @brief The Authentication Method from the packet's properties, empty when absent.
     * Reads the binary property as a string: Authentication Method carries an MQTT-defined string.
     */
    [[nodiscard]] std::string getAuthenticationMethod() const
    {
        if (const auto properties = getProperties())
        {
            std::string_view method;
            if (properties->getProperty(Property::AuthenticationMethod, method))
            {
                return std::string(method);
            }
        }
        return {};
    }

    /**
     * @brief The Authentication Data from the packet's properties, empty when absent.
     * Binary property, carried as a byte string.
     */
    [[nodiscard]] std::string getAuthenticationData() const
    {
        if (const auto properties = getProperties())
        {
            std::string_view data;
            if (properties->getProperty(Property::AuthenticationData, data))
            {
                return std::string(data);
            }
        }
        return {};
    }

    /**
     * @brief Set both properties on a fresh or existing set of properties.
     */
    void setAuthenticationMethod(const std::string_view method)
    {
        auto properties = getProperties() ? getProperties() : std::make_shared<MessageProperties>();
        properties->setProperty(Property::AuthenticationMethod, method);
        setProperties(properties);
    }

    void setAuthenticationData(const std::string_view data)
    {
        auto properties = getProperties() ? getProperties() : std::make_shared<MessageProperties>();
        properties->setProperty(Property::AuthenticationData, data);
        setProperties(properties);
    }

private:
    ReasonCode m_reasonCode {ReasonCode::Success};
};

} // namespace xmq
