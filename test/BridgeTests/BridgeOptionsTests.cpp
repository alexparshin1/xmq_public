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
#include "test/TestServers.h"

#include "server/ClientSession/ClientSessionManager.h"
#include "server/Bridge/Bridge.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#ifndef _WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

using namespace std;
using namespace sptk;
using namespace std::chrono_literals;

namespace xmq {

namespace {

// Two nodes of this suite's own: the shared test configuration points several bridges at one host,
// which the bridge manager refuses to modify twice. Ports clear of every other suite.
constexpr uint16_t LocalPort = ServerTests_Suite::TestTcpPortNumber + 10;  // 1892
constexpr uint16_t RemotePort = ServerTests_Suite::TestTcpPortNumber + 11; // 1893

constexpr auto BridgeClientId = "bridge-options-probe";
constexpr auto BridgeTopic = "#";

/// A port nothing listens on: the first attempt of a bridge with more than one address must fail
/// here before it tries the next.
constexpr uint16_t ClosedPort = RemotePort + 1; // 1894
constexpr uint16_t RemoteSslPort = RemotePort + 2; // 1895
constexpr uint16_t AlpnPort = RemotePort + 3;      // 1896

#ifndef _WIN32
/**
 * @brief Write a self-signed certificate and its private key for a TLS test peer.
 *
 * @param certificateFile   Where to write the PEM certificate.
 * @param privateKeyFile    Where to write the PEM private key.
 * @param commonName        Subject common name.
 * @param serverAlternativeNames  Subject alternative names in OpenSSL config syntax.
 */
void writeSelfSignedCertificate(const filesystem::path& certificateFile,
                                const filesystem::path& privateKeyFile,
                                const string&            commonName,
                                const string&            serverAlternativeNames)
{
    using KeyPtr = unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
    unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> keyContext(
        EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr), EVP_PKEY_CTX_free);
    EVP_PKEY* rawKey = nullptr;
    if (!keyContext || EVP_PKEY_keygen_init(keyContext.get()) <= 0 ||
        EVP_PKEY_CTX_set_rsa_keygen_bits(keyContext.get(), 2048) <= 0 ||
        EVP_PKEY_keygen(keyContext.get(), &rawKey) <= 0)
    {
        throw runtime_error("Cannot create test key: " + string(ERR_error_string(ERR_get_error(), nullptr)));
    }
    KeyPtr key(rawKey, EVP_PKEY_free);

    using CertificatePtr = unique_ptr<X509, decltype(&X509_free)>;
    CertificatePtr certificate(X509_new(), X509_free);
    if (!certificate)
    {
        throw runtime_error("Cannot create test certificate");
    }
    X509_set_version(certificate.get(), 2);
    ASN1_INTEGER_set(X509_get_serialNumber(certificate.get()), 1);
    X509_gmtime_adj(X509_getm_notBefore(certificate.get()), -3600);
    X509_gmtime_adj(X509_getm_notAfter(certificate.get()), 24 * 3600);
    X509_set_pubkey(certificate.get(), key.get());

    const auto subject = X509_get_subject_name(certificate.get());
    X509_NAME_add_entry_by_txt(subject, "O", MBSTRING_ASC,
                               reinterpret_cast<const unsigned char*>("XMQ test"),
                               -1, -1, 0);
    X509_NAME_add_entry_by_txt(subject, "CN", MBSTRING_ASC,
                               reinterpret_cast<const unsigned char*>(commonName.c_str()),
                               -1, -1, 0);
    X509_set_issuer_name(certificate.get(), subject);

    X509V3_CTX context;
    X509V3_set_ctx(&context, certificate.get(), certificate.get(), nullptr, nullptr, 0);
    const auto addExtension = [&](const int nid, const char* value)
    {
        unique_ptr<X509_EXTENSION, decltype(&X509_EXTENSION_free)> extension(
            X509V3_EXT_conf_nid(nullptr, &context, nid, value), X509_EXTENSION_free);
        if (!extension || X509_add_ext(certificate.get(), extension.get(), -1) != 1)
        {
            throw runtime_error("Cannot create test certificate extension");
        }
    };
    addExtension(NID_basic_constraints, "critical,CA:FALSE");
    addExtension(NID_key_usage, "critical,digitalSignature,keyEncipherment");
    addExtension(NID_ext_key_usage, "serverAuth");
    addExtension(NID_subject_alt_name, serverAlternativeNames.c_str());

    if (X509_sign(certificate.get(), key.get(), EVP_sha256()) <= 0)
    {
        throw runtime_error("Cannot sign test certificate");
    }

