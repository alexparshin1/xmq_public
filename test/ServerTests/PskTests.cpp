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

#include "test/ServerTests_Suite.h"
#include "test/ServerTests/ServerTests.h"

#include "common/DirectoryNames.h"
#include "server/Settings/ClusterStore.h"

#include <sptk5/cnet>
#include <openssl/ssl.h>

#include <fstream>

using namespace sptk;
using namespace std;
using namespace std::chrono_literals;

namespace xmq {

namespace {

/// This suite's TLS listener, clear of the standard test ports and of the suite broker's own.
constexpr uint16_t PskPort = ServerTests_Suite::TestTcpPortNumber + 7; // 1887

// 32 bytes, the usual size for a pre-shared key, in the hex the file wants.
constexpr auto PskKeyHex = "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff";
constexpr auto PskIdentity = "psk-client";

void appendString(vector<uint8_t>& payload, const string& text)
{
    payload.push_back(static_cast<uint8_t>(text.size() >> 8));
    payload.push_back(static_cast<uint8_t>(text.size() & 0xFF));
    payload.insert(payload.end(), text.begin(), text.end());
}

void appendVariableLength(vector<uint8_t>& packet, size_t value)
{
    do
    {
        auto byte = static_cast<uint8_t>(value % 128);
        value /= 128;
        if (value > 0)
        {
            byte |= 0x80;
        }
        packet.push_back(byte);
    } while (value > 0);
}

/// A minimal MQTT 5 CONNECT: a client id, and a username and password only when asked for.
vector<uint8_t> mqttConnect(const string& clientId, const string& username = "", const string& password = "")
{
    vector<uint8_t> body;
    appendString(body, "MQTT");
    body.push_back(5);

    uint8_t flags = 0x02; // Clean Start.
    if (!username.empty())
    {
        flags |= 0x80;
        if (!password.empty())
        {
            flags |= 0x40;
        }
    }
    body.push_back(flags);
    body.push_back(0x00); // Keep alive, 60 seconds.
    body.push_back(0x3C);
    body.push_back(0x00); // No CONNECT properties.

    appendString(body, clientId);
    if (!username.empty())
    {
        appendString(body, username);
        if (!password.empty())
        {
            appendString(body, password);
        }
    }

    vector<uint8_t> packet;
    packet.push_back(0x10);
    appendVariableLength(packet, body.size());
    packet.insert(packet.end(), body.begin(), body.end());
    return packet;
}

/// Reads one CONNACK and returns its reason code, or 0xFF when none arrived.
uint8_t readConnAckReasonCode(SSL* ssl)
{
    uint8_t header = 0;
    if (SSL_read(ssl, &header, 1) != 1 || header != 0x20)
    {
        return 0xFF;
    }

    size_t remaining = 0;
    size_t multiplier = 1;
    for (int i = 0; i < 4; ++i)
    {
        uint8_t byte = 0;
        if (SSL_read(ssl, &byte, 1) != 1)
        {
            return 0xFF;
        }
        remaining += (byte & 0x7F) * multiplier;
        multiplier *= 128;
        if ((byte & 0x80) == 0)
        {
            break;
        }
    }

    vector<uint8_t> payload(remaining);
    if (remaining > 0 && SSL_read(ssl, payload.data(), static_cast<int>(remaining)) < 0)
    {
        return 0xFF;
    }
    return remaining >= 2 ? payload[1] : 0xFF;
}

/// Client-side PSK callback: answers with the identity and key the test configures.
unsigned int clientPskCallback(SSL* /*ssl*/, const char* /*hint*/, char* identity, unsigned int maxIdentityLength,
                               unsigned char* psk, unsigned int maxPskLength)
{
    format_to_n(identity, maxIdentityLength, "{}", PskIdentity);
    identity[maxIdentityLength - 1] = '\0';

    const string hex(PskKeyHex);
    string       key;
    for (size_t i = 0; i < hex.size(); i += 2)
    {
        key.push_back(static_cast<char>(stoi(hex.substr(i, 2), nullptr, 16)));
    }
    if (key.size() > maxPskLength)
    {
        return 0;
    }
    memcpy(psk, key.data(), key.size());
    return static_cast<unsigned int>(key.size());
}

/// A client that speaks MQTT over a pre-shared key connection, with nothing else on the wire.
class PskClient
{
public:
    PskClient()
    {
        m_context = SSL_CTX_new(TLS_method());
        SSL_CTX_set_cipher_list(m_context, "PSK:HIGH:!aNULL:!kRSA:!SRP:!MD5:!RC4");
        // The server proves nothing with a key alone, and this test is about the client's.
        SSL_CTX_set_verify(m_context, SSL_VERIFY_NONE, nullptr);

        m_socket.open(Host("localhost", PskPort), Socket::OpenMode::CONNECT, true, 3000ms);
        m_ssl = SSL_new(m_context);
        SSL_set_psk_client_callback(m_ssl, clientPskCallback);
        SSL_set_fd(m_ssl, static_cast<int>(m_socket.fd()));
    }

