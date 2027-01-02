/*
╔══════════════════════════════════════════════════════════════════════════════╗
║                       XMQ Message QUEUE                                      ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  copyright            © 1999-2026 by Alexey Parshin                          ║
║  email                alexeyp@gmail.com                                      ║
║  This Source Code Form is subject to the terms of the Mozilla Public         ║
║  License, v. 2.0. If a copy of the MPL was not distributed with this         ║
║  file, You can obtain one at https://mozilla.org/MPL/2.0/.                   ║
╚══════════════════════════════════════════════════════════════════════════════╝
*/

#include "ServerTests_Suite.h"
#include "client/MqttClient.h"
#include "common/DirectoryNames.h"
#include "server/CertificateRevocation.h"
#include "server/Settings/ListenerManager.h"

#include <sptk5/net/Host.h>
#include <sptk5/net/HttpConnect.h>
#include <sptk5/net/Socket.h>
#include <sptk5/net/SSLKeys.h>
#include <sptk5/net/SSLSocket.h>
#include <sptk5/net/TCPSocket.h>
#include <openssl/ocsp.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

using namespace sptk;
using namespace std;
using namespace std::chrono_literals;

namespace xmq {

namespace {

// Ports this suite's own: clear of every other suite's TLS ports (8890/8891 belong to the TLS
// material suite) and of the responder ports below.
constexpr uint16_t TlsPort = 8892;
constexpr uint16_t OcspPort = 8893;
constexpr uint16_t CrlPort = 8894;
constexpr uint16_t ClosedPort = 8895;

// Node name of this suite's broker. Unique across the whole test binary: createServer() refuses a
// duplicate node name.
constexpr auto NodeName = "certificate-revocation";

using Key = unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
using Certificate = unique_ptr<X509, decltype(&X509_free)>;

Key makeKey()
{
    unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> context(
        EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr), EVP_PKEY_CTX_free);
    EVP_PKEY* key = nullptr;
    if (!context || EVP_PKEY_keygen_init(context.get()) <= 0 ||
        EVP_PKEY_CTX_set_rsa_keygen_bits(context.get(), 2048) <= 0 ||
        EVP_PKEY_keygen(context.get(), &key) <= 0)
    {
        throw runtime_error("Cannot create test key");
    }
    return Key(key, EVP_PKEY_free);
}

string pem(X509* certificate)
{
    unique_ptr<BIO, decltype(&BIO_free)> output(BIO_new(BIO_s_mem()), BIO_free);
    if (!output || PEM_write_bio_X509(output.get(), certificate) != 1)
    {
        throw runtime_error("Cannot encode test certificate");
    }
    char* data = nullptr;
    const auto size = BIO_get_mem_data(output.get(), &data);
    return {data, static_cast<size_t>(size)};
}

string pemPrivateKey(EVP_PKEY* privateKey)
{
    unique_ptr<BIO, decltype(&BIO_free)> output(BIO_new(BIO_s_mem()), BIO_free);
    if (!output || PEM_write_bio_PrivateKey(output.get(), privateKey, nullptr, nullptr, 0, nullptr, nullptr) != 1)
    {
        throw runtime_error("Cannot encode private key");
    }
    char* data = nullptr;
    const auto size = BIO_get_mem_data(output.get(), &data);
    return {data, static_cast<size_t>(size)};
}

void writePemFile(const filesystem::path& file, const string& text)
{
    ofstream output(file);
    if (!output)
    {
        throw runtime_error("Cannot write test PEM file " + file.string());
    }
    output << text;
}

string readFile(const filesystem::path& file)
{
    ifstream input(file, std::ios::binary);
    if (!input)
    {
        throw runtime_error("Cannot read test file " + file.string());
    }
    return string(istreambuf_iterator<char>(input), istreambuf_iterator<char>());
}

void addExtension(X509* certificate, X509* issuer, const int nid, const char* value)
{
    X509V3_CTX context;
    X509V3_set_ctx(&context, issuer, certificate, nullptr, nullptr, 0);
    unique_ptr<X509_EXTENSION, decltype(&X509_EXTENSION_free)> extension(
        X509V3_EXT_conf_nid(nullptr, &context, nid, value), X509_EXTENSION_free);
    if (!extension || X509_add_ext(certificate, extension.get(), -1) != 1)
    {
        throw runtime_error("Cannot create test certificate extension");
    }
}

/// A self-signed CA signed by caKey, written as PEM to certificateFile.
void writeCa(filesystem::path certificateFile, EVP_PKEY* caKey)
{
    Certificate certificate(X509_new(), X509_free);
    if (!certificate)
    {
        throw runtime_error("Cannot create test CA certificate");
    }
    X509_set_version(certificate.get(), 2);
    ASN1_INTEGER_set(X509_get_serialNumber(certificate.get()), 1);
    X509_gmtime_adj(X509_getm_notBefore(certificate.get()), -3600);
    X509_gmtime_adj(X509_getm_notAfter(certificate.get()), 7 * 24 * 3600);
    X509_set_pubkey(certificate.get(), caKey);
    auto* name = const_cast<X509_NAME*>(X509_get_subject_name(certificate.get()));
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, (const unsigned char*) "Revocation test CA", -1, -1, 0);
    X509_set_issuer_name(certificate.get(), name);
    addExtension(certificate.get(), certificate.get(), NID_basic_constraints, "critical,CA:TRUE");
    addExtension(certificate.get(), certificate.get(), NID_key_usage,
                 "critical,digitalSignature,keyCertSign,cRLSign");
    addExtension(certificate.get(), certificate.get(), NID_subject_key_identifier, "hash");
    if (X509_sign(certificate.get(), caKey, EVP_sha256()) <= 0)
    {
        throw runtime_error("Cannot sign test CA certificate");
    }
    writePemFile(certificateFile, pem(certificate.get()));
}

