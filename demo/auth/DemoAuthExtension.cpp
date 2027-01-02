/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/**
 * @file DemoAuthExtension.cpp
 * @brief A demonstration enhanced authenticator: SCRAM-SHA-256 and HMAC-SHA256 over MQTT 5 AUTH.
 *
 * Both schemes never put the user's secret into the CONNECT packet. SCRAM-SHA-256 is a
 * client-first/server-first/client-final/server-final exchange (RFC 5802 / RFC 7677, without
 * channel binding); HMAC-SHA256 is a single nonce challenge answered with an HMAC. The MQTT 5
 * AUTH packets carry the exchange messages in the AuthenticationData property (an AUTH packet
 * has no payload), and the broker's CONNECT-time exchange starts with the client's first message
 * in the CONNECT's AuthenticationData.
 *
 * This is a demo, not a production authenticator: the secrets live in the extension settings.
 */

#include "DemoAuthCrypto.h"
#include "extension/XmqExtension.h"

#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;

constexpr std::string_view scramMethod = "SCRAM-SHA-256";
constexpr std::string_view hmacMethod = "HMAC-SHA256";

/// Removes leading and trailing spaces, tabs and line endings from @p text.
std::string trim(const std::string& text)
{
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string::npos)
    {
        return {};
    }
    const auto last = text.find_last_not_of(" \t\r\n");
    return text.substr(first, last - first + 1);
}

/// Splits a comma-separated list of SCRAM `key=value` attributes into @p attributes.
/// Returns false on a malformed token or a repeated attribute key.
bool parseAttributes(const std::string_view text, std::map<char, std::string>& attributes)
{
    attributes.clear();
    size_t start = 0;
    while (start <= text.size())
    {
        const auto comma = text.find(',', start);
        const auto token = text.substr(start, comma == std::string_view::npos ? std::string_view::npos
                                                                              : comma - start);
        if (token.size() < 2 || token[1] != '=')
        {
            return false;
        }
        if (attributes.contains(token[0]))
        {
            return false;
        }
        attributes.emplace(token[0], std::string(token.substr(2)));
        if (comma == std::string_view::npos)
        {
            break;
        }
        start = comma + 1;
    }
    return !attributes.empty();
}

/// Decodes the SCRAM username escapes `=2C` (comma) and `=3D` (equals); returns empty on a bad
/// escape.
std::string unescapeScramName(const std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i)
    {
        if (text[i] != '=')
        {
            out.push_back(text[i]);
            continue;
        }
        if (i + 2 >= text.size())
        {
            return {};
        }
        const auto escape = text.substr(i + 1, 2);
        if (escape == "2C")
            out.push_back(',');
        else if (escape == "3D")
            out.push_back('=');
        else
            return {};
        i += 2;
    }
    return out;
}

/// True when a SCRAM nonce is non-empty, printable, at most 256 bytes and contains no comma.
bool validNonce(const std::string_view nonce)
{
    if (nonce.empty() || nonce.size() > 256)
    {
        return false;
    }
    for (const auto ch: nonce)
    {
        const auto byte = static_cast<unsigned char>(ch);
        if (byte < 0x21 || byte > 0x7E || ch == ',')
        {
            return false;
        }
    }
    return true;
}

/// The extension settings snapshot read by reload() and shared by all authentication threads.
struct Config
{
    std::map<std::string, std::string> users; ///< SCRAM/HMAC login -> shared secret.
    int                                iterations {4096};
};

/// One AUTH exchange's private state, keyed by client id and kept only between its steps.
struct Exchange
{
    std::string method;
    bool        hmac {false};

    // SCRAM state.
    std::string username;
    std::string gs2Header;
    std::string clientFirstBare;
    std::string serverFirst;
    std::string combinedNonce;
    std::string storedKey;
    std::string serverKey;
    int         scramStage {0}; ///< 0 await client-first, 1 await client-final, 2 await final ack.

    // HMAC state.
    std::string nonce;
    std::string expected;

    std::chrono::steady_clock::time_point touched {std::chrono::steady_clock::now()};
};

/**
 * @brief Demonstration MQTT 5 enhanced authenticator for SCRAM-SHA-256 and HMAC-SHA256.
 *
 * The extension keeps one set of configured demo users and a table of in-flight exchanges keyed
 * by client id. Each authenticateStep() call advances the exchange for that client: SCRAM runs
 * client-first -> server-first -> client-final -> server-final -> acknowledgement, while HMAC
 * answers a fresh nonce challenge with one keyed hash. Exchanges are dropped once they complete
 * or are abandoned for ten minutes; the settings are reloaded as one immutable snapshot.
 */
