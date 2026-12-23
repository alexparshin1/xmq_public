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

#include "ServerTests_Suite.h"
#include "base/MessageProperties.h"
#include "client/MqttClient.h"
#include "common/DirectoryNames.h"
#include "common/mqtt/VariableLength.h"

#include <sptk5/cnet>
#include <openssl/x509v3.h>

using namespace sptk;
using namespace std;
using namespace xmq;

namespace {

using Key = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
using Certificate = std::unique_ptr<X509, decltype(&X509_free)>;

constexpr uint16_t EdgePort = 8890;
constexpr uint16_t InternalPort = 8891;

Key makeKey()
{
    std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> context(
        EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr), EVP_PKEY_CTX_free);
    EVP_PKEY* key = nullptr;
    if (!context || EVP_PKEY_keygen_init(context.get()) <= 0 ||
        EVP_PKEY_CTX_set_rsa_keygen_bits(context.get(), 2048) <= 0 ||
        EVP_PKEY_keygen(context.get(), &key) <= 0)
    {
        throw std::runtime_error("Cannot create test key");
    }
    return Key(key, EVP_PKEY_free);
}

std::string pem(X509* certificate)
{
    std::unique_ptr<BIO, decltype(&BIO_free)> output(BIO_new(BIO_s_mem()), BIO_free);
    if (!output || PEM_write_bio_X509(output.get(), certificate) != 1)
    {
        throw std::runtime_error("Cannot encode test certificate");
    }
    char* data = nullptr;
    const auto size = BIO_get_mem_data(output.get(), &data);
    return {data, static_cast<size_t>(size)};
}

class ListenerTlsMaterialTests : public ServerTests_Suite
{
protected:
    Key caKey = makeKey();        // CA's private key
    Key clientKey = makeKey();    // Client's private key (different from CA)
    Certificate ca {nullptr, X509_free};
    std::filesystem::path directory;
    std::filesystem::path previousCertsDirectory;

    Certificate certificate(const char* cn, const long serial, const bool authority = false,
                            const char* san = nullptr, const long expires = 3600)
    {
        Certificate result(X509_new(), X509_free);
        if (!result)
        {
            throw std::runtime_error("Cannot create test certificate");
        }
        X509_set_version(result.get(), 2);
        ASN1_INTEGER_set(X509_get_serialNumber(result.get()), serial);
        X509_gmtime_adj(X509_getm_notBefore(result.get()), -60);
        X509_gmtime_adj(X509_getm_notAfter(result.get()), expires);
        // CA certificate uses CA's public key; client certificates use client's public key
        X509_set_pubkey(result.get(), authority ? caKey.get() : clientKey.get());

        auto* name = const_cast<X509_NAME*>(X509_get_subject_name(result.get()));
        X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, (const unsigned char*) cn, -1, -1, 0);
        if (san)
        {
            X509_NAME_add_entry_by_txt(name, "SAN", MBSTRING_ASC, (const unsigned char*) san, -1, -1, 0);
        }
        X509_set_issuer_name(result.get(), authority ? X509_get_subject_name(result.get()) : X509_get_subject_name(ca.get()));

        X509V3_CTX context;
        X509V3_set_ctx(&context, authority ? result.get() : ca.get(), result.get(), nullptr, nullptr, 0);
        const auto add = [&](const int nid, const char* value)
        {
            std::unique_ptr<X509_EXTENSION, decltype(&X509_EXTENSION_free)> extension(
                X509V3_EXT_conf_nid(nullptr, &context, nid, value), X509_EXTENSION_free);
            if (!extension || X509_add_ext(result.get(), extension.get(), -1) != 1)
            {
                throw std::runtime_error("Cannot create test certificate extension");
            }
        };
        add(NID_basic_constraints, authority ? "critical,CA:TRUE" : "critical,CA:FALSE");
        add(NID_key_usage, authority ? "critical,keyCertSign,cRLSign" : "critical,digitalSignature");
        if (!authority)
        {
            add(NID_ext_key_usage, "clientAuth");
        }