    {
        unique_ptr<BIO, decltype(&BIO_free)> output(BIO_new_file(privateKeyFile.string().c_str(), "w"), BIO_free);
        if (!output || PEM_write_bio_PrivateKey(output.get(), key.get(), nullptr, nullptr, 0, nullptr, nullptr) != 1)
        {
            throw runtime_error("Cannot write test key");
        }
    }
    {
        unique_ptr<BIO, decltype(&BIO_free)> output(BIO_new_file(certificateFile.string().c_str(), "w"), BIO_free);
        if (!output || PEM_write_bio_X509(output.get(), certificate.get()) != 1)
        {
            throw runtime_error("Cannot write test certificate");
        }
    }
}

/**
 * @brief A minimal TLS listener that records the ALPN protocols a client offered.
 *
 * The bridge only offers ALPN in its ClientHello; the remote broker this test bridges to is
 * replaced by this raw OpenSSL listener so the offered protocols can be read without teaching
 * the XMQ listener anything about ALPN.
 */
class AlpnCaptureServer
{
public:
    AlpnCaptureServer(uint16_t port, string certificateFile, string privateKeyFile)
        : m_port(port)
        , m_certificateFile(std::move(certificateFile))
        , m_privateKeyFile(std::move(privateKeyFile))
    {
    }

    ~AlpnCaptureServer()
    {
        stop();
    }

    void start()
    {
        m_listenFd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (m_listenFd < 0)
        {
            throw runtime_error("Cannot create ALPN listener socket");
        }
        const int reuse = 1;
        ::setsockopt(m_listenFd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        sockaddr_in address {};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = htons(m_port);
        if (::bind(m_listenFd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 ||
            ::listen(m_listenFd, 8) != 0)
        {
            const auto error = std::string(std::strerror(errno));
            ::close(m_listenFd);
            m_listenFd = -1;
            throw runtime_error("Cannot listen for ALPN test: " + error);
        }

        m_context = SSL_CTX_new(TLS_server_method());
        if (!m_context || SSL_CTX_use_certificate_file(m_context, m_certificateFile.c_str(), SSL_FILETYPE_PEM) != 1 ||
            SSL_CTX_use_PrivateKey_file(m_context, m_privateKeyFile.c_str(), SSL_FILETYPE_PEM) != 1)
        {
            throw runtime_error("Cannot configure ALPN test TLS context");
        }
        SSL_CTX_set_alpn_select_cb(m_context, alpnSelectCallback, this);
        m_thread = thread([this]
                          {
                              run();
                          });
    }

    bool waitForOffered(const string& protocol, const chrono::milliseconds timeout)
    {
        unique_lock lock(m_mutex);
        return m_offeredCondition.wait_for(lock, timeout, [this, &protocol]
        {
            return ranges::find(m_offered, protocol) != m_offered.end();
        });
    }

    void stop()
    {
        m_stop.store(true);
        if (m_thread.joinable())
        {
            m_thread.join();
        }
        if (m_context)
        {
            SSL_CTX_free(m_context);
            m_context = nullptr;
        }
        if (m_listenFd >= 0)
        {
            ::close(m_listenFd);
            m_listenFd = -1;
        }
    }

private:
    static int alpnSelectCallback(SSL* /*ssl*/, const unsigned char** out, unsigned char* outlen,
                                  const unsigned char* input, unsigned int inputLength, void* arg)
    {
        auto& self = *static_cast<AlpnCaptureServer*>(arg);
        vector<string> offered;
        const unsigned char* selected = nullptr;
        unsigned char        selectedLength = 0;
        size_t               position = 0;
        while (position < inputLength)
        {
            const auto length = input[position++];
            if (length == 0 || position + length > inputLength)
            {
                break;
            }
            string protocol(reinterpret_cast<const char*>(input + position), length);
            if (!selected && protocol == "mqtt")
            {
                selected = input + position;
                selectedLength = length;
            }
            offered.push_back(std::move(protocol));
            position += length;
        }
        {
            const lock_guard lock(self.m_mutex);
            self.m_offered.insert(self.m_offered.end(), offered.begin(), offered.end());
            self.m_offeredCondition.notify_all();
        }
        if (selected)
        {
            *out = selected;
            *outlen = selectedLength;
            return SSL_TLSEXT_ERR_OK;
        }
        return SSL_TLSEXT_ERR_NOACK;
    }

    void run()
    {
        while (!m_stop.load())
        {
            pollfd descriptor {m_listenFd, POLLIN, 0};
            if (::poll(&descriptor, 1, 50) <= 0)
            {
                continue;
            }
            const int fd = ::accept(m_listenFd, nullptr, nullptr);
            if (fd < 0)
            {
                continue;
            }
            timeval receiveTimeout {2, 0};
            ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &receiveTimeout, sizeof(receiveTimeout));
            if (SSL* ssl = SSL_new(m_context))
            {
                SSL_set_fd(ssl, fd);
                (void) SSL_accept(ssl);
                SSL_shutdown(ssl);
                SSL_free(ssl);
            }
            ::close(fd);
        }
    }

    uint16_t                 m_port;
    string                   m_certificateFile;
    string                   m_privateKeyFile;
    int                      m_listenFd {-1};
    SSL_CTX*                 m_context {nullptr};
    atomic<bool>             m_stop {false};
    thread                   m_thread;
    mutex                    m_mutex;
    condition_variable       m_offeredCondition;
    vector<string>           m_offered;
};
#endif

} // namespace

/**
 * @brief The MQTT 5 options a bridge tells the remote, end to end.
 *
 * Both are CONNECT-time values, so the only place that can see them is the remote's own session:
 * Receive Maximum becomes the window that session is held to, and Session Expiry Interval is a
 * CONNECT property the remote keeps for the lifetime of the session.
 */
class BridgeOptionsTests : public ServerTests_Suite
{
protected:
    void SetUp() override
    {
        ServerTests_Suite::SetUp();
        stopServers();
        TestServers::flushRedis();

        m_certificateDirectory = filesystem::temp_directory_path() /
                                 ("xmq_bridge_options_" + to_string(::getpid()));
        error_code errorCode;
        filesystem::remove_all(m_certificateDirectory, errorCode);
        filesystem::create_directories(m_certificateDirectory, errorCode);

        // The remote broker, plain MQTT, nothing else.
        createServer(RemotePort, 0, 0, true, "bridge-remote", "user", "secret", LogPriority::Info, false, false);

        // The bridging node. Its own bridge, configured before it starts, so the options are in
        // the first CONNECT rather than waiting for a modify.
        createServer(LocalPort, 0, 0, true, "bridge-local", "user", "secret", LogPriority::Info, false, true,
                     [](Settings& settings)
                     {
                         CBridge bridge;
                         bridge.m_node_name = "bridge-remote";
                         bridge.m_enabled = true;
                         bridge.m_host_port = "localhost:" + to_string(RemotePort);
                         bridge.m_username = "user";
                         bridge.m_password = "secret";
                         bridge.m_client_id = BridgeClientId;
                         bridge.m_clean_session = false;
                         bridge.m_mode = "out";
                         bridge.m_receive_maximum = 7;
                         bridge.m_session_expiry_interval = 43;

                         CBridgeTopic topic;
                         topic.m_pattern = BridgeTopic;
                         topic.m_direction = "out";
                         topic.m_qos = 1;
                         bridge.m_topics.push_back(topic);

                         settings.m_bridges.push_back(bridge);
                     });
    }