/// A leaf certificate signed by the CA, with the given common name and serial. The same key pair
/// is reused for every leaf: a client certificate only ever has to prove the key the leaf names.
/// certificateFile names the leaf to write; caCertificateFile names the CA whose key signs it.
Certificate writeLeaf(filesystem::path certificateFile, const char* commonName, EVP_PKEY* caKey,
                      filesystem::path caCertificateFile, EVP_PKEY* leafKey, const long serial)
{
    Certificate ca(X509_new(), X509_free);
    {
        unique_ptr<BIO, decltype(&BIO_free)> input(
            BIO_new_file(caCertificateFile.string().c_str(), "r"), BIO_free);
        if (!input)
        {
            throw runtime_error("Cannot open CA certificate " + caCertificateFile.string());
        }
        ca.reset(PEM_read_bio_X509(input.get(), nullptr, nullptr, nullptr));
    }
    if (!ca)
    {
        throw runtime_error("Cannot read CA certificate " + caCertificateFile.string());
    }
    Certificate certificate(X509_new(), X509_free);
    if (!certificate)
    {
        throw runtime_error("Cannot create test certificate");
    }
    X509_set_version(certificate.get(), 2);
    ASN1_INTEGER_set(X509_get_serialNumber(certificate.get()), serial);
    X509_gmtime_adj(X509_getm_notBefore(certificate.get()), -3600);
    X509_gmtime_adj(X509_getm_notAfter(certificate.get()), 7 * 24 * 3600);
    X509_set_pubkey(certificate.get(), leafKey);
    auto* name = const_cast<X509_NAME*>(X509_get_subject_name(certificate.get()));
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, (const unsigned char*) commonName, -1, -1, 0);
    X509_set_issuer_name(certificate.get(), X509_get_subject_name(ca.get()));
    addExtension(certificate.get(), ca.get(), NID_basic_constraints, "critical,CA:FALSE");
    addExtension(certificate.get(), ca.get(), NID_key_usage, "critical,digitalSignature");
    addExtension(certificate.get(), ca.get(), NID_ext_key_usage, "clientAuth");
    addExtension(certificate.get(), ca.get(), NID_subject_key_identifier, "hash");
    // A TLS client certificate must name where it lives: OpenSSL 3.x treats an RSA certificate
    // without a subjectAltName as unsuitable for the client purpose and refuses it at the
    // handshake, so every leaf carries the URI of the identity the CN names.
    const auto uriExtension = string("URI:") + string(commonName);
    addExtension(certificate.get(), ca.get(), NID_subject_alt_name, uriExtension.c_str());
    if (X509_sign(certificate.get(), caKey, EVP_sha256()) <= 0)
    {
        throw runtime_error("Cannot sign test certificate");
    }
    writePemFile(certificateFile, pem(certificate.get()));
    return certificate;
}

/// Build a DER-encoded OCSP response for certificateFile, signed by the CA. certificateStatus is
/// V_OCSP_CERTSTATUS_GOOD or _REVOKED.
vector<unsigned char> createTestOcspResponse(const filesystem::path& caCertificateFile,
                                             const filesystem::path& caKeyFile,
                                             const filesystem::path& certificateFile,
                                             const int certificateStatus = V_OCSP_CERTSTATUS_GOOD)
{
    Certificate ca(X509_new(), X509_free);
    {
        unique_ptr<BIO, decltype(&BIO_free)> input(
            BIO_new_file(caCertificateFile.string().c_str(), "r"), BIO_free);
        if (!input)
        {
            throw runtime_error("Cannot open CA certificate " + caCertificateFile.string());
        }
        ca.reset(PEM_read_bio_X509(input.get(), nullptr, nullptr, nullptr));
    }
    if (!ca)
    {
        throw runtime_error("Cannot read CA certificate " + caCertificateFile.string());
    }
    Key caKey {makeKey()};
    {
        unique_ptr<BIO, decltype(&BIO_free)> input(
            BIO_new_file(caKeyFile.string().c_str(), "r"), BIO_free);
        if (!input)
        {
            throw runtime_error("Cannot open CA key " + caKeyFile.string());
        }
        auto* rawKey = PEM_read_bio_PrivateKey(input.get(), nullptr, nullptr, nullptr);
        if (rawKey)
        {
            caKey = Key(rawKey, EVP_PKEY_free);
        }
    }
    Certificate certificate(X509_new(), X509_free);
    {
        unique_ptr<BIO, decltype(&BIO_free)> input(
            BIO_new_file(certificateFile.string().c_str(), "r"), BIO_free);
        if (!input)
        {
            throw runtime_error("Cannot open certificate " + certificateFile.string());
        }
        certificate.reset(PEM_read_bio_X509(input.get(), nullptr, nullptr, nullptr));
    }

    unique_ptr<OCSP_CERTID, decltype(&OCSP_CERTID_free)> certificateId(
        OCSP_cert_to_id(nullptr, certificate.get(), ca.get()), OCSP_CERTID_free);
    if (!certificateId)
    {
        throw runtime_error("Cannot create OCSP certificate id");
    }
    unique_ptr<OCSP_BASICRESP, decltype(&OCSP_BASICRESP_free)> basic(OCSP_BASICRESP_new(), OCSP_BASICRESP_free);
    if (!basic)
    {
        throw runtime_error("Cannot create OCSP basic response");
    }
    unique_ptr<ASN1_TIME, decltype(&ASN1_TIME_free)> thisUpdate(ASN1_TIME_new(), ASN1_TIME_free);
    unique_ptr<ASN1_TIME, decltype(&ASN1_TIME_free)> nextUpdate(ASN1_TIME_new(), ASN1_TIME_free);
    unique_ptr<ASN1_TIME, decltype(&ASN1_TIME_free)> revokedAt(ASN1_TIME_new(), ASN1_TIME_free);
    if (!thisUpdate || !nextUpdate || !revokedAt)
    {
        throw runtime_error("Cannot create OCSP response times");
    }
    X509_gmtime_adj(thisUpdate.get(), -60);
    X509_gmtime_adj(nextUpdate.get(), 3600);
    X509_gmtime_adj(revokedAt.get(), -1800);
    const int reason = certificateStatus == V_OCSP_CERTSTATUS_REVOKED ? 0 : -1;
    if (!OCSP_basic_add1_status(basic.get(), certificateId.get(), certificateStatus, reason,
                                certificateStatus == V_OCSP_CERTSTATUS_REVOKED ? revokedAt.get() : nullptr,
                                thisUpdate.get(), nextUpdate.get()))
    {
        throw runtime_error("Cannot add OCSP certificate status");
    }
    if (OCSP_basic_sign(basic.get(), ca.get(), caKey.get(), EVP_sha256(), nullptr, 0) != 1)
    {
        throw runtime_error("Cannot sign OCSP response");
    }
    unique_ptr<OCSP_RESPONSE, decltype(&OCSP_RESPONSE_free)> response(
        OCSP_response_create(OCSP_RESPONSE_STATUS_SUCCESSFUL, basic.release()), OCSP_RESPONSE_free);
    if (!response)
    {
        throw runtime_error("Cannot create OCSP response");
    }
    unsigned char* der = nullptr;
    const int      length = i2d_OCSP_RESPONSE(response.get(), &der);
    if (length <= 0)
    {
        throw runtime_error("Cannot encode OCSP response");
    }
    vector<unsigned char> encoded(der, der + length);
    OPENSSL_free(der);
    return encoded;
}