    ~PskClient()
    {
        if (m_ssl)
        {
            SSL_free(m_ssl);
        }
        if (m_context)
        {
            SSL_CTX_free(m_context);
        }
    }

    PskClient(const PskClient&) = delete;
    PskClient& operator=(const PskClient&) = delete;

    /// @return true when the TLS handshake completed on the key alone.
    bool handshake()
    {
        return SSL_connect(m_ssl) == 1;
    }

    /// Sends a CONNECT and returns the reason code from the CONNACK, or 0xFF.
    uint8_t connect(const string& clientId, const string& username = "", const string& password = "")
    {
        const auto packet = mqttConnect(clientId, username, password);
        if (SSL_write(m_ssl, packet.data(), static_cast<int>(packet.size())) != static_cast<int>(packet.size()))
        {
            return 0xFF;
        }
        return readConnAckReasonCode(m_ssl);
    }

private:
    SSL_CTX* m_context {nullptr};
    SSL*     m_ssl {nullptr};
    TCPSocket m_socket;
};

} // namespace

/**
 * @brief TLS pre-shared keys, end to end.
 *
 * A client that cannot carry a certificate proves itself with a key from the broker's file. The
 * handshake is the credential: with use_identity_as_username the identity it proved becomes its
 * username, and no password is asked for; without it the connection is only encrypted and the
 * client authenticates as it always did.
 */
class PskTests : public ServerTests_Suite
{
protected:
    static filesystem::path pskFilePath()
    {
        return DirectoryNames::logsDirectory() / "xmq_test_psk.conf";
    }

    void SetUp() override
    {
        ServerTests_Suite::SetUp();
        stopServers();

        ofstream file(pskFilePath());
        file << PskIdentity << ":" << PskKeyHex << "\n";
    }

    void TearDown() override
    {
        stopServers();
        error_code error;
        filesystem::remove(pskFilePath(), error);
        Test::TearDown();
    }

    /// A broker whose keys come from the shared table rather than a file: the shape a cluster
    /// uses, where one row admits a device on every node.
    SServer startPskServerFromDatabase(const bool useIdentityAsUsername)
    {
        return createServer(TestTcpPortNumber, TestSslPortNumber, 0, true, "psk-db", "user", "secret",
                            LogPriority::Info, false, false,
                            [useIdentityAsUsername](Settings& settings)
                            {
                                settings.m_connections.m_ssl_keys.m_certfile = "";
                                settings.m_connections.m_ssl_keys.m_keyfile = "";
                                settings.m_connections.m_ssl_keys.m_psk_file = "";
                                settings.m_connections.m_ssl_keys.m_psk_source = "database";
                                settings.m_connections.m_listener[1].m_protocol = "MQTT+SSL";
                                settings.m_connections.m_listener[1].m_port = PskPort;
                                settings.m_connections.m_listener[1].m_enable = true;
                                settings.m_connections.m_listener[1].m_use_identity_as_username =
                                    useIdentityAsUsername;

                                ClusterStore store(settings.accountsPool());
                                store.createSchema();
                                ClusterStore::PskIdentity key;
                                key.m_identity = PskIdentity;
                                key.m_keyHex = PskKeyHex;
                                key.m_enabled = true;
                                store.setPskIdentity(key);
                            });
    }