        // CA certificate is self-signed with CA's private key
        // Client certificates are signed by CA's private key
        if (X509_sign(result.get(), caKey.get(), EVP_sha256()) <= 0)
        {
            throw std::runtime_error("Cannot sign test certificate");
        }
        return result;
    }

    void SetUp() override
    {
        ServerTests_Suite::SetUp();
        stopServers();

        // Create a test directory and CA.
        directory = std::filesystem::temp_directory_path() / "listener-tls-test";
        std::error_code error;
        std::filesystem::remove_all(directory, error);
        std::filesystem::create_directories(directory);

        // Override the certificates directory to point to our test directory.
        previousCertsDirectory = DirectoryNames::certsDirectory();
        DirectoryNames::setCertsDirectory(directory);

        ca = certificate("Test CA", 1, true);
        std::ofstream(directory / "ca.pem") << pem(ca.get());

        // Create two leaf certificates with different CNs (signed by CA, using client's key)
        auto edgeCert = certificate("edge", 100);
        std::ofstream(directory / "edge.crt") << pem(edgeCert.get());
        std::ofstream(directory / "edge.key") << pemPrivateKey(clientKey.get());

        auto internalCert = certificate("internal", 200);
        std::ofstream(directory / "internal.crt") << pem(internalCert.get());
        std::ofstream(directory / "internal.key") << pemPrivateKey(clientKey.get());

        // Create a global certificate with a third CN
        auto globalCert = certificate("global", 300);
        std::ofstream(directory / "global.crt") << pem(globalCert.get());
        std::ofstream(directory / "global.key") << pemPrivateKey(clientKey.get());
    }

    void TearDown() override
    {
        stopServers();
        std::error_code error;
        std::filesystem::remove_all(directory, error);
        // Give the process back the directory it had: a fixture that leaves the global path
        // pointing at a directory it just removed breaks every later test that writes a
        // self-signed certificate.
        DirectoryNames::setCertsDirectory(previousCertsDirectory);
    }

    static std::string pemPrivateKey(EVP_PKEY* privateKey)
    {
        std::unique_ptr<BIO, decltype(&BIO_free)> output(BIO_new(BIO_s_mem()), BIO_free);
        if (!output || PEM_write_bio_PrivateKey(output.get(), privateKey, nullptr, nullptr, 0, nullptr, nullptr) != 1)
        {
            throw std::runtime_error("Cannot encode private key");
        }
        char* data = nullptr;
        const auto size = BIO_get_mem_data(output.get(), &data);
        return {data, static_cast<size_t>(size)};
    }

    /// Start a broker with two MQTT+SSL listeners, each with its own TLS material.
    static SServer startTlsServer()
    {
        return createServer(EdgePort, InternalPort, 0, true, "listener-tls", "user", "secret",
                            LogPriority::Info, false, false,
                            [](Settings& settings)
                            {
                                // Configure the global ssl_keys.
                                settings.m_connections.m_ssl_keys.m_certfile =
                                    (DirectoryNames::certsDirectory() / "global.crt").string();
                                settings.m_connections.m_ssl_keys.m_keyfile =
                                    (DirectoryNames::certsDirectory() / "global.key").string();

                                // Listener[0] is edge on EdgePort.
                                settings.m_connections.m_listener[0].m_protocol = "MQTT+SSL";
                                settings.m_connections.m_listener[0].m_port = EdgePort;
                                settings.m_connections.m_listener[0].m_enable = true;
                                settings.m_connections.m_listener[0].m_certfile =
                                    (DirectoryNames::certsDirectory() / "edge.crt").string();
                                settings.m_connections.m_listener[0].m_keyfile =
                                    (DirectoryNames::certsDirectory() / "edge.key").string();

                                // Listener[1] is internal on InternalPort.
                                settings.m_connections.m_listener[1].m_protocol = "MQTT+SSL";
                                settings.m_connections.m_listener[1].m_port = InternalPort;
                                settings.m_connections.m_listener[1].m_enable = true;
                                settings.m_connections.m_listener[1].m_certfile =
                                    (DirectoryNames::certsDirectory() / "internal.crt").string();
                                settings.m_connections.m_listener[1].m_keyfile =
                                    (DirectoryNames::certsDirectory() / "internal.key").string();
                            });
    }

    /// Connect a raw SSL client and read the certificate the server presented.
    static std::string connectAndReadCertificate(const uint16_t port)
    {
        SSLSocket socket;
        socket.open(Host("localhost", port), Socket::OpenMode::CONNECT, true, 3000ms);
        const auto chain = socket.peerCertificateChainPem();
        socket.close();
        return chain;
    }
};