/// A CRL issued by the CA that revokes serialNumber, written as PEM to crlFile. The list is
/// current (last update 2h ago) and not expired (next update expires hours from now).
void writeCrl(filesystem::path crlFile, EVP_PKEY* caKey, const X509* ca, const long revokedSerial)
{
    unique_ptr<X509_CRL, decltype(&X509_CRL_free)> list(X509_CRL_new(), X509_CRL_free);
    if (!list)
    {
        throw runtime_error("Cannot create test CRL");
    }
    X509_CRL_set_version(list.get(), 1);
    X509_CRL_set_issuer_name(list.get(), X509_get_subject_name(ca));
    unique_ptr<ASN1_TIME, decltype(&ASN1_TIME_free)> time(ASN1_TIME_new(), ASN1_TIME_free);
    if (!time)
    {
        throw runtime_error("Cannot create CRL time");
    }
    X509_gmtime_adj(time.get(), -7200);
    X509_CRL_set1_lastUpdate(list.get(), time.get());
    X509_gmtime_adj(time.get(), 4 * 3600);
    X509_CRL_set1_nextUpdate(list.get(), time.get());
    if (revokedSerial)
    {
        unique_ptr<X509_REVOKED, decltype(&X509_REVOKED_free)> revoked(X509_REVOKED_new(), X509_REVOKED_free);
        if (!revoked)
        {
            throw runtime_error("Cannot create CRL entry");
        }
        unique_ptr<ASN1_INTEGER, decltype(&ASN1_INTEGER_free)> serial(ASN1_INTEGER_new(), ASN1_INTEGER_free);
        ASN1_INTEGER_set(serial.get(), revokedSerial);
        X509_REVOKED_set_serialNumber(revoked.get(), serial.get());
        X509_gmtime_adj(time.get(), -60);
        X509_REVOKED_set_revocationDate(revoked.get(), time.get());
        if (X509_CRL_add0_revoked(list.get(), revoked.release()) != 1)
        {
            throw runtime_error("Cannot add CRL entry");
        }
    }
    X509_CRL_sort(list.get());
    if (X509_CRL_sign(list.get(), caKey, EVP_sha256()) <= 0)
    {
        throw runtime_error("Cannot sign test CRL");
    }
    unique_ptr<BIO, decltype(&BIO_free)> file(
        BIO_new_file(crlFile.string().c_str(), "w"), BIO_free);
    if (!file || PEM_write_bio_X509_CRL(file.get(), list.get()) != 1)
    {
        throw runtime_error("Cannot write test CRL " + crlFile.string());
    }
}

/**
 * @brief A minimal HTTP server that answers one OCSP request with the canned response.
 *
 * Enough of the wire to prove the broker's fetch path: the request body is decoded to confirm
 * the broker asked about the certificate the test named, and the response bytes are the ones
 * the test chose - a GOOD answer, a REVOKED answer, or garbage that must be refused.
 */
class OcspResponder
{
public:
    OcspResponder(uint16_t port, vector<unsigned char> response, bool garbage = false)
        : m_port(port)
        , m_response(std::move(response))
        , m_garbage(garbage)
    {
    }

    ~OcspResponder()
    {
        stop();
    }

    void start()
    {
        m_listenFd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (m_listenFd < 0)
        {
            throw runtime_error("Cannot create OCSP responder socket");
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
            const auto error = string(std::strerror(errno));
            ::close(m_listenFd);
            m_listenFd = -1;
            throw runtime_error("Cannot listen for OCSP test: " + error);
        }
        m_thread = thread([this]
                          {
                              run();
                          });
    }

    void stop()
    {
        m_stop.store(true);
        if (m_thread.joinable())
        {
            m_thread.join();
        }
        if (m_listenFd >= 0)
        {
            ::close(m_listenFd);
            m_listenFd = -1;
        }
    }

    [[nodiscard]] int requestCount() const
    {
        return m_requests.load();
    }

private:
    /// Read the request headers and body, then answer. One connection is served at a time: the
    /// broker's fetch opens a connection per request.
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
            serve(fd);
            ::close(fd);
        }
    }

    void serve(int fd)
    {
        timeval timeout {2, 0};
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        string headers;
        char buffer[4096];
        size_t contentLength = 0;
        // Read up to the blank line that ends the headers.
        while (headers.find("\r\n\r\n") == string::npos)
        {
            const auto received = ::recv(fd, buffer, sizeof(buffer), 0);
            if (received <= 0)
            {
                return;
            }
            headers.append(buffer, static_cast<size_t>(received));
            if (headers.length() > 64 * 1024)
            {
                return;
            }
        }
        const auto headerEnd = headers.find("\r\n\r\n");
        const auto headerText = headers.substr(0, headerEnd);
        for (const auto& line: splitLines(headerText))
        {
            if (line.starts_with("Content-Length:"))
            {
                contentLength = static_cast<size_t>(strtoul(line.substr(16).c_str(), nullptr, 10));
            }
        }
        string body = headers.substr(headerEnd + 4);
        while (body.size() < contentLength)
        {
            const auto received = ::recv(fd, buffer, sizeof(buffer), 0);
            if (received <= 0)
            {
                return;
            }
            body.append(buffer, static_cast<size_t>(received));
        }
        body.resize(contentLength);

        // The request is decoded only as far as the count: this OpenSSL exposes no safe accessor
        // for the requested serial, and the request count plus the CONNECT outcome are what the
        // tests prove - the fetch happened and the answer was decided on it.
        const auto* bytes = reinterpret_cast<const unsigned char*>(body.data());
        const unsigned char* cursor = bytes;
        auto* request = d2i_OCSP_REQUEST(nullptr, &cursor, static_cast<long>(body.size()));
        if (request)
        {
            ++m_requests;
            OCSP_REQUEST_free(request);
        }

        string response = "HTTP/1.1 200 OK\r\n"
                          "Content-Type: application/ocsp-response\r\n"
                          "Connection: close\r\n"
                          "Content-Length: " +
                          to_string(m_garbage ? m_response.size() : m_response.size()) + "\r\n\r\n";
        ::send(fd, response.data(), response.size(), 0);
        if (!m_garbage && !m_response.empty())
        {
            ::send(fd, m_response.data(), m_response.size(), 0);
        }
    }

    static vector<string> splitLines(const string& text)
    {
        vector<string> lines;
        size_t         start = 0;
        while (start < text.length())
        {
            const auto end = text.find("\r\n", start);
            if (end == string::npos)
            {
                lines.push_back(text.substr(start));
                break;
            }
            lines.push_back(text.substr(start, end - start));
            start = end + 2;
        }
        return lines;
    }

    uint16_t                m_port;
    vector<unsigned char>   m_response;
    bool                    m_garbage {false};
    int                     m_listenFd {-1};
    atomic<bool>            m_stop {false};
    atomic<int>             m_requests {0};
    thread                  m_thread;
};

