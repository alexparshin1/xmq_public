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

// The jwt recheck lifecycle, end to end against a live broker: a token that stops verifying is
// disconnected with its last will published, and the next CONNECT is refused.
//
// The jwt fixture is built from the same source the broker ships. The token is minted here with
// the same HS256 scheme the extension verifies, so the browser path under test is the real one.

#include "client/MqttClient.h"
#include "test/ServerTests_Suite.h"
#include "test/SubscribeAndWait.h"

#include <gtest/gtest.h>
#include <sptk5/cnet>
#include <openssl/evp.h>

#include <chrono>
#include <fstream>
#include <memory>
#include <openssl/hmac.h>
#include <string>

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {

constexpr char base64Alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

std::string base64UrlEncode(const std::string& bytes)
{
    std::string encoded;
    for (size_t i = 0; i < bytes.size(); i += 3)
    {
        const auto b0 = static_cast<uint8_t>(bytes[i]);
        const auto b1 = i + 1 < bytes.size() ? static_cast<uint8_t>(bytes[i + 1]) : 0;
        const auto b2 = i + 2 < bytes.size() ? static_cast<uint8_t>(bytes[i + 2]) : 0;
        const auto buffer = (b0 << 16) | (b1 << 8) | b2;
        encoded.push_back(base64Alphabet[(buffer >> 18) & 63]);
        encoded.push_back(base64Alphabet[(buffer >> 12) & 63]);
        if (i + 1 < bytes.size())
            encoded.push_back(base64Alphabet[(buffer >> 6) & 63]);
        if (i + 2 < bytes.size())
            encoded.push_back(base64Alphabet[buffer & 63]);
    }
    return encoded;
}

/// A token expiring `secondsFromNow` seconds from now: valid at CONNECT, expired by the recheck.
std::string makeToken(const std::string& secret, const std::string& username, int secondsFromNow)
{
    const auto now = std::time(nullptr);
    const auto claims = std::string("{\"iss\":\"https://idp.example.org/realms/xmq\",\"aud\":\"xmq\",") +
                        "\"preferred_username\":\"" + username + "\",\"groups\":[\"Default\"],\"exp\":" +
                        std::to_string(now + secondsFromNow) + "}";
    const auto header = R"({"alg":"HS256","typ":"JWT"})";

    const auto signingInput = base64UrlEncode(header) + "." + base64UrlEncode(claims);

    unsigned int signatureLength = 0;
    unsigned char signature[EVP_MAX_MD_SIZE];
    HMAC(EVP_sha256(), secret.data(), static_cast<int>(secret.size()),
         reinterpret_cast<const unsigned char*>(signingInput.data()), signingInput.size(),
         signature, &signatureLength);
    return signingInput + "." + base64UrlEncode(std::string(reinterpret_cast<const char*>(signature), signatureLength));
}

/// Writes the jwt fragment beside the configured node. Required by the suite's authenticator hook.
void writeJwtFragments(const filesystem::path& fragmentsDirectory)
{
#ifdef XMQ_TEST_JWT_LIBRARY
    // The suite's default user-database fragment is not needed here and would refuse every
    // jwt client (it has no rows for them).
    std::error_code ignored;
    filesystem::remove(fragmentsDirectory / "50-user-database.conf", ignored);

    const auto library = filesystem::path(XMQ_TEST_JWT_LIBRARY).generic_string();
    ofstream file(fragmentsDirectory / "80-jwt.conf");
    file << R"({"extensions":[{"name":"jwt","library":")" << library
         << R"(","enabled":true,"required":false,"settings":{"algorithm":"HS256","secret":"test-secret","issuer":"https://idp.example.org/realms/xmq","audience":"xmq","recheck_seconds":"1","clock_skew_seconds":"0"}}]})";
#endif
}

} // namespace

class XMQ_RecheckTest : public ServerTests_Suite
{
protected:
    void SetUp() override
    {
        ServerTests_Suite::SetUp();
        setExtraExtensionFragments(writeJwtFragments);
        stopServers();
        createServer(TestTcpPortNumber, TestSslPortNumber, 0, true, "recheck", "user", "secret");
        clearExtraExtensionFragments();
    }

    void TearDown() override
    {
        stopServers();
        ServerTests_Suite::TearDown();
    }
};

#ifdef XMQ_TEST_JWT_LIBRARY
TEST_F(XMQ_RecheckTest, ExpiredToken_DisconnectsClientWithWillAndRefusalNextConnect)
{
    const Host serverHost("localhost", TestTcpPortNumber);
    // ACL rules for the Default group: the jwt identity is native, so publishes and subscriptions
    // go through the database rules, and the will is judged against them too.
    const auto broker = ServerTests_Suite::server("recheck");
    ASSERT_TRUE(broker);
    const auto store = broker->getSettings()->userManager().store();
    ASSERT_TRUE(store);
    store->replaceAclRules({
        {.m_groupName = "Default", .m_action = "publish", .m_filter = "recheck/#", .m_source = "manual", .m_pattern = true},
        {.m_groupName = "Default", .m_action = "subscribe", .m_filter = "recheck/#", .m_source = "manual", .m_pattern = true}
    });
    broker->reloadAclRules();

    auto logger = debugLog(false);

    sptk::Semaphore willNotification;
    const auto notificationClient = make_shared<client::MqttClient>(logEngine());
    notificationClient->onMessage(
        [&logger, &willNotification](const SPublishMessage& message)
        {
            if (string(message->payload()) == "token-expired")
            {
                willNotification.post();
            }
        });
    const auto watchToken = makeToken("test-secret", "watcher", 3600);
    const ConnectCredentials watchCredentials {"will-watch", "jwt/watcher", watchToken};
    auto rc = notificationClient->connect(serverHost, watchCredentials, {.m_cleanSession = true}, ProtocolVersion::MqttV5);
    ASSERT_EQ(ReasonCode::Success, rc);
    const Destination destination(client::MqttClient::getTopic("recheck/will"));
    ASSERT_TRUE(xmq::test::subscribeAndWait(notificationClient, destination));

    constexpr int secondsUntilExpiry = 2;
    const auto token = makeToken("test-secret", "alice", secondsUntilExpiry);

    client::MqttClient client(logEngine());
    client::ConnectParameters connectParameters {.m_cleanSession = true};
    connectParameters.m_lastWillInfo = std::make_shared<LastWillInfo>("recheck/will", "token-expired", false);
    rc = client.connect(serverHost, ConnectCredentials("recheck-client", "jwt/alice", token),
                        connectParameters, ProtocolVersion::MqttV5);
    EXPECT_EQ(ReasonCode::Success, rc) << "the broker refused to connect a token that was valid at CONNECT";

    // The token expires after a couple of seconds; the periodic recheck notices and disconnects
    // the client. The will goes to the last subscriber.
    const auto deadline = chrono::steady_clock::now() + 15s;
    while (client.isConnected() && chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(100ms);
    }
    EXPECT_FALSE(client.isConnected()) << "the expired token never disconnected the client";

    EXPECT_TRUE(willNotification.wait_for(5s)) << "the last will was not published when the token expired";

    auto rc2 = client::MqttClient(logEngine()).connect(
        serverHost, ConnectCredentials("recheck-client", "jwt/alice", token),
        {.m_cleanSession = true}, ProtocolVersion::MqttV5);
    EXPECT_NE(ReasonCode::Success, rc2) << "the next CONNECT with the same token was admitted";

    notificationClient->disconnect();
    client.disconnect();
}
#endif