/// Extract the CN from a PEM certificate.
std::string extractCN(const std::string& pemCertificate)
{
    std::unique_ptr<BIO, decltype(&BIO_free)> bio(
        BIO_new_mem_buf(pemCertificate.data(), static_cast<int>(pemCertificate.size())), BIO_free);
    std::unique_ptr<X509, decltype(&X509_free)> cert(
        bio ? PEM_read_bio_X509(bio.get(), nullptr, nullptr, nullptr) : nullptr, X509_free);
    if (!cert)
    {
        return {};
    }

    auto* name = const_cast<X509_NAME*>(X509_get_subject_name(cert.get()));
    char buffer[256];
    const int length = X509_NAME_get_text_by_NID(name, NID_commonName, buffer, sizeof(buffer));
    if (length <= 0)
    {
        return {};
    }
    return {buffer, static_cast<size_t>(length)};
}

TEST_F(ListenerTlsMaterialTests, TwoListenersWithDifferentCertificates)
{
    startTlsServer();

    // Connect to the edge port and verify the CN.
    const auto edgeChain = connectAndReadCertificate(EdgePort);
    const auto edgeCN = extractCN(edgeChain);
    EXPECT_EQ(edgeCN, "edge");

    // Connect to the internal port and verify the CN.
    const auto internalChain = connectAndReadCertificate(InternalPort);
    const auto internalCN = extractCN(internalChain);
    EXPECT_EQ(internalCN, "internal");
}

TEST_F(ListenerTlsMaterialTests, ListenerWithNoFieldsUsesGlobalCertificate)
{
    // Start a broker where one listener has no TLS fields.
    const SServer server = createServer(EdgePort, InternalPort, 0, true, "listener-tls-global", "user", "secret",
                                        LogPriority::Info, false, false,
                                        [](Settings& settings)
                                        {
                                            settings.m_connections.m_ssl_keys.m_cafile =
                                                (DirectoryNames::certsDirectory() / "ca.pem").string();
                                            settings.m_connections.m_ssl_keys.m_certfile =
                                                (DirectoryNames::certsDirectory() / "global.crt").string();
                                            settings.m_connections.m_ssl_keys.m_keyfile =
                                                (DirectoryNames::certsDirectory() / "global.key").string();

                                            // Listener[0] has no TLS fields - uses global.
                                            settings.m_connections.m_listener[0].m_protocol = "MQTT+SSL";
                                            settings.m_connections.m_listener[0].m_port = EdgePort;
                                            settings.m_connections.m_listener[0].m_enable = true;

                                            // Listener[1] has its own TLS material.
                                            settings.m_connections.m_listener[1].m_protocol = "MQTT+SSL";
                                            settings.m_connections.m_listener[1].m_port = InternalPort;
                                            settings.m_connections.m_listener[1].m_enable = true;
                                            settings.m_connections.m_listener[1].m_certfile =
                                                (DirectoryNames::certsDirectory() / "internal.crt").string();
                                            settings.m_connections.m_listener[1].m_keyfile =
                                                (DirectoryNames::certsDirectory() / "internal.key").string();
                                        });

    // Connect to the port with no fields and verify it presents the global CN.
    const auto chain = connectAndReadCertificate(EdgePort);
    EXPECT_EQ(extractCN(chain), "global");
}