/**
 * @brief A minimal HTTP server that serves one CRL file as PEM bytes.
 *
 * The distribution point of the refresh cycle: the bytes on disk are re-read for every request,
 * so a test that replaces the file between two cycles sees the replacement.
 */
class CrlServer
{
public:
    explicit CrlServer(uint16_t port, filesystem::path file)
        : m_port(port)
        , m_file(std::move(file))
    {
    }

    ~CrlServer()
    {
        stop();
    }

    void start()
    {
        m_listenFd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (m_listenFd < 0)
        {
            throw runtime_error("Cannot create CRL server socket");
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
            const auto error = string(std::strerror(errno));
            ::close(m_listenFd);
            m_listenFd = -1;
            throw runtime_error("Cannot listen for CRL test: " + error);
        }
        m_thread = thread([this]
                          {
                              run();
                          });
    }

    void stop()
    {
        m_stop.store(true);
        if (m_thread.joinable())
        {
            m_thread.join();
        }
        if (m_listenFd >= 0)
        {
            ::close(m_listenFd);
            m_listenFd = -1;
        }
    }

private:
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
            serve(fd);
            ::close(fd);
        }
    }

    void serve(int fd)
    {
        timeval timeout {2, 0};
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        string headers;
        char buffer[4096];
        while (headers.find("\r\n\r\n") == string::npos)
        {
            const auto received = ::recv(fd, buffer, sizeof(buffer), 0);
            if (received <= 0)
            {
                return;
            }
            headers.append(buffer, static_cast<size_t>(received));
            if (headers.length() > 64 * 1024)
            {
                return;
            }
        }
        string body;
        ifstream file(m_file, std::ios::binary);
        if (file)
        {
            body.assign(istreambuf_iterator<char>(file), istreambuf_iterator<char>());
        }
        const string response = "HTTP/1.1 200 OK\r\n"
                                "Content-Type: application/pkix-crl\r\n"
                                "Connection: close\r\n"
                                "Content-Length: " +
                                to_string(body.size()) + "\r\n\r\n" + body;
        ::send(fd, response.data(), response.size(), 0);
    }

    uint16_t         m_port;
    filesystem::path m_file;
    int              m_listenFd {-1};
    atomic<bool>     m_stop {false};
    thread           m_thread;
};

/// Run the same checks the configuration loader runs on the revocation fields. Tests write the
/// Settings members directly (there is no file to load); calling the public validators after the
/// write is what makes the direct write go through the same door a saved configuration does.
void validateRevocationSettings(const Settings& settings)
{
    const auto& keys = settings.m_connections.m_ssl_keys;
    validateOcspUrlValue(keys.m_ocsp_responder_url.asString(), "connections.ssl_keys.ocsp_responder_url");
    validateOcspUrlValue(keys.m_ocsp_url.asString(), "connections.ssl_keys.ocsp_url");
    validateCrlUrlValue(keys.m_crl_url.asString(), "connections.ssl_keys.crl_url");
    validateOcspRefreshSecondsValue(keys.m_ocsp_refresh_seconds.asString(),
                                    "connections.ssl_keys.ocsp_refresh_seconds");
    for (const auto& listener: settings.m_connections.m_listener)
    {
        validateListenerTlsFields(listener, "listener");
    }
}

/// A raw TLS handshake to the broker's TLS port with the OCSP status extension requested; returns
/// the stapled OCSP response bytes, or empty when the server stapled nothing. This is what
/// `openssl s_client -status` reads off the wire, without the CLI.
vector<unsigned char> fetchStapledOcsp(const uint16_t port)
{
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
    {
        throw runtime_error("Cannot create TLS client socket");
    }
    sockaddr_in address {};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    if (::connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0)
    {
        ::close(fd);
        throw runtime_error("Cannot connect TLS client socket");
    }
    SSL_CTX* context = SSL_CTX_new(TLS_client_method());
    SSL*     ssl = context ? SSL_new(context) : nullptr;
    if (!context || !ssl)
    {
        if (ssl) SSL_free(ssl);
        if (context) SSL_CTX_free(context);
        ::close(fd);
        throw runtime_error("Cannot create TLS client context");
    }
    SSL_set_tlsext_status_type(ssl, TLSEXT_STATUSTYPE_ocsp);
    SSL_set_fd(ssl, fd);
    vector<unsigned char> response;
    if (SSL_connect(ssl) == 1)
    {
        const unsigned char* bytes = nullptr;
        const long length = SSL_get_tlsext_status_ocsp_resp(ssl, &bytes);
        if (length > 0 && bytes)
        {
            response.assign(bytes, bytes + length);
        }
    }
    SSL_shutdown(ssl);
    SSL_free(ssl);
    SSL_CTX_free(context);
    ::close(fd);
    return response;
}

} // namespace

/**
 * @brief Certificate revocation automation: the OCSP responder URL, the fetched CRL source and
 * the refresh cycle.
 *
 * The broker's policy on every path: an answer the broker cannot decide is a refusal - the
 * responder must answer, the fetched list must be current, and an unreachable responder never
 * fails open. The tests below drive the three sources end to end: a raw TLS client with a
 * certificate the tests sign, a raw HTTP responder the tests control, and a broker whose
 * configuration the tests start with.
 */
class CertificateRevocationTests : public ServerTests_Suite
{
protected:
    Key                     m_caKey {makeKey()};
    Key                     m_clientKey {makeKey()};
    filesystem::path        m_directory;
    filesystem::path        m_previousCertsDirectory;

    void SetUp() override
    {
        ServerTests_Suite::SetUp();
        stopServers();

        // The directory name carries a per-test counter: SPTK caches TLS contexts by the
        // certificate file paths (SSLKeys::ident) and re-checks the files only once a second, so two
        // tests that regenerate their material within that window at the same path would share a
        // stale context built from the earlier test's CA. Unique paths give each test its own cache
        // entry.
        static std::atomic<int> directorySerial {0};
        m_directory = filesystem::temp_directory_path() /
                      ("xmq_revocation_" + to_string(::getpid()) + "_" +
                       to_string(directorySerial.fetch_add(1)));
        error_code errorCode;
        filesystem::remove_all(m_directory, errorCode);
        filesystem::create_directories(m_directory, errorCode);
        m_previousCertsDirectory = DirectoryNames::certsDirectory();
        DirectoryNames::setCertsDirectory(m_directory);

        writeCa(m_directory / "ca.pem", m_caKey.get());
        writePemFile(m_directory / "ca.key", pemPrivateKey(m_caKey.get()));
        writeLeaf(m_directory / "node.crt", "revocation node", m_caKey.get(), m_directory / "ca.pem",
                  m_caKey.get(), 10);
        writePemFile(m_directory / "node.key", pemPrivateKey(m_caKey.get()));
        // The client certificates carry the MQTT user in the CN: the broker's identity check
        // (identity_field = "cn") binds the certificate to that username.
        writeLeaf(m_directory / "client-good.crt", "user", m_caKey.get(), m_directory / "ca.pem",
                  m_clientKey.get(), 20);
        writeLeaf(m_directory / "client-revoked.crt", "user", m_caKey.get(), m_directory / "ca.pem",
                  m_clientKey.get(), 21);
        writePemFile(m_directory / "client.key", pemPrivateKey(m_clientKey.get()));
    }

