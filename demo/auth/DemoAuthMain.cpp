/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/**
 * @brief Demonstration client for the MQTT 5 AUTH exchange: xmq_demo_auth.
 *
 * Connects to a broker that has the demo-auth extension loaded and runs one SCRAM-SHA-256 or
 * HMAC-SHA256 exchange, optionally followed by a re-authentication on the same connection. The
 * client speaks the packets directly because the ordinary MQTT clients have no enhanced
 * authentication API.
 */

#include "DemoAuthCrypto.h"
#include "base/xmq-config.h"

#include <sptk5/CommandLine.h>
#include <sptk5/cutils>
#include <sptk5/net/TCPSocket.h>

#include <chrono>
#include <cstdint>
#include <iostream>
#include <map>
#include <string>
#include <string_view>

using namespace std;
using namespace std::chrono_literals;
using namespace sptk;
using namespace demo_auth;

namespace {

class DemoAuthCommandLine final : public CommandLine
{
public:
    /// Registers the client's options and parameters on the SPTK command line.
    DemoAuthCommandLine()
        : CommandLine("xmq_demo_auth " + String(XMQ_VERSION_NUMBER),
                      "MQTT 5 enhanced authentication demo client (SCRAM-SHA-256, HMAC-SHA256)",
                      "xmq_demo_auth -h HOST -p PORT -u USER -P SECRET [-m METHOD] [--reauth]")
    {
        const Visibility alwaysVisible("");
        defineParameter("host", "h", "hostname", "^(\\S+)$", alwaysVisible, "localhost",
                        "Broker host name or address.");
        defineParameter("port", "p", "port #", "^(\\d{2,5})$", alwaysVisible, "1883",
                        "Broker MQTT port.");
        defineParameter("client-id", "i", "client id", "^(\\S+)$", alwaysVisible, "xmq-demo-auth",
                        "Client identifier sent in CONNECT.");
        defineParameter("username", "u", "user name", "^(\\S+)$", alwaysVisible, "",
                        "MQTT username; for SCRAM it must equal the SCRAM user name.");
        defineParameter("password", "P", "secret", "^(\\S+)$", alwaysVisible, "",
                        "SCRAM password or HMAC-SHA256 shared secret. Never sent over the wire.");
        defineParameter("method", "m", "method", "^(SCRAM-SHA-256|HMAC-SHA256)$", alwaysVisible,
                        "SCRAM-SHA-256", "Enhanced authentication method: SCRAM-SHA-256 or HMAC-SHA256.");
        defineOption("reauth", "", alwaysVisible,
                     "After connecting, start a re-authentication (AUTH 0x19) on the live connection.");
        defineOption("quiet", "", alwaysVisible, "Print only errors and the final result.");
        defineOption("help", "", alwaysVisible, "Show help.");
        defineOption("version", "v", alwaysVisible, "Print the version and exit.");
    }
};

/// Appends a big-endian 16-bit integer to @p out.
void appendU16(std::string& out, const uint16_t value)
{
    out.push_back(static_cast<char>((value >> 8) & 0xFF));
    out.push_back(static_cast<char>(value & 0xFF));
}

/// Appends an MQTT UTF-8/binary string (16-bit length prefix + bytes) to @p out.
void appendString(std::string& out, const std::string_view text)
{
    appendU16(out, static_cast<uint16_t>(text.size()));
    out.append(text);
}

/// Appends an MQTT variable byte integer to @p out.
void appendVarint(std::string& out, size_t value)
{
    do
    {
        auto byte = static_cast<uint8_t>(value % 128);
        value /= 128;
        if (value > 0)
        {
            byte |= 0x80;
        }
        out.push_back(static_cast<char>(byte));
    } while (value > 0);
}

/// Reads an MQTT variable byte integer from @p data at @p offset into @p value. Returns false on
/// truncation or an over-long encoding.
bool readVarint(const std::string_view data, size_t& offset, size_t& value)
{
    value = 0;
    size_t multiplier = 1;
    for (int count = 0; count < 4 && offset < data.size(); ++count)
    {
        const auto byte = static_cast<uint8_t>(data[offset++]);
        value += (byte & 0x7F) * multiplier;
        if ((byte & 0x80) == 0)
        {
            return true;
        }
        multiplier *= 128;
    }
    return false;
}

/// Encodes one MQTT 5 string/binary property (property id + 16-bit length + value).
std::string authProperty(const uint8_t id, const std::string_view value)
{
    std::string out;
    out.push_back(static_cast<char>(id));
    appendU16(out, static_cast<uint16_t>(value.size()));
    out.append(value);
    return out;
}

/// Wraps @p body in an MQTT fixed header with the variable-length remaining size.
std::string frame(const uint8_t header, const std::string& body)
{
    std::string out;
    out.push_back(static_cast<char>(header));
    appendVarint(out, body.size());
    out.append(body);
    return out;
}

/// Builds an MQTT 5 CONNECT with username and AuthenticationMethod/AuthenticationData properties;
/// the password is deliberately never included in the packet.
std::string connectPacket(const std::string& clientId, const std::string& username,
                          const std::string& method, const std::string& authData)
{
    std::string properties = authProperty(0x15, method);
    if (!authData.empty())
    {
        properties += authProperty(0x16, authData);
    }
    std::string body;
    appendString(body, "MQTT");
    body.push_back(5);    ///< Protocol level 5.
    body.push_back(static_cast<char>(0x02 | 0x80)); ///< Clean start and user name present; no password on the wire.
    appendU16(body, 60);  ///< Keep alive.
    appendVarint(body, properties.size());
    body += properties;
    appendString(body, clientId);
    appendString(body, username);
    return frame(0x10, body);
}

/// Builds an MQTT 5 AUTH packet with its reason code, AuthenticationMethod and optional
/// AuthenticationData.
std::string authPacket(const uint8_t reason, const std::string& method, const std::string& data)
{
    std::string properties = authProperty(0x15, method);
    if (!data.empty())
    {
        properties += authProperty(0x16, data);
    }
    std::string body;
    body.push_back(static_cast<char>(reason));
    appendVarint(body, properties.size());
    body += properties;
    return frame(0xF0, body);
}

struct ServerPacket
{
    uint8_t     type {0};
    uint8_t     reason {0};
    std::string method;
    std::string data;
    bool        parseOk {false};
};

/// Parses one frame received from the broker (CONNACK, AUTH or DISCONNECT) into @p out; returns
/// false when the frame is truncated or has an unreadable property block.
bool parseServerPacket(const std::string& packet, ServerPacket& out)
{
    if (packet.empty())
    {
        return false;
    }
    out = {};
    out.type = static_cast<uint8_t>(static_cast<uint8_t>(packet[0]) & 0xF0);
    size_t offset = 1;
    size_t remaining = 0;
    if (!readVarint(packet, offset, remaining) || offset + remaining > packet.size())
    {
        return false;
    }
    const auto body = std::string_view(packet).substr(offset, remaining);
    if (out.type == 0x20) ///< CONNACK: [session present][reason code][properties]
    {
        if (body.size() < 2)
        {
            return false;
        }
        out.reason = static_cast<uint8_t>(body[1]);
        out.parseOk = true;
        return true;
    }
    if (out.type == 0xE0) ///< DISCONNECT: [reason code][properties]
    {
        out.reason = body.empty() ? 0 : static_cast<uint8_t>(body[0]);
        out.parseOk = true;
        return true;
    }
    if (out.type == 0xF0) ///< AUTH: [reason code][properties]
    {
        if (body.empty())
        {
            return false;
        }
        out.reason = static_cast<uint8_t>(body[0]);
        size_t propertiesOffset = 1;
        size_t propertiesLength = 0;
        if (!readVarint(body, propertiesOffset, propertiesLength) ||
            propertiesOffset + propertiesLength > body.size())
        {
            return false;
        }
        const auto end = propertiesOffset + propertiesLength;
        while (propertiesOffset < end)
        {
            const auto id = static_cast<uint8_t>(body[propertiesOffset++]);
            if (propertiesOffset + 2 > end)
            {
                return false;
            }
            const auto length = (static_cast<uint16_t>(static_cast<uint8_t>(body[propertiesOffset])) << 8) |
                                static_cast<uint8_t>(body[propertiesOffset + 1]);
            propertiesOffset += 2;
            if (propertiesOffset + length > end)
            {
                return false;
            }
            const auto value = std::string(body.substr(propertiesOffset, length));
            propertiesOffset += length;
            if (id == 0x15)
            {
                out.method = value;
            }
            else if (id == 0x16)
            {
                out.data = value;
            }
        }
        out.parseOk = true;
        return true;
    }
    out.parseOk = true;
    return true;
}

class WireClient
{
public:
    /// Opens the TCP connection to @p host:@p port, with a five-second timeout.
    bool connect(const std::string& host, const uint16_t port)
    {
        try
        {
            m_socket.open(Host(String(host), port), Socket::OpenMode::CONNECT, true, 5000ms);
            return true;
        }
        catch (const std::exception& error)
        {
            CERR("Connection to " << host << ":" << port << " failed: " << error.what());
            return false;
        }
    }