class DemoAuthExtension final : public xmq::XmqExtensionBase
{
public:
    using XmqExtensionBase::XmqExtensionBase;

    /// Starts the extension: reads the settings by delegating to reload().
    bool start() override
    {
        return reload();
    }

    /// Stops the extension and drops any exchanges still in flight.
    bool stop() override
    {
        {
            const std::scoped_lock lock(m_exchangesMutex);
            m_exchanges.clear();
        }
        return true;
    }

    /// Parses the `users` and `iterations` settings into an immutable snapshot. If anything is
    /// malformed (missing user, bad `user:secret` line, out-of-range iterations) the old snapshot
    /// is kept and the extension reports a failure.
    bool reload() override
    {
        auto config = std::make_shared<Config>();
        std::istringstream stream(setting("users"));
        std::string        line;
        while (std::getline(stream, line))
        {
            line = trim(line);
            if (line.empty() || line.starts_with('#'))
            {
                continue;
            }
            const auto separator = line.find(':');
            if (separator == std::string::npos || separator == 0 || separator + 1 >= line.size())
            {
                log(XMQ_LOG_ERROR, "'users' line must be user:secret");
                return false;
            }
            config->users[trim(line.substr(0, separator))] = line.substr(separator + 1);
        }
        if (config->users.empty())
        {
            log(XMQ_LOG_ERROR, "no users configured; set 'users' to one or more user:secret lines");
            return false;
        }
        if (const auto text = trim(setting("iterations", "4096")); !text.empty())
        {
            try
            {
                size_t consumed = 0;
                config->iterations = std::stoi(text, &consumed);
                if (consumed != text.size() || config->iterations < 1 || config->iterations > 1000000)
                {
                    throw std::out_of_range("iterations");
                }
            }
            catch (const std::exception&)
            {
                log(XMQ_LOG_ERROR, "iterations must be an integer from 1 to 1000000, got: " + text);
                return false;
            }
        }
        {
            const std::scoped_lock lock(m_configMutex);
            m_config = std::move(config);
        }
        log(XMQ_LOG_INFO, "ready for methods SCRAM-SHA-256 and HMAC-SHA256");
        return true;
    }

    /// Answers ordinary CONNECT credentials by abstaining, so another authenticator or the
    /// broker's accounts decide those connections; this extension is for MQTT 5 AUTH only.
    xmq_auth_decision authenticate(const xmq_auth_request& /*request*/) override
    {
        // The regular CONNECT path is not what this extension is for: an enhanced authenticator
        // answers only MQTT 5 AUTH exchanges. Abstaining keeps the next authenticator (or the
        // broker's accounts) in charge of ordinary username/password clients.
        return XMQ_AUTH_NOT_HANDLED;
    }