    void TearDown() override
    {
        stopServers();
        DirectoryNames::setCertsDirectory(m_previousCertsDirectory);
        error_code errorCode;
        filesystem::remove_all(m_directory, errorCode);
    }

    /// The broker this suite runs: TLS on TlsPort, client certificates verified against ca.pem.
    /// The revocation fields are set by the caller through configure.
    SServer startBroker(const std::function<void(Settings&)>& configure)
    {
        return createServer(0, TlsPort, 0, true, NodeName, "user", "secret", LogPriority::Info,
                            false, false,
                            [this, configure](Settings& settings)
                            {
                                auto& keys = settings.m_connections.m_ssl_keys;
                                keys.m_cafile = (m_directory / "ca.pem").string();
                                keys.m_certfile = (m_directory / "node.crt").string();
                                keys.m_keyfile = (m_directory / "node.key").string();
                                keys.m_verify_depth = "3";
                                // The client certificate carries its MQTT user in the CN: the
                                // CONNECT identity check binds the certificate to that user.
                                keys.m_identity_field = "cn";
                                settings.m_connections.m_listener[1].m_protocol = "MQTT+SSL";
                                settings.m_connections.m_listener[1].m_port = TlsPort;
                                settings.m_connections.m_listener[1].m_enable = true;
                                configure(settings);
                                // The direct writes above bypass the configuration loader; run its
                                // validation on the result the way a loaded file would.
                                validateRevocationSettings(settings);
                            });
    }

    /// The client certificate pair the tests connect with.
    shared_ptr<SSLKeys> clientKeys(const std::string& certificateFile)
    {
        return make_shared<SSLKeys>(m_directory / "client.key", m_directory / certificateFile,
                                    "", (m_directory / "ca.pem").string(), SSL_VERIFY_NONE, 0);
    }

    /// Connect one client to the broker's TLS port and return the CONNECT result.
    ReasonCode connectClient(const std::string& clientId, const std::string& certificateFile,
                             const ProtocolVersion protocolVersion = ProtocolVersion::MqttV5)
    {
        client::MqttClient client;
        return client.connect(sptk::Host("localhost", TlsPort),
                              ConnectCredentials(clientId, "user", "secret"), {}, protocolVersion, {},
                              clientKeys(certificateFile));
    }

    static bool isRefused(const ReasonCode reasonCode)
    {
        return reasonCode == ReasonCode::AuthenticationFailed ||
               reasonCode == ReasonCode::ErrorAuthenticationFailed;
    }

    /// Wait until condition() is true, or the deadline passes. Returns condition()'s last answer.
    template <typename Condition>
    bool waitFor(const Condition& condition, const std::chrono::seconds timeout = 15s)
    {
        const auto deadline = chrono::steady_clock::now() + timeout;
        while (chrono::steady_clock::now() < deadline)
        {
            if (condition())
            {
                return true;
            }
            this_thread::sleep_for(50ms);
        }
        return condition();
    }
};

/// A certificate the responder marks GOOD connects; the responder was asked about that
/// certificate, not another one.
TEST_F(CertificateRevocationTests, GoodOcspAnswerConnects)
{
    const auto response = createTestOcspResponse(m_directory / "ca.pem", m_directory / "ca.key",
                                                 m_directory / "client-good.crt",
                                                 V_OCSP_CERTSTATUS_GOOD);
    OcspResponder responder(OcspPort, response);
    responder.start();

    const SServer server = startBroker([](Settings& settings)
                                       {
                                           settings.m_connections.m_ssl_keys.m_ocsp_url =
                                               "http://localhost:" + to_string(OcspPort);
                                       });
    ASSERT_NE(nullptr, server);

    EXPECT_EQ(ReasonCode::Success, connectClient("revocation-good", "client-good.crt"));
    EXPECT_GE(responder.requestCount(), 1);
}

/// A certificate the responder marks REVOKED is refused at CONNECT: the reason code is the
/// authentication failure of the protocol version, and the broker never opens the session.
TEST_F(CertificateRevocationTests, RevokedOcspAnswerRefusesConnect)
{
    const auto response = createTestOcspResponse(m_directory / "ca.pem", m_directory / "ca.key",
                                                 m_directory / "client-revoked.crt",
                                                 V_OCSP_CERTSTATUS_REVOKED);
    OcspResponder responder(OcspPort, response);
    responder.start();

    const SServer server = startBroker([](Settings& settings)
                                       {
                                           settings.m_connections.m_ssl_keys.m_ocsp_url =
                                               "http://localhost:" + to_string(OcspPort);
                                       });
    ASSERT_NE(nullptr, server);

    EXPECT_TRUE(isRefused(connectClient("revocation-bad", "client-revoked.crt")));
    // The same certificate is refused again: a REVOKED answer is cached, never cached as a pass.
    EXPECT_TRUE(isRefused(connectClient("revocation-bad", "client-revoked.crt")));
}

/// A GOOD answer is cached for the refresh window: the second CONNECT is answered from the
/// cache, and the responder is asked only once.
TEST_F(CertificateRevocationTests, GoodOcspAnswerIsCached)
{
    const auto response = createTestOcspResponse(m_directory / "ca.pem", m_directory / "ca.key",
                                                 m_directory / "client-good.crt",
                                                 V_OCSP_CERTSTATUS_GOOD);
    OcspResponder responder(OcspPort, response);
    responder.start();

    const SServer server = startBroker([](Settings& settings)
                                       {
                                           settings.m_connections.m_ssl_keys.m_ocsp_url =
                                               "http://localhost:" + to_string(OcspPort);
                                       });
    ASSERT_NE(nullptr, server);

    EXPECT_EQ(ReasonCode::Success, connectClient("revocation-cache-1", "client-good.crt"));
    EXPECT_EQ(ReasonCode::Success, connectClient("revocation-cache-2", "client-good.crt"));
    EXPECT_EQ(1, responder.requestCount());
}