    /// Writes one framed MQTT packet to the socket.
    bool send(const std::string& packet)
    {
        try
        {
            Buffer buffer;
            buffer.append(packet.data(), packet.size());
            m_socket.write(buffer);
            return true;
        }
        catch (const std::exception& error)
        {
            CERR("Send failed: " << error.what());
            return false;
        }
    }

    /// Waits for and parses the next MQTT frame from the broker within @p timeout.
    bool read(ServerPacket& out, const chrono::milliseconds timeout = 5000ms)
    {
        const auto deadline = chrono::steady_clock::now() + timeout;
        while (chrono::steady_clock::now() < deadline)
        {
            if (std::string packet; extractPacket(packet))
            {
                if (!parseServerPacket(packet, out))
                {
                    CERR("Malformed packet from the broker.");
                    return false;
                }
                return true;
            }
            if (!m_socket.readyToRead(100ms))
            {
                continue;
            }
            Buffer chunk;
            if (m_socket.read(chunk, 4096) == 0)
            {
                CERR("The broker closed the connection.");
                return false;
            }
            m_pending.append(reinterpret_cast<const char*>(chunk.data()), chunk.bytes());
        }
        CERR("Timed out waiting for the broker.");
        return false;
    }

    /// Closes the socket, ignoring errors while shutting down.
    void close()
    {
        try
        {
            m_socket.close();
        }
        catch (...)
        {
        }
    }

private:
    /// Removes one complete MQTT frame from the buffered stream into @p packet.
    bool extractPacket(std::string& packet)
    {
        if (m_pending.size() < 2)
        {
            return false;
        }
        size_t offset = 1;
        size_t remaining = 0;
        if (!readVarint(m_pending, offset, remaining))
        {
            return false;
        }
        if (m_pending.size() < offset + remaining)
        {
            return false;
        }
        packet.assign(m_pending.data(), offset + remaining);
        m_pending.erase(0, offset + remaining);
        return true;
    }