TEST_F(ListenerTlsMaterialTests, PolicyFieldsTakeEffectWithoutAnOwnCertificatePair)
{
    const auto validCertificate = certificate("policy-device", 500);
    std::ofstream(directory / "policy-device.crt") << pem(validCertificate.get());
    std::ofstream(directory / "policy-device.key") << pemPrivateKey(clientKey.get());
    const auto expiredCertificate = certificate("policy-expired-client", 501, false, nullptr, -60);
    std::ofstream(directory / "policy-expired-client.crt") << pem(expiredCertificate.get());
    std::ofstream(directory / "policy-expired-client.key") << pemPrivateKey(clientKey.get());

    const SServer server = createServer(
        EdgePort, InternalPort, 0, true, "listener-tls-policy-only", "user", "secret", LogPriority::Info, false, false,
        [](Settings& settings)
        {
            settings.m_connections.m_ssl_keys.m_certfile =
                (DirectoryNames::certsDirectory() / "global.crt").string();
            settings.m_connections.m_ssl_keys.m_keyfile =
                (DirectoryNames::certsDirectory() / "global.key").string();

            // The edge listener names no certificate: it presents the global one, but asks for
            // a client certificate and verifies it against its own CA.
            auto& edge = settings.m_connections.m_listener[0];
            edge.m_protocol = "MQTT+SSL";
            edge.m_port = EdgePort;
            edge.m_enable = true;
            edge.m_cafile = (DirectoryNames::certsDirectory() / "ca.pem").string();
            edge.m_verify_depth = "3";

            // The internal listener sets no TLS field: it inherits the global policy, which
            // asks for no client certificate.
            auto& internal = settings.m_connections.m_listener[1];
            internal.m_protocol = "MQTT+SSL";
            internal.m_port = InternalPort;
            internal.m_enable = true;
        });

    // A listener with only policy fields still presents the global certificate.
    EXPECT_EQ(extractCN(connectAndReadCertificate(EdgePort)), "global");

    const auto validKeys = std::make_shared<SSLKeys>(directory / "policy-device.key", directory / "policy-device.crt");
    const auto expiredKeys =
        std::make_shared<SSLKeys>(directory / "policy-expired-client.key", directory / "policy-expired-client.crt");

    client::MqttClient client;
    EXPECT_EQ(ReasonCode::Success,
              client.connect(Host("localhost", EdgePort), {"policy-valid", "user", "secret"}, {},
                             ProtocolVersion::MqttV5, {}, validKeys));
    client.disconnect();
    EXPECT_NE(ReasonCode::Success,
              client.connect(Host("localhost", EdgePort), {"policy-expired", "user", "secret"}, {},
                             ProtocolVersion::MqttV5, {}, expiredKeys))
        << "a listener's own cafile and verify_depth must take effect without its own certificate pair";
    EXPECT_EQ(ReasonCode::Success,
              client.connect(Host("localhost", InternalPort), {"policy-inherit", "user", "secret"}, {},
                             ProtocolVersion::MqttV5, {}, expiredKeys))
        << "a listener that sets no policy must inherit the global one";
    client.disconnect();
}

TEST_F(ListenerTlsMaterialTests, ListenerWithNonexistentCertificateIsNotOpened)
{
    // Start a broker where one listener names a certificate that does not exist.
    const SServer server = createServer(EdgePort, InternalPort, 0, true, "listener-tls-fail", "user", "secret",
                                        LogPriority::Info, false, false,
                                        [](Settings& settings)
                                        {
                                            settings.m_connections.m_listener[0].m_protocol = "MQTT+SSL";
                                            settings.m_connections.m_listener[0].m_port = EdgePort;
                                            settings.m_connections.m_listener[0].m_enable = true;
                                            settings.m_connections.m_listener[0].m_certfile =
                                                (DirectoryNames::certsDirectory() / "nonexistent.crt").string();
                                            settings.m_connections.m_listener[0].m_keyfile =
                                                (DirectoryNames::certsDirectory() / "nonexistent.key").string();

                                            settings.m_connections.m_listener[1].m_protocol = "MQTT+SSL";
                                            settings.m_connections.m_listener[1].m_port = InternalPort;
                                            settings.m_connections.m_listener[1].m_enable = true;
                                            settings.m_connections.m_listener[1].m_certfile =
                                                (DirectoryNames::certsDirectory() / "internal.crt").string();
                                            settings.m_connections.m_listener[1].m_keyfile =
                                                (DirectoryNames::certsDirectory() / "internal.key").string();
                                        });

    // The failed port is not open - the connect fails.
    EXPECT_THROW(
    {
        SSLSocket socket;
        socket.open(Host("localhost", EdgePort), Socket::OpenMode::CONNECT, true, 1000ms);
    }, Exception);

    // The other listener still serves.
    const auto chain = connectAndReadCertificate(InternalPort);
    EXPECT_EQ(extractCN(chain), "internal");
}