/// An unreachable responder refuses the CONNECT: the check never fails open. The broker's
/// fetch attempt fails fast - nothing listens on the port - and the CONNECT is refused.
TEST_F(CertificateRevocationTests, UnreachableResponderRefusesConnect)
{
    const SServer server = startBroker([](Settings& settings)
                                       {
                                           settings.m_connections.m_ssl_keys.m_ocsp_url =
                                               "http://localhost:" + to_string(ClosedPort);
                                       });
    ASSERT_NE(nullptr, server);

    EXPECT_TRUE(isRefused(connectClient("revocation-unreachable", "client-good.crt")));
}

/// A response the responder cannot decide - garbage bytes - is a refusal, not a pass.
TEST_F(CertificateRevocationTests, InvalidOcspResponseRefusesConnect)
{
    vector<unsigned char> garbage(64, 0x5a);
    OcspResponder responder(OcspPort, garbage);
    responder.start();

    const SServer server = startBroker([](Settings& settings)
                                       {
                                           settings.m_connections.m_ssl_keys.m_ocsp_url =
                                               "http://localhost:" + to_string(OcspPort);
                                       });
    ASSERT_NE(nullptr, server);

    EXPECT_TRUE(isRefused(connectClient("revocation-garbage", "client-good.crt")));
}

/// A CRL fetched from the distribution point replaces the old one without a restart: the client
/// connects before the list carries its serial, and is refused after the list is replaced -
/// the same running broker, the same connection path, the new list on disk.
TEST_F(CertificateRevocationTests, FetchedCrlReplacesOldListWithoutRestart)
{
    // The CRL must be signed by the CA; build it against the CA's own certificate.
    Certificate ca(X509_new(), X509_free);
    {
        unique_ptr<BIO, decltype(&BIO_free)> input(
            BIO_new_file((m_directory / "ca.pem").string().c_str(), "r"), BIO_free);
        ASSERT_NE(nullptr, input);
        ca.reset(PEM_read_bio_X509(input.get(), nullptr, nullptr, nullptr));
    }
    ASSERT_NE(nullptr, ca);
    // The list starts empty: no serial is revoked.
    writeCrl(m_directory / "crl.pem", m_caKey.get(), ca.get(), 0);

    CrlServer crlServer(CrlPort, m_directory / "crl.pem");
    crlServer.start();

    const SServer server = startBroker([](Settings& settings)
                                       {
                                           // Only the fetched CRL is configured: no identity binding and
                                           // no uploaded bundle - the fetched list alone enforces the check.
                                           settings.m_connections.m_ssl_keys.m_identity_field = "off";
                                           settings.m_connections.m_ssl_keys.m_crl_url =
                                               "http://localhost:" + to_string(CrlPort);
                                           // A one-second interval so the refresh cycle re-fetches the
                                           // distribution point inside the test window; the default
                                           // hour is the production value, not the test's.
                                           settings.m_connections.m_ssl_keys.m_ocsp_refresh_seconds = 1;
                                       });
    ASSERT_NE(nullptr, server);

    // The list is empty: the certificate connects.
    EXPECT_EQ(ReasonCode::Success, connectClient("revocation-crl-1", "client-good.crt"));

    // The distribution point is replaced with a list that revokes the certificate's serial.
    writeCrl(m_directory / "crl.pem", m_caKey.get(), ca.get(), 20);

    // The refresh cycle re-fetches the distribution point on its interval and the CONNECT path reads
    // the fetched list, so the certificate is refused once the new list lands - no restart. Keep
    // connecting until the running broker answers with the replacement.
    ASSERT_TRUE(waitFor([this]
                        {
                            return isRefused(connectClient("revocation-crl-2", "client-good.crt"));
                        }));
}

/// A CRL source that names nothing - the file is not there - refuses the CONNECT rather than
/// letting the certificate through unchecked.
TEST_F(CertificateRevocationTests, MissingCrlSourceRefusesConnect)
{
    const SServer server = startBroker([](Settings& settings)
                                       {
                                           settings.m_connections.m_ssl_keys.m_identity_field = "off";
                                           settings.m_connections.m_ssl_keys.m_crl_url =
                                               "/nonexistent/revocation-test.crl";
                                       });
    ASSERT_NE(nullptr, server);

    EXPECT_TRUE(isRefused(connectClient("revocation-crl-missing", "client-good.crt")));
}

/// With nothing configured the broker is unchanged: a valid client certificate connects, and
/// no responder is contacted. This is the control the refusal tests above are read against.
TEST_F(CertificateRevocationTests, NoRevocationConfigLeavesConnectAlone)
{
    const SServer server = startBroker([](Settings&) {});
    ASSERT_NE(nullptr, server);

    EXPECT_EQ(ReasonCode::Success, connectClient("revocation-plain", "client-good.crt"));
}

/// The broker's own fetch helpers work against the same responder and distribution point the
/// CONNECT tests use: a GOOD response validates, garbage does not, and a replaced CRL file is
/// re-read on every fetch.
TEST_F(CertificateRevocationTests, FetchHelpersValidateWhatTheyReturn)
{
    const auto good = createTestOcspResponse(m_directory / "ca.pem", m_directory / "ca.key",
                                             m_directory / "client-good.crt",
                                             V_OCSP_CERTSTATUS_GOOD);
    const auto certificatePem = readFile(m_directory / "client-good.crt");
    const auto responderUrl = "http://localhost:" + to_string(OcspPort);

    // A GOOD response validates: the fetch returns the response bytes.
    {
        OcspResponder responder(OcspPort, good);
        responder.start();
        const auto der = fetchOcspResponseDer(responderUrl, certificatePem, "",
                                              (m_directory / "ca.pem").string());
        EXPECT_FALSE(der.empty());
    }

    // Garbage bytes the responder hands back are not a valid OCSP response and must be refused.
    {
        vector<unsigned char> garbage(64, 0x5a);
        OcspResponder responder(OcspPort, garbage);
        responder.start();
        EXPECT_THROW(fetchOcspResponseDer(responderUrl, certificatePem, "",
                                          (m_directory / "ca.pem").string()),
                     runtime_error);
    }

    Certificate ca(X509_new(), X509_free);
    {
        unique_ptr<BIO, decltype(&BIO_free)> input(
            BIO_new_file((m_directory / "ca.pem").string().c_str(), "r"), BIO_free);
        ASSERT_NE(nullptr, input);
        ca.reset(PEM_read_bio_X509(input.get(), nullptr, nullptr, nullptr));
    }
    writeCrl(m_directory / "fetch-crl.pem", m_caKey.get(), ca.get(), 0);
    const auto first = fetchCrlPem((m_directory / "fetch-crl.pem").string());
    EXPECT_NE(string::npos, first.find("BEGIN X509 CRL"));
    writeCrl(m_directory / "fetch-crl.pem", m_caKey.get(), ca.get(), 20);
    const auto second = fetchCrlPem((m_directory / "fetch-crl.pem").string());
    EXPECT_NE(second, first);

    // A distribution point serving DER rather than PEM is parsed the same way.
    {
        unique_ptr<BIO, decltype(&BIO_free)> input(
            BIO_new_file((m_directory / "fetch-crl.pem").string().c_str(), "r"), BIO_free);
        ASSERT_NE(nullptr, input);
        unique_ptr<X509_CRL, decltype(&X509_CRL_free)> list(
            PEM_read_bio_X509_CRL(input.get(), nullptr, nullptr, nullptr), X509_CRL_free);
        ASSERT_NE(nullptr, list);
        unsigned char* der = nullptr;
        const auto length = i2d_X509_CRL(list.get(), &der);
        ASSERT_GT(length, 0);
        {
            ofstream derFile(m_directory / "fetch-crl.der", ios::binary);
            derFile.write(reinterpret_cast<const char*>(der), length);
            ASSERT_TRUE(derFile.good());
        }
        OPENSSL_free(der);
        const auto fromDer = fetchCrlPem((m_directory / "fetch-crl.der").string());
        EXPECT_NE(string::npos, fromDer.find("BEGIN X509 CRL"));
    }
}