    TCPSocket   m_socket;
    std::string m_pending;
};

class DemoRunner
{
public:
    /// Stores the connection identity, secret, chosen method and output verbosity.
    DemoRunner(const std::string& clientId, const std::string& username, const std::string& secret,
               const std::string& method, const bool quiet)
        : m_clientId(clientId), m_username(username), m_secret(secret), m_method(method), m_quiet(quiet)
    {
    }

    /// Connects to the broker, runs the selected method's exchange and optionally re-authenticates;
    /// returns 0 on success and 1 on connection or authentication failure.
    int run(const std::string& host, const uint16_t port, const bool reauth)
    {
        if (!m_wire.connect(host, port))
        {
            return 1;
        }
        int result = 1;
        try
        {
            if (m_method == "SCRAM-SHA-256")
            {
                result = runScram(reauth);
            }
            else
            {
                result = runHmac(reauth);
            }
        }
        catch (const std::exception& error)
        {
            CERR("Authentication failed: " << error.what());
            result = 1;
        }
        m_wire.close();
        return result;
    }

private:
    /// Prints one progress line unless --quiet was given.
    void say(const std::string& message) const
    {
        if (!m_quiet)
        {
            COUT(message);
        }
    }

    /// Human-readable name of an MQTT reason code for output and diagnostics.
    std::string reasonName(const uint8_t reason) const
    {
        switch (reason)
        {
        case 0x00: return "Success";
        case 0x18: return "Continue authentication";
        case 0x19: return "Re-authenticate";
        case 0x86: return "Bad user name or password";
        case 0x87: return "Not authorized";
        case 0x8C: return "Bad authentication method";
        default: return "0x" + hexEncode(std::string(1, static_cast<char>(reason)));
        }
    }

    /// Reports an unexpected or refusing packet for @p stage and returns the failure exit code.
    int failPacket(const ServerPacket& packet, const std::string& stage) const
    {
        if (packet.type == 0xE0)
        {
            CERR(stage << ": broker sent DISCONNECT " << reasonName(packet.reason));
        }
        else if (packet.type == 0x20)
        {
            CERR(stage << ": CONNACK " << reasonName(packet.reason));
        }
        else
        {
            CERR(stage << ": unexpected packet 0x" << hexEncode(std::string(1, static_cast<char>(packet.type))));
        }
        return 1;
    }