    /// Called by the broker for every step of an MQTT 5 AUTH exchange. Returns NOT_HANDLED for a
    /// method other than SCRAM-SHA-256/HMAC-SHA256, otherwise dispatches to the method's state
    /// machine and translates an exception into SUBSYSTEM_ERROR.
    xmq_enhanced_decision authenticateStep(const xmq_enhanced_request& request,
                                           char* challenge, const size_t challengeSize,
                                           size_t* challengeLength) override
    {
        *challengeLength = 0;
        const auto method = xmq::view(request.method);
        if (method != scramMethod && method != hmacMethod)
        {
            return XMQ_ENHANCED_NOT_HANDLED;
        }
        std::shared_ptr<const Config> config;
        {
            const std::scoped_lock lock(m_configMutex);
            config = m_config;
        }
        if (!config)
        {
            return XMQ_ENHANCED_SUBSYSTEM_ERROR;
        }

        const auto clientId = std::string(xmq::view(request.client_id));
        const auto username = std::string(xmq::view(request.username));
        const auto data = std::string(xmq::view(request.method_data));
        if (clientId.empty() || clientId.size() > 1024)
        {
            return XMQ_ENHANCED_DENY;
        }
        if (data.size() > 16384)
        {
            return XMQ_ENHANCED_DENY;
        }

        try
        {
            if (method == scramMethod)
            {
                return scramStep(clientId, username, data, *config, challenge, challengeSize, *challengeLength);
            }
            return hmacStep(clientId, username, data, *config, challenge, challengeSize, *challengeLength);
        }
        catch (const std::exception& error)
        {
            log(XMQ_LOG_ERROR, error.what());
            eraseExchange(clientId);
            return XMQ_ENHANCED_SUBSYSTEM_ERROR;
        }
    }

private:
    /// Runs one SCRAM-SHA-256 step: parses client-first (with an optional empty prompt step),
    /// verifies client-final and returns the server-final signature, then admits the client after
    /// the final acknowledgement.
    xmq_enhanced_decision scramStep(const std::string& clientId, const std::string& username,
                                    const std::string& data, const Config& config,
                                    char* challenge, const size_t challengeSize,
                                    size_t& challengeLength)
    {
        Exchange state;
        {
            const std::scoped_lock lock(m_exchangesMutex);
            pruneLocked();
            const auto found = m_exchanges.find(clientId);
            if (found != m_exchanges.end() && found->second.method == scramMethod && !found->second.hmac)
            {
                state = found->second;
            }
        }

        const auto stage = state.scramStage;
        if (stage == 1)
        {
            // Client-final-message: verify the proof and answer with the server signature.
            const auto proofAt = data.rfind(",p=");
            if (proofAt == std::string::npos || data.find(",p=") != proofAt)
            {
                log(XMQ_LOG_WARNING, "SCRAM client-final has no trailing proof");
                eraseExchange(clientId);
                return XMQ_ENHANCED_DENY;
            }
            const auto withoutProof = std::string_view(data).substr(0, proofAt);
            const auto proofText = std::string_view(data).substr(proofAt + 3);
            std::map<char, std::string> attributes;
            if (!parseAttributes(withoutProof, attributes))
            {
                log(XMQ_LOG_WARNING, "SCRAM client-final is malformed");
                eraseExchange(clientId);
                return XMQ_ENHANCED_DENY;
            }
            std::string channelBinding;
            if (!attributes.contains('c') || attributes.contains('p') ||
                !demo_auth::base64Decode(attributes['c'], channelBinding) ||
                channelBinding != state.gs2Header || !attributes.contains('r') ||
                attributes['r'] != state.combinedNonce)
            {
                log(XMQ_LOG_WARNING, "SCRAM client-final does not match the exchange");
                eraseExchange(clientId);
                return XMQ_ENHANCED_DENY;
            }
            std::string proof;
            if (!demo_auth::base64Decode(proofText, proof) || proof.size() != 32)
            {
                log(XMQ_LOG_WARNING, "SCRAM client proof is malformed");
                eraseExchange(clientId);
                return XMQ_ENHANCED_DENY;
            }
            const auto authMessage = state.clientFirstBare + "," + state.serverFirst + "," +
                                     std::string(withoutProof);
            const auto clientSignature = demo_auth::hmacSha256(state.storedKey, authMessage);
            const auto clientKey = demo_auth::xorBytes(proof, clientSignature);
            if (!demo_auth::constantTimeEquals(demo_auth::sha256(clientKey), state.storedKey))
            {
                log(XMQ_LOG_WARNING, "SCRAM proof rejected for user '" + state.username + "'");
                eraseExchange(clientId);
                return XMQ_ENHANCED_DENY;
            }
            const auto serverSignature = demo_auth::hmacSha256(state.serverKey, authMessage);
            const auto serverFinal = "v=" + demo_auth::base64Encode(serverSignature);

            {
                const std::scoped_lock lock(m_exchangesMutex);
                auto& exchange = m_exchanges[clientId];
                exchange = state;
                exchange.scramStage = 2;
                exchange.touched = std::chrono::steady_clock::now();
            }
            return setChallenge(serverFinal, challenge, challengeSize, challengeLength);
        }

        if (stage == 2)
        {
            eraseExchange(clientId);
            if (!data.empty())
            {
                log(XMQ_LOG_WARNING, "SCRAM exchange expected a final acknowledgement");
                return XMQ_ENHANCED_DENY;
            }
            log(XMQ_LOG_INFO, "SCRAM-SHA-256 authenticated user '" + state.username + "'");
            return XMQ_ENHANCED_ALLOW;
        }

        // No exchange in flight (or awaiting client-first after an empty re-authentication step).
        if (data.empty())
        {
            Exchange fresh;
            fresh.method = std::string(scramMethod);
            fresh.scramStage = 0;
            const std::scoped_lock lock(m_exchangesMutex);
            pruneLocked();
            m_exchanges[clientId] = fresh;
            return setChallenge({}, challenge, challengeSize, challengeLength);
        }

        // Client-first-message: gs2-header + client-first-bare.
        const auto firstComma = data.find(',');
        const auto secondComma = firstComma == std::string::npos ? std::string::npos : data.find(',', firstComma + 1);
        if (firstComma == std::string::npos || secondComma == std::string::npos)
        {
            log(XMQ_LOG_WARNING, "SCRAM client-first is malformed");
            return XMQ_ENHANCED_DENY;
        }
        const auto gs2Flag = data.substr(0, firstComma);
        const auto authzid = data.substr(firstComma + 1, secondComma - firstComma - 1);
        if ((gs2Flag != "n" && gs2Flag != "y") || !authzid.empty())
        {
            log(XMQ_LOG_WARNING, "SCRAM channel binding or authorization id is not supported");
            return XMQ_ENHANCED_DENY;
        }
        const auto gs2Header = data.substr(0, secondComma + 1);
        const auto clientFirstBare = data.substr(secondComma + 1);
        std::map<char, std::string> attributes;
        if (!parseAttributes(clientFirstBare, attributes) || !attributes.contains('n') ||
            !attributes.contains('r') || attributes.contains('m'))
        {
            log(XMQ_LOG_WARNING, "SCRAM client-first is malformed or requires an unsupported extension");
            return XMQ_ENHANCED_DENY;
        }
        const auto scramUser = unescapeScramName(attributes['n']);
        if (scramUser.empty() || attributes['n'].empty() || !validNonce(attributes['r']))
        {
            log(XMQ_LOG_WARNING, "SCRAM client-first has an empty user or a bad nonce");
            return XMQ_ENHANCED_DENY;
        }
        if (scramUser != username)
        {
            log(XMQ_LOG_WARNING, "SCRAM user '" + scramUser + "' does not match MQTT username '" +
                                     username + "'");
            return XMQ_ENHANCED_DENY;
        }
        const auto user = config.users.find(scramUser);
        if (user == config.users.end())
        {
            log(XMQ_LOG_WARNING, "SCRAM user '" + scramUser + "' is not configured");
            return XMQ_ENHANCED_DENY;
        }

        const auto salt = demo_auth::randomBytes(16);
        const auto serverNonce = demo_auth::base64Encode(demo_auth::randomBytes(18));
        const auto combinedNonce = attributes['r'] + serverNonce;
        const auto saltedPassword =
            demo_auth::pbkdf2Sha256(user->second, salt, config.iterations);
        const auto clientKey = demo_auth::hmacSha256(saltedPassword, "Client Key");
        const auto storedKey = demo_auth::sha256(clientKey);
        const auto serverKey = demo_auth::hmacSha256(saltedPassword, "Server Key");
        const auto serverFirst = "r=" + combinedNonce + ",s=" + demo_auth::base64Encode(salt) +
                                 ",i=" + std::to_string(config.iterations);

        Exchange next;
        next.method = std::string(scramMethod);
        next.username = scramUser;
        next.gs2Header = gs2Header;
        next.clientFirstBare = clientFirstBare;
        next.serverFirst = serverFirst;
        next.combinedNonce = combinedNonce;
        next.storedKey = storedKey;
        next.serverKey = serverKey;
        next.scramStage = 1;
        next.touched = std::chrono::steady_clock::now();
        {
            const std::scoped_lock lock(m_exchangesMutex);
            pruneLocked();
            m_exchanges[clientId] = next;
        }
        log(XMQ_LOG_INFO, "SCRAM challenge for user '" + scramUser + "'");
        return setChallenge(serverFirst, challenge, challengeSize, challengeLength);
    }