TEST_F(ListenerTlsMaterialTests, VerifyDepthIsHonouredPerListener)
{
    // Two client certificates signed by the listener's CA: one valid, one expired. The listener
    // that verifies client certificates refuses the expired one at the handshake; the listener
    // that asks for none accepts it. The only difference between the two listeners is the
    // per-listener verify_depth, so the pair of outcomes is the field taking effect.
    const auto validCertificate = certificate("verify-device", 400);
    std::ofstream(directory / "verify-device.crt") << pem(validCertificate.get());
    std::ofstream(directory / "verify-device.key") << pemPrivateKey(clientKey.get());

    const auto expiredCertificate = certificate("verify-expired-client", 401, false, nullptr, -60);
    std::ofstream(directory / "verify-expired-client.crt") << pem(expiredCertificate.get());
    std::ofstream(directory / "verify-expired-client.key") << pemPrivateKey(clientKey.get());

    const SServer server = createServer(
        EdgePort, InternalPort, 0, true, "listener-tls-verify", "user", "secret", LogPriority::Info, false, false,
        [](Settings& settings)
        {
            settings.m_connections.m_ssl_keys.m_certfile =
                (DirectoryNames::certsDirectory() / "global.crt").string();
            settings.m_connections.m_ssl_keys.m_keyfile =
                (DirectoryNames::certsDirectory() / "global.key").string();

            // The edge port verifies client certificates against the CA.
            auto& edge = settings.m_connections.m_listener[0];
            edge.m_protocol = "MQTT+SSL";
            edge.m_port = EdgePort;
            edge.m_enable = true;
            edge.m_certfile = (DirectoryNames::certsDirectory() / "edge.crt").string();
            edge.m_keyfile = (DirectoryNames::certsDirectory() / "edge.key").string();
            edge.m_cafile = (DirectoryNames::certsDirectory() / "ca.pem").string();
            edge.m_verify_depth = "3";

            // The internal port presents its own certificate and verifies nothing: it names no
            // cafile and inherits the global depth, which is zero.
            auto& internal = settings.m_connections.m_listener[1];
            internal.m_protocol = "MQTT+SSL";
            internal.m_port = InternalPort;
            internal.m_enable = true;
            internal.m_certfile = (DirectoryNames::certsDirectory() / "internal.crt").string();
            internal.m_keyfile = (DirectoryNames::certsDirectory() / "internal.key").string();
        });

    const auto validKeys = std::make_shared<SSLKeys>(directory / "verify-device.key", directory / "verify-device.crt");
    const auto expiredKeys =
        std::make_shared<SSLKeys>(directory / "verify-expired-client.key", directory / "verify-expired-client.crt");

    client::MqttClient client;
    // A valid certificate is verified and accepted on the port that verifies.
    EXPECT_EQ(ReasonCode::Success,
              client.connect(Host("localhost", EdgePort), {"tls-verify-valid", "user", "secret"}, {},
                             ProtocolVersion::MqttV5, {}, validKeys));
    client.disconnect();

    // An expired certificate is refused on that port.
    EXPECT_NE(ReasonCode::Success,
              client.connect(Host("localhost", EdgePort), {"tls-verify-expired", "user", "secret"}, {},
                             ProtocolVersion::MqttV5, {}, expiredKeys))
        << "a listener with verify_depth must verify the client certificate it is shown";

    // The same certificate is accepted where no depth is set: that port verifies nothing.
    EXPECT_EQ(ReasonCode::Success,
              client.connect(Host("localhost", InternalPort), {"tls-verify-open", "user", "secret"}, {},
                             ProtocolVersion::MqttV5, {}, expiredKeys))
        << "a listener without verify_depth must not verify a client certificate";
    client.disconnect();
}

} // namespace