    /// Runs one SCRAM-SHA-256 exchange, either starting with CONNECT or with AUTH 0x19
    /// re-authentication; parses server-first, sends client-final and verifies server-final.
    int performScramExchange(const bool reauthPhase)
    {
        const auto clientNonce = hexEncode(randomBytes(18));
        const auto clientFirstBare = "n=" + m_username + ",r=" + clientNonce;
        const auto clientFirst = "n,," + clientFirstBare;
        if (reauthPhase)
        {
            say("AUTH 0x19 Re-authenticate, AuthenticationData=client-first");
            m_wire.send(authPacket(0x19, m_method, clientFirst));
        }
        else
        {
            say("CONNECT with AuthenticationMethod=" + m_method + ", AuthenticationData=client-first");
            m_wire.send(connectPacket(m_clientId, m_username, m_method, clientFirst));
        }

        bool        gotServerFirst = false;
        std::string serverFirst;
        std::string clientFinalWithoutProof;
        std::string authMessage;
        std::string storedKey;
        std::string serverKey;
        ServerPacket packet;
        for (;;)
        {
            if (!m_wire.read(packet))
            {
                return 1;
            }
            if (packet.type == 0xE0)
            {
                return failPacket(packet, reauthPhase ? "re-authentication" : "CONNECT");
            }
            if (packet.type == 0x20)
            {
                if (reauthPhase)
                {
                    return failPacket(packet, "re-authentication");
                }
                if (packet.reason != 0x00)
                {
                    return failPacket(packet, "CONNECT");
                }
                say("CONNACK " + reasonName(packet.reason));
                return 0;
            }
            if (packet.type == 0xF0 && packet.reason == 0x00)
            {
                if (!reauthPhase)
                {
                    return failPacket(packet, "CONNECT");
                }
                say("AUTH 0x00 Success (re-authenticated)");
                return 0;
            }
            if (packet.type != 0xF0 || packet.reason != 0x18)
            {
                return failPacket(packet, "SCRAM exchange");
            }
            if (!gotServerFirst)
            {
                gotServerFirst = true;
                serverFirst = packet.data;
                say("AUTH 0x18 server-first: " + serverFirst);
                std::map<char, std::string> attributes;
                size_t start = 0;
                while (start <= serverFirst.size())
                {
                    const auto comma = serverFirst.find(',', start);
                    const auto token = serverFirst.substr(
                        start, comma == std::string::npos ? std::string::npos : comma - start);
                    if (token.size() >= 2 && token[1] == '=')
                    {
                        attributes[token[0]] = token.substr(2);
                    }
                    if (comma == std::string::npos)
                    {
                        break;
                    }
                    start = comma + 1;
                }
                if (!attributes.contains('r') || !attributes.contains('s') ||
                    !attributes.contains('i') || !attributes['r'].starts_with(clientNonce))
                {
                    CERR("server-first rejected: bad nonce, salt or iteration count");
                    return 1;
                }
                std::string salt;
                if (!base64Decode(attributes['s'], salt))
                {
                    CERR("server-first rejected: salt is not base64");
                    return 1;
                }
                int iterations = 0;
                try
                {
                    iterations = std::stoi(attributes['i']);
                }
                catch (const std::exception&)
                {
                    CERR("server-first rejected: iteration count is not a number");
                    return 1;
                }
                if (iterations < 1 || iterations > 1000000)
                {
                    CERR("server-first rejected: iteration count out of range");
                    return 1;
                }
                const auto saltedPassword = pbkdf2Sha256(m_secret, salt, iterations);
                const auto clientKey = hmacSha256(saltedPassword, "Client Key");
                storedKey = sha256(clientKey);
                serverKey = hmacSha256(saltedPassword, "Server Key");
                clientFinalWithoutProof = "c=" + base64Encode("n,,") + ",r=" + attributes['r'];
                authMessage = clientFirstBare + "," + serverFirst + "," + clientFinalWithoutProof;
                const auto clientSignature = hmacSha256(storedKey, authMessage);
                const auto proof = base64Encode(xorBytes(clientKey, clientSignature));
                const auto clientFinal = clientFinalWithoutProof + ",p=" + proof;
                say("AUTH 0x18 client-final: " + clientFinal);
                m_wire.send(authPacket(0x18, m_method, clientFinal));
                continue;
            }
            // Server-final-message carries the server signature; verify it before acknowledging.
            if (!packet.data.starts_with("v="))
            {
                CERR("AUTH 0x18 server-final has no v= signature");
                return 1;
            }
            std::string signature;
            if (!base64Decode(std::string_view(packet.data).substr(2), signature))
            {
                CERR("AUTH 0x18 server-final signature is not base64");
                return 1;
            }
            const auto expected = hmacSha256(serverKey, authMessage);
            if (!constantTimeEquals(signature, expected))
            {
                CERR("AUTH 0x18 server signature does not match: the broker does not know the secret");
                return 1;
            }
            say("AUTH 0x18 server-final: " + packet.data + " (verified)");
            say("AUTH 0x18 client acknowledgement");
            m_wire.send(authPacket(0x18, m_method, {}));
        }
    }