    /// Runs one HMAC-SHA256 step: sends a fresh nonce when there is no challenge in flight, or
    /// checks a constant-time response against `hex(HMAC(secret, nonce:client_id))`.
    xmq_enhanced_decision hmacStep(const std::string& clientId, const std::string& username,
                                   const std::string& data, const Config& config,
                                   char* challenge, const size_t challengeSize,
                                   size_t& challengeLength)
    {
        Exchange state;
        bool     hasState = false;
        {
            const std::scoped_lock lock(m_exchangesMutex);
            pruneLocked();
            if (const auto found = m_exchanges.find(clientId);
                found != m_exchanges.end() && found->second.method == hmacMethod && found->second.hmac)
            {
                state = found->second;
                hasState = true;
            }
        }

        if (hasState)
        {
            eraseExchange(clientId);
            if (!demo_auth::constantTimeEquals(data, state.expected))
            {
                log(XMQ_LOG_WARNING, "HMAC-SHA256 answer rejected for user '" + state.username + "'");
                return XMQ_ENHANCED_DENY;
            }
            log(XMQ_LOG_INFO, "HMAC-SHA256 authenticated user '" + state.username + "'");
            return XMQ_ENHANCED_ALLOW;
        }

        if (!data.empty())
        {
            log(XMQ_LOG_WARNING, "HMAC-SHA256 answer arrived with no challenge in flight");
            return XMQ_ENHANCED_DENY;
        }
        const auto user = config.users.find(username);
        if (username.empty() || user == config.users.end())
        {
            log(XMQ_LOG_WARNING, "HMAC-SHA256 user '" + username + "' is not configured");
            return XMQ_ENHANCED_DENY;
        }
        const auto nonce = demo_auth::hexEncode(demo_auth::randomBytes(16));
        const auto expected = demo_auth::hexEncode(demo_auth::hmacSha256(user->second, nonce + ":" + clientId));

        Exchange next;
        next.method = std::string(hmacMethod);
        next.hmac = true;
        next.username = username;
        next.nonce = nonce;
        next.expected = expected;
        next.touched = std::chrono::steady_clock::now();
        {
            const std::scoped_lock lock(m_exchangesMutex);
            pruneLocked();
            m_exchanges[clientId] = next;
        }
        log(XMQ_LOG_INFO, "HMAC-SHA256 challenge for user '" + username + "'");
        return setChallenge(nonce, challenge, challengeSize, challengeLength);
    }