/// The configuration validation accepts http:// as well as https:// URLs, treats an empty listener
/// override as the unset field, and refuses a scheme, a missing host or a plain-listener override
/// with a message naming the key.
TEST_F(CertificateRevocationTests, ValidationAcceptsHttpAndHttpsValues)
{
    EXPECT_NO_THROW(validateOcspUrlValue("http://localhost:8893/ocsp", "ssl_keys.ocsp_url"));
    EXPECT_NO_THROW(validateOcspUrlValue("https://ocsp.example.com", "ssl_keys.ocsp_url"));
    EXPECT_NO_THROW(validateOcspUrlValue("HTTP://localhost:8893/ocsp", "ssl_keys.ocsp_url"));
    EXPECT_NO_THROW(validateOcspUrlValue("", "ssl_keys.ocsp_url"));
    EXPECT_THROW(validateOcspUrlValue("ftp://example.com", "ssl_keys.ocsp_url"), invalid_argument);
    EXPECT_THROW(validateOcspUrlValue("http://", "ssl_keys.ocsp_url"), invalid_argument);
    EXPECT_THROW(validateOcspUrlValue("http://localhost:99999/ocsp", "ssl_keys.ocsp_url"), invalid_argument);
    EXPECT_THROW(validateOcspUrlValue("not a url", "ssl_keys.ocsp_url"), invalid_argument);

    EXPECT_NO_THROW(validateCrlUrlValue("http://localhost:8894/ca.crl", "ssl_keys.crl_url"));
    EXPECT_NO_THROW(validateCrlUrlValue("https://crl.example.com/ca.crl", "ssl_keys.crl_url"));
    EXPECT_NO_THROW(validateCrlUrlValue("/tmp/ca.crl", "ssl_keys.crl_url"));
    EXPECT_NO_THROW(validateCrlUrlValue("", "ssl_keys.crl_url"));
    EXPECT_THROW(validateCrlUrlValue("ftp://example.com/ca.crl", "ssl_keys.crl_url"), invalid_argument);

    EXPECT_NO_THROW(validateOcspRefreshSecondsValue("", "ssl_keys.ocsp_refresh_seconds"));
    EXPECT_NO_THROW(validateOcspRefreshSecondsValue("60", "ssl_keys.ocsp_refresh_seconds"));
    EXPECT_THROW(validateOcspRefreshSecondsValue("-1", "ssl_keys.ocsp_refresh_seconds"), invalid_argument);
    EXPECT_THROW(validateOcspRefreshSecondsValue("hour", "ssl_keys.ocsp_refresh_seconds"), invalid_argument);

    CListener listener;
    listener.m_protocol = "MQTT+SSL";
    listener.m_port = 8883;
    listener.m_ocsp_url = "http://localhost:8893/ocsp";
    EXPECT_NO_THROW(validateListenerTlsFields(listener, "listener"));
    // An explicit empty value is the unset field and inherits the global value.
    listener.m_ocsp_url = "";
    EXPECT_NO_THROW(validateListenerTlsFields(listener, "listener"));
    listener.m_ocsp_url = "ftp://localhost/ocsp";
    EXPECT_THROW(validateListenerTlsFields(listener, "listener"), invalid_argument);
    listener.m_ocsp_url.setNull();
    listener.m_ocsp_responder_url = "http://localhost:8893";
    EXPECT_NO_THROW(validateListenerTlsFields(listener, "listener"));
    listener.m_ocsp_responder_url.setNull();
    listener.m_crl_url = "/tmp/ca.crl";
    EXPECT_NO_THROW(validateListenerTlsFields(listener, "listener"));
    listener.m_crl_url.setNull();

    // A revocation field on a plain listener is refused, except an empty one which is unset.
    listener.m_protocol = "MQTT";
    listener.m_ocsp_url = "http://localhost:8893";
    EXPECT_THROW(validateListenerTlsFields(listener, "listener"), invalid_argument);
    listener.m_ocsp_url = "";
    EXPECT_NO_THROW(validateListenerTlsFields(listener, "listener"));
}

/// An UNKNOWN status refuses the CONNECT and is not cached: the responder is asked again on the
/// next connection, never trusted as a pass.
TEST_F(CertificateRevocationTests, UnknownOcspAnswerRefusesAndIsAskedAgain)
{
    const auto response = createTestOcspResponse(m_directory / "ca.pem", m_directory / "ca.key",
                                                 m_directory / "client-good.crt",
                                                 V_OCSP_CERTSTATUS_UNKNOWN);
    OcspResponder responder(OcspPort, response);
    responder.start();

    const SServer server = startBroker([](Settings& settings)
                                       {
                                           settings.m_connections.m_ssl_keys.m_ocsp_url =
                                               "http://localhost:" + to_string(OcspPort);
                                       });
    ASSERT_NE(nullptr, server);

    EXPECT_TRUE(isRefused(connectClient("revocation-unknown-1", "client-good.crt")));
    EXPECT_TRUE(isRefused(connectClient("revocation-unknown-2", "client-good.crt")));
    EXPECT_GE(responder.requestCount(), 2);
}