    /// Runs the SCRAM connect exchange and, when @p reauth is set, a re-authentication after it.
    int runScram(const bool reauth)
    {
        if (performScramExchange(false) != 0)
        {
            return 1;
        }
        if (!reauth)
        {
            return 0;
        }
        return performScramExchange(true);
    }

    /// Runs one HMAC-SHA256 exchange, either starting with CONNECT or with AUTH 0x19
    /// re-authentication; answers the broker's nonce challenge with the keyed HMAC.
    int performHmacExchange(const bool reauthPhase)
    {
        if (reauthPhase)
        {
            say("AUTH 0x19 Re-authenticate");
            m_wire.send(authPacket(0x19, m_method, {}));
        }
        else
        {
            say("CONNECT with AuthenticationMethod=" + m_method);
            m_wire.send(connectPacket(m_clientId, m_username, m_method, {}));
        }
        ServerPacket packet;
        if (!m_wire.read(packet))
        {
            return 1;
        }
        if (packet.type != 0xF0 || packet.reason != 0x18)
        {
            return failPacket(packet, reauthPhase ? "re-authentication challenge" : "CONNECT");
        }
        say("AUTH 0x18 challenge nonce: " + packet.data);
        const auto answer = hexEncode(hmacSha256(m_secret, packet.data + ":" + m_clientId));
        say("AUTH 0x18 HMAC-SHA256 answer: " + answer);
        m_wire.send(authPacket(0x18, m_method, answer));
        if (!m_wire.read(packet))
        {
            return 1;
        }
        if (reauthPhase)
        {
            if (packet.type == 0xF0 && packet.reason == 0x00)
            {
                say("AUTH 0x00 Success (re-authenticated)");
                return 0;
            }
            return failPacket(packet, "re-authentication");
        }
        if (packet.type == 0x20 && packet.reason == 0x00)
        {
            say("CONNACK Success");
            return 0;
        }
        return failPacket(packet, "CONNECT");
    }

    /// Runs the HMAC connect exchange and, when @p reauth is set, a re-authentication after it.
    int runHmac(const bool reauth)
    {
        if (performHmacExchange(false) != 0)
        {
            return 1;
        }
        if (!reauth)
        {
            return 0;
        }
        return performHmacExchange(true);
    }

    WireClient  m_wire;
    std::string m_clientId;
    std::string m_username;
    std::string m_secret;
    std::string m_method;
    bool        m_quiet;
};

} // namespace

/// Entry point: parses options, validates required arguments and runs the demo client.
int main(const int argc, const char* argv[])
{
    DemoAuthCommandLine commandLine;
    try
    {
        commandLine.init(static_cast<size_t>(argc), argv);
    }
    catch (const Exception& exception)
    {
        CERR(exception.message());
        CERR("Run 'xmq_demo_auth --help' for the list of options.");
        return 2;
    }
    if (commandLine.hasOption("version"))
    {
        COUT(XMQ_VERSION_NUMBER);
        return 0;
    }
    if (commandLine.hasOption("help"))
    {
        commandLine.printHelp(120);
        return 0;
    }
    const auto username = std::string(commandLine.getOptionValue("username").c_str());
    const auto password = std::string(commandLine.getOptionValue("password").c_str());
    if (username.empty())
    {
        CERR("Missing option: -u, --username is required.");
        return 2;
    }
    if (password.empty())
    {
        CERR("Missing option: -P, --password is required.");
        return 2;
    }
    int port = 0;
    try
    {
        port = std::stoi(std::string(commandLine.getOptionValue("port").c_str()));
    }
    catch (const std::exception&)
    {
        port = 0;
    }
    if (port < 1 || port > 65535)
    {
        CERR("--port must be a number from 1 to 65535.");
        return 2;
    }
    const auto method = std::string(commandLine.getOptionValue("method").c_str());
    if (method != "SCRAM-SHA-256" && method != "HMAC-SHA256")
    {
        CERR("--method must be SCRAM-SHA-256 or HMAC-SHA256.");
        return 2;
    }
    DemoRunner runner(std::string(commandLine.getOptionValue("client-id").c_str()), username, password,
                      method, commandLine.hasOption("quiet"));
    return runner.run(std::string(commandLine.getOptionValue("host").c_str()),
                      static_cast<uint16_t>(port), commandLine.hasOption("reauth"));
}