    void TearDown() override
    {
        stopServers();
        error_code errorCode;
        filesystem::remove_all(m_certificateDirectory, errorCode);
        Test::TearDown();
    }

    /// The pair again, with the local bridge configured by the caller. Every test below writes
    /// only what it is about; the rest is the same bridge every earlier release could express.
    void restartWithBridge(const std::function<void(CBridge&)>& configure)
    {
        stopServers();
        TestServers::flushRedis();

        createServer(RemotePort, 0, 0, true, "bridge-remote", "user", "secret", LogPriority::Info, false, false);
        createServer(LocalPort, 0, 0, true, "bridge-local", "user", "secret", LogPriority::Info, false, true,
                     [configure](Settings& settings)
                     {
                         CBridge bridge;
                         bridge.m_node_name = "bridge-remote";
                         bridge.m_enabled = true;
                         bridge.m_host_port = "localhost:" + to_string(RemotePort);
                         bridge.m_username = "user";
                         bridge.m_password = "secret";
                         bridge.m_client_id = BridgeClientId;
                         bridge.m_clean_session = false;
                         bridge.m_mode = "out";

                         CBridgeTopic topic;
                         topic.m_pattern = BridgeTopic;
                         topic.m_direction = "out";
                         topic.m_qos = 1;
                         bridge.m_topics.push_back(topic);

                         configure(bridge);

                         settings.m_bridges.push_back(bridge);
                     });
    }

    /// The remote's session for this bridge, whatever its inflight limit - the tests below ask
    /// about the CONNECT itself rather than about one field of it.
    SClientSession waitForSession()
    {
        const auto remote = server("bridge-remote");
        EXPECT_TRUE(remote);
        if (!remote)
        {
            return {};
        }

        const auto deadline = DateTime::Now() + 15s;
        while (DateTime::Now() < deadline)
        {
            if (const auto session = remote->getClientSessionManager()->find(BridgeClientId))
            {
                return session;
            }
            this_thread::sleep_for(50ms);
        }
        return {};
    }

    SClientSession waitForRemoteSession()
    {
        const auto remote = server("bridge-remote");
        EXPECT_TRUE(remote);
        if (!remote)
        {
            return {};
        }

        const auto deadline = DateTime::Now() + 10s;
        while (DateTime::Now() < deadline)
        {
            if (const auto session = remote->getClientSessionManager()->find(BridgeClientId);
                session && session->inflightLimit() == 7)
            {
                return session;
            }
            this_thread::sleep_for(50ms);
        }
        return remote->getClientSessionManager()->find(BridgeClientId);
    }