    /// A broker whose TLS listener has no certificate at all: the key file is the only credential.
    SServer startPskServer(const bool useIdentityAsUsername)
    {
        const auto pskFile = pskFilePath().string();
        return createServer(TestTcpPortNumber, TestSslPortNumber, 0, true, "psk", "user", "secret",
                            LogPriority::Info, false, false,
                            [pskFile, useIdentityAsUsername](Settings& settings)
                            {
                                settings.m_connections.m_ssl_keys.m_certfile = "";
                                settings.m_connections.m_ssl_keys.m_keyfile = "";
                                settings.m_connections.m_ssl_keys.m_psk_file = pskFile;
                                settings.m_connections.m_listener[1].m_protocol = "MQTT+SSL";
                                settings.m_connections.m_listener[1].m_port = PskPort;
                                settings.m_connections.m_listener[1].m_enable = true;
                                settings.m_connections.m_listener[1].m_use_identity_as_username =
                                    useIdentityAsUsername;
                            });
    }
};

TEST_F(PskTests, IdentityBecomesTheUsername)
{
    // Anonymous connections are refused by this broker, so a CONNECT that carries no username is
    // admitted only because the identity from the key became one.
    startPskServer(true);

    PskClient client;
    ASSERT_TRUE(client.handshake()) << "the pre-shared key handshake did not complete";
    EXPECT_EQ(client.connect("psk-anonymous", ""), static_cast<uint8_t>(ReasonCode::Success));
}

TEST_F(PskTests, WithoutTheOptionTheIdentityIsNotAUsername)
{
    // The same client and the same key, on a listener that does not take the identity as a
    // username: the connection is encrypted, and the CONNECT is anonymous - which is refused.
    startPskServer(false);

    PskClient client;
    ASSERT_TRUE(client.handshake()) << "the pre-shared key handshake did not complete";
    EXPECT_EQ(client.connect("psk-anonymous", ""), static_cast<uint8_t>(ReasonCode::AuthenticationFailed));
}

TEST_F(PskTests, PasswordStillWorksWhenSupplied)
{
    // The identity is not the only credential: a PSK client may still name a user and a password,
    // and is admitted on those when the listener does not take the identity as a username.
    startPskServer(false);

    PskClient client;
    ASSERT_TRUE(client.handshake()) << "the pre-shared key handshake did not complete";
    EXPECT_EQ(client.connect("psk-account", "user", "secret"), static_cast<uint8_t>(ReasonCode::Success));
}

TEST_F(PskTests, IdentityOverridesASuppliedUsername)
{
    // With the option on, the identity is the name the broker acts on, whatever the CONNECT says:
    // the client here sends a username and a wrong password, and is admitted as the identity.
    startPskServer(true);

    PskClient client;
    ASSERT_TRUE(client.handshake()) << "the pre-shared key handshake did not complete";
    EXPECT_EQ(client.connect("psk-supplied", "user", "wrong"),
              static_cast<uint8_t>(ReasonCode::Success));
}

TEST_F(PskTests, KeysCanComeFromTheSharedTable)
{
    // The cluster shape: one row in the shared table instead of a file on each node. The client
    // and the key are the same; only where the server read them differs.
    startPskServerFromDatabase(true);

    PskClient client;
    ASSERT_TRUE(client.handshake()) << "the pre-shared key from the database was not accepted";
    EXPECT_EQ(client.connect("psk-db-anonymous", ""), static_cast<uint8_t>(ReasonCode::Success));
}

TEST_F(PskTests, ADatabaseKeyThatIsNotThereIsRefused)
{
    // The table holds one identity; a client presenting another must fail the handshake, which is
    // how "the row is missing" looks from outside - the same as in the file case.
    startPskServerFromDatabase(true);

    SSL_CTX* context = SSL_CTX_new(TLS_method());
    ASSERT_NE(nullptr, context);
    SSL_CTX_set_cipher_list(context, "PSK:HIGH:!aNULL:!kRSA:!SRP:!MD5:!RC4");

    TCPSocket socket;
    socket.open(Host("localhost", PskPort), Socket::OpenMode::CONNECT, true, 3000ms);

    SSL* ssl = SSL_new(context);
    SSL_set_fd(ssl, static_cast<int>(socket.fd()));
    SSL_set_psk_client_callback(ssl,
        [](SSL*, const char*, char* identity, unsigned int maxIdentityLength, unsigned char* psk, unsigned int maxPskLength) -> unsigned int
        {
            format_to_n(identity, maxIdentityLength, "not-in-the-table");
            identity[maxIdentityLength - 1] = '\0';
            if (maxPskLength < 1)
            {
                return 0;
            }
            psk[0] = 0x42;
            return 1;
        });

    EXPECT_NE(SSL_connect(ssl), 1) << "a device the table does not name was admitted";

    SSL_free(ssl);
    SSL_CTX_free(context);
}

TEST_F(PskTests, AnUnknownIdentityCannotCompleteTheHandshake)
{
    // The key file names one identity. A client that presents another one is refused at the TLS
    // layer, before any MQTT byte: there is no key to answer with, so the handshake fails.
    startPskServer(true);

    SSL_CTX* context = SSL_CTX_new(TLS_method());
    ASSERT_NE(nullptr, context);
    SSL_CTX_set_cipher_list(context, "PSK:HIGH:!aNULL:!kRSA:!SRP:!MD5:!RC4");

    TCPSocket socket;
    socket.open(Host("localhost", PskPort), Socket::OpenMode::CONNECT, true, 3000ms);

    SSL* ssl = SSL_new(context);
    SSL_set_fd(ssl, static_cast<int>(socket.fd()));
    SSL_set_psk_client_callback(ssl,
        [](SSL*, const char*, char* identity, unsigned int maxIdentityLength, unsigned char* psk, unsigned int maxPskLength) -> unsigned int
        {
            format_to_n(identity, maxIdentityLength, "not-in-the-file");
            identity[maxIdentityLength - 1] = '\0';
            if (maxPskLength < 1)
            {
                return 0;
            }
            psk[0] = 0x42;
            return 1;
        });

    EXPECT_NE(SSL_connect(ssl), 1) << "a client with an identity the file does not name was admitted";

    SSL_free(ssl);
    SSL_CTX_free(context);
}

} // namespace xmq