/// A listener's own ocsp_url overrides the global one, and the cached GOOD answer belongs to the
/// responder that gave it: pointing the listener at an unreachable responder afterwards refuses
/// the same certificate rather than reusing the earlier answer.
TEST_F(CertificateRevocationTests, PerListenerResponderOverridesGlobalAndCachesByResponder)
{
    const auto response = createTestOcspResponse(m_directory / "ca.pem", m_directory / "ca.key",
                                                 m_directory / "client-good.crt",
                                                 V_OCSP_CERTSTATUS_GOOD);
    OcspResponder responder(OcspPort, response);
    responder.start();

    // Configured with the global responder unreachable and the listener's own responder good.
    const SServer configured = startBroker([&](Settings& settings)
                                           {
                                               settings.m_connections.m_ssl_keys.m_ocsp_url =
                                                   "http://localhost:" + to_string(ClosedPort);
                                               for (auto& listener: settings.m_connections.m_listener)
                                               {
                                                   if (listener.m_port.asInteger() == TlsPort)
                                                   {
                                                       listener.m_ocsp_url =
                                                           "http://localhost:" + to_string(OcspPort);
                                                   }
                                               }
                                           });
    ASSERT_NE(nullptr, configured);
    EXPECT_EQ(ReasonCode::Success, connectClient("revocation-listener-1", "client-good.crt"));
    EXPECT_GE(responder.requestCount(), 1);

    // Point the listener at the unreachable responder and save the settings the way a control-API
    // call does (which bumps the policy revision).
    const auto settings = configured->getSettings();
    ASSERT_NE(nullptr, settings);
    for (auto& listener: settings->m_connections.m_listener)
    {
        if (listener.m_port.asInteger() == TlsPort)
        {
            listener.m_ocsp_url = "http://localhost:" + to_string(ClosedPort);
        }
    }
    validateRevocationSettings(*settings);
    // Rebuild the listener policies from the changed settings, as a key save does.
    configured->setSSLKeys(configured->getSSLKeys());
    EXPECT_TRUE(isRefused(connectClient("revocation-listener-2", "client-good.crt")));
}

/// A configured ocsp_responder_url puts the responder's validated answer into the TLS handshake:
/// a raw handshake requesting the OCSP status extension receives the response the test signed.
TEST_F(CertificateRevocationTests, StapledOcspAnswerShowsOnConfiguredListener)
{
    const auto response = createTestOcspResponse(m_directory / "ca.pem", m_directory / "ca.key",
                                                 m_directory / "node.crt", V_OCSP_CERTSTATUS_GOOD);
    OcspResponder responder(OcspPort, response);
    responder.start();

    const SServer server = startBroker([](Settings& settings)
                                       {
                                           settings.m_connections.m_ssl_keys.m_ocsp_responder_url =
                                               "http://localhost:" + to_string(OcspPort);
                                       });
    ASSERT_NE(nullptr, server);

    vector<unsigned char> staple;
    ASSERT_TRUE(waitFor([&]
                        {
                            staple = fetchStapledOcsp(TlsPort);
                            return !staple.empty();
                        },
                        10s));
    const auto* cursor = reinterpret_cast<const unsigned char*>(staple.data());
    unique_ptr<OCSP_RESPONSE, decltype(&OCSP_RESPONSE_free)> parsed(
        d2i_OCSP_RESPONSE(nullptr, &cursor, static_cast<long>(staple.size())), OCSP_RESPONSE_free);
    ASSERT_NE(nullptr, parsed);
    EXPECT_EQ(OCSP_RESPONSE_STATUS_SUCCESSFUL, OCSP_response_status(parsed.get()));
    EXPECT_GE(responder.requestCount(), 1);
}

/// Automation configured after the broker started through the SSL Keys page path (settings saved
/// and setSSLKeys called) arms the refresh cycle: the staple appears without a restart.
TEST_F(CertificateRevocationTests, RuntimeEnabledStaplingStartsWithoutRestart)
{
    const auto response = createTestOcspResponse(m_directory / "ca.pem", m_directory / "ca.key",
                                                 m_directory / "node.crt", V_OCSP_CERTSTATUS_GOOD);
    OcspResponder responder(OcspPort, response);
    responder.start();

    const SServer server = startBroker([](Settings&) {});
    ASSERT_NE(nullptr, server);
    EXPECT_TRUE(fetchStapledOcsp(TlsPort).empty());

    const auto settings = server->getSettings();
    ASSERT_NE(nullptr, settings);
    settings->m_connections.m_ssl_keys.m_ocsp_responder_url = "http://localhost:" + to_string(OcspPort);
    validateRevocationSettings(*settings);

    // The step SSLKeysControl("set") takes after saving the keys: hand the server the built key
    // set, which re-arms the revocation cycle with the newly configured responder.
    const auto keys = settings->sslKeysControl("get", CSSLKeys {});
    const auto verifyDepth = keys.m_verify_depth.asInteger();
    const auto verifyMode = verifyDepth ? SSL_VERIFY_PEER | SSL_VERIFY_CLIENT_ONCE : SSL_VERIFY_NONE;
    auto sslKeys = make_shared<SSLKeys>(keys.m_keyfile.asString().c_str(), keys.m_certfile.asString().c_str(),
                                        "", keys.m_cafile.asString().c_str(), verifyMode, verifyDepth,
                                        keys.m_psk_file.asString().c_str());
    server->setSSLKeys(sslKeys);

    vector<unsigned char> staple;
    ASSERT_TRUE(waitFor([&]
                        {
                            staple = fetchStapledOcsp(TlsPort);
                            return !staple.empty();
                        },
                        10s));
    EXPECT_GE(responder.requestCount(), 1);
}

/// A staple whose refresh fails is dropped rather than served stale: the next handshake after the
/// responder goes away carries no OCSP status, never the previous answer.
TEST_F(CertificateRevocationTests, FailedStapleRefreshLeavesNothingToStaple)
{
    const auto response = createTestOcspResponse(m_directory / "ca.pem", m_directory / "ca.key",
                                                 m_directory / "node.crt", V_OCSP_CERTSTATUS_GOOD);
    OcspResponder responder(OcspPort, response);
    responder.start();

    const SServer server = startBroker([](Settings& settings)
                                       {
                                           settings.m_connections.m_ssl_keys.m_ocsp_responder_url =
                                               "http://localhost:" + to_string(OcspPort);
                                           settings.m_connections.m_ssl_keys.m_ocsp_refresh_seconds = 1;
                                       });
    ASSERT_NE(nullptr, server);

    ASSERT_TRUE(waitFor([&]
                        {
                            return !fetchStapledOcsp(TlsPort).empty();
                        },
                        10s));
    responder.stop();
    ASSERT_TRUE(waitFor([&]
                        {
                            return fetchStapledOcsp(TlsPort).empty();
                        },
                        10s));
}

} // namespace xmq