    /// The bridge entry every option test starts from, without the per-option fields.
    static CBridge makeBridge(uint16_t port)
    {
        CBridge bridge;
        bridge.m_node_name = "bridge-remote";
        bridge.m_enabled = true;
        bridge.m_host_port = "localhost:" + to_string(port);
        bridge.m_username = "user";
        bridge.m_password = "secret";
        bridge.m_client_id = BridgeClientId;
        bridge.m_clean_session = false;
        bridge.m_mode = "out";

        CBridgeTopic topic;
        topic.m_pattern = BridgeTopic;
        topic.m_direction = "out";
        topic.m_qos = 1;
        bridge.m_topics.push_back(topic);
        return bridge;
    }

    void ensureClientCertificate()
    {
        if (!m_clientCertificate.empty())
        {
            return;
        }
        m_clientCertificate = m_certificateDirectory / "client.crt";
        m_clientPrivateKey = m_certificateDirectory / "client.key";
        writeSelfSignedCertificate(m_clientCertificate, m_clientPrivateKey, "bridge-client",
                                   "DNS:localhost,IP:127.0.0.1");
    }

    /// A remote TLS broker with the given certificate and a bridge configured by the caller.
    void startEncryptedPair(const filesystem::path& serverCertificate, const filesystem::path& serverKey,
                            const function<void(CBridge&)>& configureBridge)
    {
        ensureClientCertificate();
        stopServers();
        TestServers::flushRedis();

        createServer(RemotePort, RemoteSslPort, 0, true, "bridge-remote", "user", "secret",
                     LogPriority::Info, false, false,
                     [serverCertificate, serverKey](Settings& settings)
                     {
                         settings.m_connections.m_ssl_keys.m_certfile = serverCertificate.string();
                         settings.m_connections.m_ssl_keys.m_keyfile = serverKey.string();
                         settings.m_connections.m_ssl_keys.m_cafile = "";
                         settings.m_connections.m_ssl_keys.m_verify_depth = "0";
                     });
        createServer(LocalPort, 0, 0, true, "bridge-local", "user", "secret", LogPriority::Info, false, true,
                     [this, configureBridge](Settings& settings)
                     {
                         auto bridge = makeBridge(RemoteSslPort);
                         bridge.m_encrypted = true;
                         bridge.m_ssl_keys.m_certfile = m_clientCertificate.string();
                         bridge.m_ssl_keys.m_keyfile = m_clientPrivateKey.string();
                         configureBridge(bridge);
                         settings.m_bridges.push_back(bridge);
                     });
    }

    void expectNoBridgeSession(const chrono::milliseconds duration)
    {
        const auto remote = server("bridge-remote");
        ASSERT_TRUE(remote);
        const auto deadline = DateTime::Now() + duration;
        while (DateTime::Now() < deadline)
        {
            if (remote->getClientSessionManager()->find(BridgeClientId))
            {
                FAIL() << "the remote saw a bridge session that should have been refused";
                return;
            }
            this_thread::sleep_for(50ms);
        }
    }