    /// Removes the exchange state of @p clientId, ending the exchange.
    void eraseExchange(const std::string& clientId)
    {
        const std::scoped_lock lock(m_exchangesMutex);
        m_exchanges.erase(clientId);
    }

    /// Drops exchanges abandoned for more than ten minutes; caller holds m_exchangesMutex.
    void pruneLocked()
    {
        const auto now = std::chrono::steady_clock::now();
        for (auto it = m_exchanges.begin(); it != m_exchanges.end();)
        {
            if (now - it->second.touched > 10min)
            {
                it = m_exchanges.erase(it);
            }
            else
            {
                ++it;
            }
        }
    }

    /// Copies @p text into the broker's challenge buffer and returns CONTINUE, or
    /// SUBSYSTEM_ERROR when the buffer is too small.
    static xmq_enhanced_decision setChallenge(const std::string& text, char* challenge,
                                              const size_t challengeSize, size_t& challengeLength)
    {
        if (text.size() > challengeSize)
        {
            challengeLength = 0;
            return XMQ_ENHANCED_SUBSYSTEM_ERROR;
        }
        if (!text.empty())
        {
            std::memcpy(challenge, text.data(), text.size());
        }
        challengeLength = text.size();
        return XMQ_ENHANCED_CONTINUE;
    }

    mutable std::mutex                m_configMutex;
    std::shared_ptr<const Config>      m_config;
    std::mutex                         m_exchangesMutex;
    std::map<std::string, Exchange>    m_exchanges;
};

} // namespace

const xmq_setting demoAuthSettings[]{
    {.name = "users", .label = "Users", .description = "One 'username:secret' per line. The secret is the SCRAM password or the HMAC-SHA256 key", .type = XMQ_SETTING_STRING, .default_value = nullptr, .choices = nullptr, .required = 0},
    {.name = "iterations", .label = "SCRAM iterations", .description = "PBKDF2-HMAC-SHA256 iteration count in the SCRAM-SHA-256 exchange (1..1000000)", .type = XMQ_SETTING_INTEGER, .default_value = "4096", .choices = nullptr, .required = 0}
};

XMQ_DEFINE_EXTENSION_DESCRIBED(DemoAuthExtension, "demo-auth", "1.0",
                               XMQ_CAP_AUTHENTICATOR | XMQ_CAP_ENHANCED_AUTHENTICATOR,
                               "Demonstration enhanced authenticator: SCRAM-SHA-256 and HMAC-SHA256 over MQTT 5 AUTH",
                               demoAuthSettings, "authentication")