    filesystem::path m_certificateDirectory;
    filesystem::path m_clientCertificate;
    filesystem::path m_clientPrivateKey;
};

TEST_F(BridgeOptionsTests, TheRemoteSeesTheConfiguredValues)
{
    const auto session = waitForRemoteSession();
    ASSERT_TRUE(session) << "the remote never saw the bridge connect";

    EXPECT_EQ(7, session->inflightLimit()) << "Receive Maximum did not reach the remote";

    int64_t expiry = 0;
    ASSERT_TRUE(session->getConnectProperties()) << "the remote kept no CONNECT properties";
    ASSERT_TRUE(session->getConnectProperties()->getProperty(Property::SessionExpiryInterval, expiry))
        << "Session Expiry Interval was not sent";
    EXPECT_EQ(43, expiry);
}

TEST_F(BridgeOptionsTests, WithoutTheOptionsNothingIsSent)
{
    // The same pair, with the bridge naming neither value: the remote must not be told an expiry
    // it was never asked for, which is what every earlier release did.
    stopServers();
    TestServers::flushRedis();

    createServer(RemotePort, 0, 0, true, "bridge-remote", "user", "secret", LogPriority::Info, false, false);
    createServer(LocalPort, 0, 0, true, "bridge-local", "user", "secret", LogPriority::Info, false, true,
                 [](Settings& settings)
                 {
                     CBridge bridge;
                     bridge.m_node_name = "bridge-remote";
                     bridge.m_enabled = true;
                     bridge.m_host_port = "localhost:" + to_string(RemotePort);
                     bridge.m_username = "user";
                     bridge.m_password = "secret";
                     bridge.m_client_id = BridgeClientId;
                     bridge.m_clean_session = false;
                     bridge.m_mode = "out";

                     CBridgeTopic topic;
                     topic.m_pattern = BridgeTopic;
                     topic.m_direction = "out";
                     topic.m_qos = 1;
                     bridge.m_topics.push_back(topic);

                     settings.m_bridges.push_back(bridge);
                 });

    const auto remote = server("bridge-remote");
    ASSERT_TRUE(remote);

    SClientSession session;
    const auto     deadline = DateTime::Now() + 10s;
    while (DateTime::Now() < deadline)
    {
        session = remote->getClientSessionManager()->find(BridgeClientId);
        if (session)
        {
            break;
        }
        this_thread::sleep_for(50ms);
    }
    ASSERT_TRUE(session) << "the remote never saw the bridge connect";

    int64_t expiry = 0;
    const auto properties = session->getConnectProperties();
    if (properties)
    {
        EXPECT_FALSE(properties->getProperty(Property::SessionExpiryInterval, expiry))
            << "a bridge that was not configured with an expiry told the remote one";
    }
}


/// A remote with several addresses: the first attempt fails on a closed port and the bridge has to
/// move to the second one by itself, which is the whole point of the address list.
TEST_F(BridgeOptionsTests, failsOverToTheNextAddress)
{
    restartWithBridge([](CBridge& bridge)
                      {
                          bridge.m_host_port = "localhost:" + to_string(ClosedPort);
                          WSString address("addresses", true);
                          address = "localhost:" + to_string(RemotePort);
                          bridge.m_addresses.push_back(address);
                      });

    // The wait for a session is what fails if the bridge sits on the closed address: nothing
    // connects the second one for it.
    ASSERT_TRUE(waitForSession()) << "the bridge never reached the second address";
}

/// protocol_version 4 is MQTT 3.1.1. The remote records what the CONNECT asked for, which is the
/// only place the choice is visible.
TEST_F(BridgeOptionsTests, speaksTheConfiguredProtocolVersion)
{
    restartWithBridge([](CBridge& bridge)
                      {
                          bridge.m_protocol_version = 4;
                      });

    const auto session = waitForSession();
    ASSERT_TRUE(session) << "the bridge never connected";
    EXPECT_EQ(ProtocolVersion::MqttV311, session->getProtocolVersion());
}

/// The keep alive is the connection's own; the maximum packet size is an MQTT 5 CONNECT property
/// the remote keeps with the session, and it is what bounds what the remote may build for the link.
TEST_F(BridgeOptionsTests, tellsTheRemoteItsKeepAliveAndMaximumPacketSize)
{
    restartWithBridge([](CBridge& bridge)
                      {
                          bridge.m_keepalive = 7;
                          bridge.m_max_packet_size = 1024;
                      });

    const auto session = waitForSession();
    ASSERT_TRUE(session) << "the bridge never connected";
    EXPECT_EQ(7, session->getKeepAliveSeconds());

    int64_t maxPacketSize = 0;
    ASSERT_TRUE(session->getConnectProperties()) << "the remote kept no CONNECT properties";
    ASSERT_TRUE(session->getConnectProperties()->getProperty(Property::MaximumPacketSize, maxPacketSize))
        << "Maximum Packet Size was not sent";
    EXPECT_EQ(1024, maxPacketSize);
}

/// restart_timeout is the whole schedule when it is set, and the built-in doubling one otherwise.
/// Checked here rather than by waiting for it: a test that sleeps for a retry schedule is a test
/// that fails on a loaded machine.
TEST_F(BridgeOptionsTests, reconnectIntervalFollowsTheConfiguredTimeout)
{
    using namespace std::chrono_literals;

    // Configured: the same wait before every attempt, and after a success.
    EXPECT_EQ(5s, Bridge::reconnectInterval(5s, 500ms, false));
    EXPECT_EQ(5s, Bridge::reconnectInterval(5s, 20s, false));
    EXPECT_EQ(5s, Bridge::reconnectInterval(5s, 500ms, true));

    // Unconfigured: half a second, doubling, capped at thirty - then half a second again after a
    // connection, so a remote that comes back is picked up promptly.
    EXPECT_EQ(1000ms, Bridge::reconnectInterval(0ms, 500ms, false));
    EXPECT_EQ(2000ms, Bridge::reconnectInterval(0ms, 1000ms, false));
    EXPECT_EQ(30s, Bridge::reconnectInterval(0ms, 20s, false));
    EXPECT_EQ(30s, Bridge::reconnectInterval(0ms, 30s, false));
    EXPECT_EQ(500ms, Bridge::reconnectInterval(0ms, 30s, true));
}

/// bridge_max_topic_alias defaults to 10 and travels as the MQTT 5 TopicAliasMaximum property.
TEST_F(BridgeOptionsTests, bridgeMaxTopicAliasDefaultsToTen)
{
    const auto session = waitForSession();
    ASSERT_TRUE(session) << "the bridge never connected";

    int64_t topicAliasMaximum = 0;
    ASSERT_TRUE(session->getConnectProperties()) << "the remote kept no CONNECT properties";
    ASSERT_TRUE(session->getConnectProperties()->getProperty(Property::TopicAliasMaximum, topicAliasMaximum))
        << "the default TopicAliasMaximum was not sent";
    EXPECT_EQ(10, topicAliasMaximum);
}

TEST_F(BridgeOptionsTests, bridgeMaxTopicAliasReachesTheRemote)
{
    restartWithBridge([](CBridge& bridge)
                      {
                          bridge.m_bridge_max_topic_alias = 33;
                      });

    const auto session = waitForSession();
    ASSERT_TRUE(session) << "the bridge never connected";

    int64_t topicAliasMaximum = 0;
    ASSERT_TRUE(session->getConnectProperties()) << "the remote kept no CONNECT properties";
    ASSERT_TRUE(session->getConnectProperties()->getProperty(Property::TopicAliasMaximum, topicAliasMaximum))
        << "TopicAliasMaximum was not sent";
    EXPECT_EQ(33, topicAliasMaximum);
}

TEST_F(BridgeOptionsTests, bridgeMaxTopicAliasZeroSendsNoProperty)
{
    restartWithBridge([](CBridge& bridge)
                      {
                          bridge.m_bridge_max_topic_alias = 0;
                      });

    const auto session = waitForSession();
    ASSERT_TRUE(session) << "the bridge never connected";

    int64_t topicAliasMaximum = 0;
    const auto properties = session->getConnectProperties();
    if (properties)
    {
        EXPECT_FALSE(properties->getProperty(Property::TopicAliasMaximum, topicAliasMaximum))
            << "TopicAliasMaximum was sent for a bridge that disabled aliases";
    }
}

TEST_F(BridgeOptionsTests, bridgeOutgoingRetainFalseClearsTheRetainBit)
{
    restartWithBridge([](CBridge& bridge)
                      {
                          bridge.m_bridge_outgoing_retain = false;
                      });
    ASSERT_TRUE(waitForSession()) << "the bridge never connected";

    auto remoteSubscriber = make_shared<client::MqttClient>(logEngine());
    ConnectCredentials remoteCredentials{"bridge-retain-observer", "user", "secret"};
    ASSERT_EQ(ReasonCode::Success,
              remoteSubscriber->connect(Host("localhost", RemotePort), remoteCredentials,
                                        {.m_cleanSession = true}, ProtocolVersion::MqttV5));
    const string topicName = "bridge-outgoing-retain/" + to_string(::getpid());
    auto options = SubscriptionOptions(Qos::Qos1);
    options.setRetainAsPublished(true);
    remoteSubscriber->subscribe(Destination(client::MqttClient::getTopic(topicName), options));
    ASSERT_TRUE(remoteSubscriber->waitForSubscribeAck(5s));

    Semaphore received;
    bool      receivedRetain = false;
    remoteSubscriber->onMessage(
        [&](const SPublishMessage& message)
        {
            if (string(message->destination()->fullName()) == topicName)
            {
                receivedRetain = message->isRetain();
                received.post();
            }
        });

    auto localPublisher = make_shared<client::MqttClient>(logEngine());
    ConnectCredentials localCredentials{"bridge-retain-sender", "user", "secret"};
    ASSERT_EQ(ReasonCode::Success,
              localPublisher->connect(Host("localhost", LocalPort), localCredentials,
                                      {.m_cleanSession = true}, ProtocolVersion::MqttV5));

    bool receivedInTime = false;
    for (int attempt = 0; attempt < 50 && !receivedInTime; ++attempt)
    {
        localPublisher->publish(client::MqttClient::getTopic(topicName),
                                Buffer("retained " + to_string(attempt)), Qos::Qos1, {}, true);
        receivedInTime = received.wait_for(200ms);
    }
    ASSERT_TRUE(receivedInTime) << "the retained message did not cross the bridge";
    EXPECT_FALSE(receivedRetain) << "bridge_outgoing_retain=false kept the retain bit";
}

TEST_F(BridgeOptionsTests, bridgeOutgoingRetainDefaultsToTrue)
{
    restartWithBridge([](CBridge&)
                      {
                      });
    ASSERT_TRUE(waitForSession()) << "the bridge never connected";

    auto remoteSubscriber = make_shared<client::MqttClient>(logEngine());
    ConnectCredentials remoteCredentials{"bridge-retain-observer", "user", "secret"};
    ASSERT_EQ(ReasonCode::Success,
              remoteSubscriber->connect(Host("localhost", RemotePort), remoteCredentials,
                                        {.m_cleanSession = true}, ProtocolVersion::MqttV5));
    const string topicName = "bridge-outgoing-retain-default/" + to_string(::getpid());
    auto options = SubscriptionOptions(Qos::Qos1);
    options.setRetainAsPublished(true);
    remoteSubscriber->subscribe(Destination(client::MqttClient::getTopic(topicName), options));
    ASSERT_TRUE(remoteSubscriber->waitForSubscribeAck(5s));

    Semaphore received;
    bool      receivedRetain = false;
    remoteSubscriber->onMessage(
        [&](const SPublishMessage& message)
        {
            if (string(message->destination()->fullName()) == topicName)
            {
                receivedRetain = message->isRetain();
                received.post();
            }
        });

    auto localPublisher = make_shared<client::MqttClient>(logEngine());
    ConnectCredentials localCredentials{"bridge-retain-sender", "user", "secret"};
    ASSERT_EQ(ReasonCode::Success,
              localPublisher->connect(Host("localhost", LocalPort), localCredentials,
                                      {.m_cleanSession = true}, ProtocolVersion::MqttV5));

    bool receivedInTime = false;
    for (int attempt = 0; attempt < 50 && !receivedInTime; ++attempt)
    {
        localPublisher->publish(client::MqttClient::getTopic(topicName),
                                Buffer("retained " + to_string(attempt)), Qos::Qos1, {}, true);
        receivedInTime = received.wait_for(200ms);
    }
    ASSERT_TRUE(receivedInTime) << "the retained message did not cross the bridge";
    EXPECT_TRUE(receivedRetain) << "the default outgoing retain behaviour dropped the retain bit";
}

/// bridge_insecure=false is the default: a certificate for another host must be refused.
TEST_F(BridgeOptionsTests, bridgeInsecureFalseRefusesMismatchedHostName)
{
#ifndef _WIN32
    ensureClientCertificate();
    const auto serverCertificate = m_certificateDirectory / "wrong-host.crt";
    const auto serverKey = m_certificateDirectory / "wrong-host.key";
    writeSelfSignedCertificate(serverCertificate, serverKey, "wrong.example.test",
                               "DNS:wrong.example.test");
    startEncryptedPair(serverCertificate, serverKey,
                       [serverCertificate](CBridge& bridge)
                       {
                           bridge.m_ssl_keys.m_cafile = serverCertificate.string();
                           bridge.m_ssl_keys.m_verify_depth = "1";
                       });
    expectNoBridgeSession(1500ms);
#endif
}

/// bridge_insecure=true disables the host name check while still trusting the configured CA.
TEST_F(BridgeOptionsTests, bridgeInsecureTrueAllowsMismatchedHostName)
{
#ifndef _WIN32
    ensureClientCertificate();
    const auto serverCertificate = m_certificateDirectory / "wrong-host.crt";
    const auto serverKey = m_certificateDirectory / "wrong-host.key";
    writeSelfSignedCertificate(serverCertificate, serverKey, "wrong.example.test",
                               "DNS:wrong.example.test");
    startEncryptedPair(serverCertificate, serverKey,
                       [serverCertificate](CBridge& bridge)
                       {
                           bridge.m_ssl_keys.m_cafile = serverCertificate.string();
                           bridge.m_ssl_keys.m_verify_depth = "1";
                           bridge.m_bridge_insecure = true;
                       });
    ASSERT_TRUE(waitForSession()) << "bridge_insecure=true did not allow the mismatched certificate";
#endif
}

/// bridge_require_ocsp asks for a stapled response and refuses a peer that sends none.
TEST_F(BridgeOptionsTests, bridgeRequireOcspRefusesPeerWithoutStapledResponse)
{
#ifndef _WIN32
    ensureClientCertificate();
    const auto serverCertificate = m_certificateDirectory / "localhost.crt";
    const auto serverKey = m_certificateDirectory / "localhost.key";
    writeSelfSignedCertificate(serverCertificate, serverKey, "localhost",
                               "DNS:localhost,IP:127.0.0.1");
    startEncryptedPair(serverCertificate, serverKey,
                       [serverCertificate](CBridge& bridge)
                       {
                           bridge.m_ssl_keys.m_cafile = serverCertificate.string();
                           bridge.m_ssl_keys.m_verify_depth = "1";
                           bridge.m_bridge_require_ocsp = true;
                       });
    expectNoBridgeSession(1500ms);
#endif
}

/// bridge_alpn is offered as one length-prefixed protocol in the ClientHello.
TEST_F(BridgeOptionsTests, bridgeAlpnIsOfferedInTlsHandshake)
{
#ifndef _WIN32
    ensureClientCertificate();
    const auto serverCertificate = m_certificateDirectory / "alpn.crt";
    const auto serverKey = m_certificateDirectory / "alpn.key";
    writeSelfSignedCertificate(serverCertificate, serverKey, "localhost",
                               "DNS:localhost,IP:127.0.0.1");

    AlpnCaptureServer alpnServer(AlpnPort, serverCertificate.string(), serverKey.string());
    alpnServer.start();

    stopServers();
    TestServers::flushRedis();
    createServer(LocalPort, 0, 0, true, "bridge-local", "user", "secret", LogPriority::Info, false, true,
                 [this, serverCertificate](Settings& settings)
                 {
                     auto bridge = makeBridge(AlpnPort);
                     bridge.m_encrypted = true;
                     bridge.m_ssl_keys.m_certfile = m_clientCertificate.string();
                     bridge.m_ssl_keys.m_keyfile = m_clientPrivateKey.string();
                     bridge.m_ssl_keys.m_cafile = serverCertificate.string();
                     bridge.m_ssl_keys.m_verify_depth = "1";
                     bridge.m_bridge_alpn = "mqtt";
                     settings.m_bridges.push_back(bridge);
                 });

    ASSERT_TRUE(alpnServer.waitForOffered("mqtt", 10s)) << "the bridge did not offer the configured ALPN protocol";
    alpnServer.stop();
#endif
}

/// bridge_tcp_keepalive sets SO_KEEPALIVE and a 30 s idle/interval on the bridge socket.
TEST_F(BridgeOptionsTests, bridgeTcpKeepAliveIsSetOnTheConnectedSocket)
{
#ifndef _WIN32
    stopServers();
    TestServers::flushRedis();
    createServer(RemotePort, 0, 0, true, "bridge-remote", "user", "secret", LogPriority::Info, false, false);
    createServer(LocalPort, 0, 0, true, "bridge-local", "user", "secret", LogPriority::Info, false, false);

    auto config = makeBridge(RemotePort);
    config.m_enabled = true;
    config.m_bridge_tcp_keepalive = 30;
    auto bridge = make_shared<Bridge>(server("bridge-local").get(), config);
    bridge->start();
    const auto deadline = DateTime::Now() + 10s;
    while (!bridge->isConnected() && DateTime::Now() < deadline)
    {
        this_thread::sleep_for(50ms);
    }
    ASSERT_TRUE(bridge->isConnected()) << "the bridge never connected";
    const auto socket = bridge->getSocket();
    ASSERT_TRUE(socket) << "the bridge has no connected socket";

    int keepAlive = 0;
    socket->getOption(SOL_SOCKET, SO_KEEPALIVE, keepAlive);
    EXPECT_EQ(1, keepAlive) << "SO_KEEPALIVE is not set on the bridge socket";
#ifdef TCP_KEEPIDLE
    int keepIdle = 0;
    socket->getOption(IPPROTO_TCP, TCP_KEEPIDLE, keepIdle);
    EXPECT_EQ(30, keepIdle) << "TCP_KEEPIDLE does not carry bridge_tcp_keepalive";
#endif
#ifdef TCP_KEEPINTVL
    int keepInterval = 0;
    socket->getOption(IPPROTO_TCP, TCP_KEEPINTVL, keepInterval);
    EXPECT_EQ(30, keepInterval) << "TCP_KEEPINTVL does not carry bridge_tcp_keepalive";
#endif
    bridge->stop();
#endif
}

/// bridge_tcp_user_timeout sets TCP_USER_TIMEOUT on the bridge socket, in milliseconds.
TEST_F(BridgeOptionsTests, bridgeTcpUserTimeoutIsSetOnTheConnectedSocket)
{
#ifndef _WIN32
    stopServers();
    TestServers::flushRedis();
    createServer(RemotePort, 0, 0, true, "bridge-remote", "user", "secret", LogPriority::Info, false, false);
    createServer(LocalPort, 0, 0, true, "bridge-local", "user", "secret", LogPriority::Info, false, false);

    auto config = makeBridge(RemotePort);
    config.m_enabled = true;
    config.m_bridge_tcp_user_timeout = 45000;
    auto bridge = make_shared<Bridge>(server("bridge-local").get(), config);
    bridge->start();
    const auto deadline = DateTime::Now() + 10s;
    while (!bridge->isConnected() && DateTime::Now() < deadline)
    {
        this_thread::sleep_for(50ms);
    }
    ASSERT_TRUE(bridge->isConnected()) << "the bridge never connected";
    const auto socket = bridge->getSocket();
    ASSERT_TRUE(socket) << "the bridge has no connected socket";

#ifdef TCP_USER_TIMEOUT
    int userTimeout = 0;
    socket->getOption(IPPROTO_TCP, TCP_USER_TIMEOUT, userTimeout);
    EXPECT_EQ(45000, userTimeout) << "TCP_USER_TIMEOUT does not carry bridge_tcp_user_timeout";
#endif
    bridge->stop();
#endif
}

} // namespace xmq
