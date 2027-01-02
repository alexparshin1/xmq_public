#include "CertificateRevocation.h"

#include <openssl/asn1.h>
#include <openssl/err.h>
#include <openssl/ocsp.h>
#include <openssl/pem.h>
#include <openssl/sha.h>
#include <openssl/x509v3.h>

#include <array>
#include <chrono>
#include <cstdio>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <unordered_map>

#include "sptk5/net/HttpConnect.h"
#include "sptk5/net/Socket.h"
#include "sptk5/net/SSLSocket.h"
#include "sptk5/net/URL.h"

namespace xmq {
namespace {

/// The response timeout for one fetch, and the ceiling for the response body. OCSP responses
/// and CRLs are small; a responder that answers slower than this or sends more than this is a
/// failure, not a slow path - the fetch cycle retries it on the next tick.
constexpr std::chrono::milliseconds fetchTimeout {10000};
constexpr size_t maxResponseBytes {4 * 1024 * 1024};

/// One-line OpenSSL diagnostic, or the empty string when the queue holds nothing.
std::string opensslError()
{
    std::array<char, 256> message {};
    if (const auto error = ERR_get_error(); error != 0)
    {
        ERR_error_string_n(error, message.data(), message.size());
        return message.data();
    }
    return {};
}

/// Append the OpenSSL error text when the queue holds one.
void appendOpensslError(std::string& message)
{
    if (const auto detail = opensslError(); !detail.empty())
    {
        message += "; " + detail;
    }
}

/// The URL scheme in lower case: sptk::URL preserves the case the input had, while the scheme is
/// case-insensitive and the loader accepts any case.
std::string urlProtocol(const sptk::URL& url)
{
    return sptk::String(url.protocol().c_str()).toLowerCase().c_str();
}

/// Read every PEM certificate in the buffer into a stack. The leaf is read first and returned.
std::unique_ptr<STACK_OF(X509), void (*)(STACK_OF(X509)*)> parseChainPem(const std::string& pem,
                                                                            X509** leafOut)
{
    const auto freeChain = [](STACK_OF(X509)* stack) { sk_X509_pop_free(stack, X509_free); };
    std::unique_ptr<BIO, decltype(&BIO_free)> bio(
        BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size())), BIO_free);
    if (!bio)
    {
        throw std::runtime_error("certificate chain: cannot allocate the PEM reader");
    }
    std::unique_ptr<STACK_OF(X509), decltype(freeChain)> chain(sk_X509_new_null(), freeChain);
    if (!chain)
    {
        throw std::runtime_error("certificate chain: cannot allocate the chain stack");
    }
    *leafOut = PEM_read_bio_X509(bio.get(), nullptr, nullptr, nullptr);
    if (!*leafOut)
    {
        throw std::runtime_error("certificate chain: no PEM certificate in the chain");
    }
    if (sk_X509_push(chain.get(), *leafOut) == 0)
    {
        X509_free(*leafOut);
        *leafOut = nullptr;
        throw std::runtime_error("certificate chain: cannot store the leaf certificate");
    }
    while (auto certificate = PEM_read_bio_X509(bio.get(), nullptr, nullptr, nullptr))
    {
        if (sk_X509_push(chain.get(), certificate) == 0)
        {
            X509_free(certificate);
            throw std::runtime_error("certificate chain: cannot store the chain certificate");
        }
    }
    return chain;
}

/// Load the CA file into a fresh store. Returns false when the file holds no certificate.
bool loadCaStore(const std::string& caFile, X509_STORE** storeOut)
{
    *storeOut = X509_STORE_new();
    if (!*storeOut)
    {
        throw std::runtime_error("CA store: cannot allocate the store");
    }
    if (X509_STORE_load_locations(*storeOut, caFile.c_str(), nullptr) != 1)
    {
        X509_STORE_free(*storeOut);
        *storeOut = nullptr;
        return false;
    }
    return true;
}

/// Find the certificate whose subject is the leaf's issuer, among the certificates of the CA
/// file and the CA chain. The CA file's own lookup is a plain file load, so a certificate an
/// operator put there is reachable through it; the CA chain is walked certificate by certificate.
/// Returns the certificate with its reference count incremented (X509_free by the caller), or
/// null when neither holds such a subject.
X509* findIssuerInStore(X509_STORE* store, const STACK_OF(X509)* chain, const X509* leaf)
{
    for (int index = 0; chain && index < sk_X509_num(chain); ++index)
    {
        const auto candidate = sk_X509_value(chain, index);
        // The leaf itself is the first entry of the chain: it is never its own issuer, and a
        // name match alone would return it - an issuer whose name equals the leaf's subject
        // would make the certificate id the responder answers for a different certificate.
        // X509_check_issued returns X509_V_OK (0) when the candidate is the leaf's issuer; it
        // compares subject/issuer names, the AKID/SKID pair and the signature algorithms.
        if (X509_cmp(candidate, leaf) != 0 &&
            X509_check_issued(const_cast<X509*>(candidate), const_cast<X509*>(leaf)) == X509_V_OK)
        {
            return X509_dup(candidate);
        }
    }
    if (!store)
    {
        return nullptr;
    }
    const auto objects = X509_STORE_get0_objects(store);
    for (int index = 0; objects && index < sk_X509_OBJECT_num(objects); ++index)
    {
        const auto object = sk_X509_OBJECT_value(objects, index);
        if (X509_OBJECT_get_type(object) != X509_LU_X509)
        {
            continue;
        }
        const auto certificate = X509_OBJECT_get0_X509(object);
        if (certificate && X509_cmp(certificate, leaf) != 0 &&
            X509_check_issued(certificate, const_cast<X509*>(leaf)) == X509_V_OK)
        {
            return X509_dup(certificate);
        }
    }
    return nullptr;
}

/// Fetch an OCSP response over HTTP(S) and return it as DER bytes. The request is the encoded
/// OCSP_REQUEST built by the caller; the responder answers with the signed OCSP_RESPONSE.
std::string fetchOcspResponseHttp(const sptk::URL& url, const std::string& requestDer)
{
    const auto [host, port] = url.hostAndPort();
    sptk::Buffer response;
    long         status = 0;
    try
    {
        std::shared_ptr<sptk::TCPSocket> socket;
        if (urlProtocol(url) == "https")
        {
            auto tls = std::make_shared<sptk::SSLSocket>();
            // The responder's certificate is verified against the system trust: an OCSP answer is
            // only as good as the channel that carried it, and skipping verification would let a
            // network position forge one.
            tls->configureClientVerification(sptk::String(host.c_str()), sptk::String());
            socket = tls;
        }
        else
        {
            socket = std::make_shared<sptk::TCPSocket>();
        }
        socket->open(sptk::Host(sptk::String(host.c_str()), port), sptk::Socket::OpenMode::CONNECT, true,
                     fetchTimeout);

        sptk::HttpConnect http(socket);
        http.setResponseLimits(0, maxResponseBytes);
        http.requestHeaders()["Content-Type"] = "application/ocsp-request";
        http.requestHeaders()["Accept"] = "application/ocsp-response";
        status = http.cmd_post(sptk::String(url.path().c_str()), sptk::HttpParams(),
                               sptk::Buffer(requestDer), response, {}, nullptr, fetchTimeout);
    }
    catch (const std::exception& error)
    {
        throw std::runtime_error(url.toString() + ": OCSP responder request failed: " + error.what());
    }
    if (status < 200 || status >= 300)
    {
        throw std::runtime_error(url.toString() + ": OCSP responder answered HTTP " + std::to_string(status));
    }
    return {response.c_str(), response.bytes()};
}

/// Build the OCSP request for a certificate and its issuer, encoded as DER. Returns false when
/// the issuer cannot be found in the chain or the CA file, or the request cannot be encoded.
/// @param issuerStore the CA file loaded into a store, or null; its objects are searched for the
/// issuer by subject when the chain does not carry it.
bool buildOcspRequestDer(const X509* leaf, const STACK_OF(X509)* chain, X509_STORE* issuerStore,
                         std::string& requestDer)
{
    X509* issuer = nullptr;
    for (int index = 0; index < sk_X509_num(chain); ++index)
    {
        auto* candidate = sk_X509_value(chain, index);
        // The chain's first entry is the leaf itself (parseChainPem stores one pointer both as
        // the leaf and as chain[0]), so the leaf is excluded by certificate comparison, not by
        // pointer comparison, and the issuer must actually be the leaf's issuer.
        // X509_check_issued returns X509_V_OK (0) when the candidate is the leaf's issuer.
        if (X509_cmp(candidate, leaf) != 0 &&
            X509_check_issued(candidate, const_cast<X509*>(leaf)) == X509_V_OK)
        {
            issuer = candidate;
            break;
        }
    }
    const auto freeIssuer = [](X509* certificate) { X509_free(certificate); };
    std::unique_ptr<X509, decltype(freeIssuer)> issuerOwner(nullptr, freeIssuer);
    if (!issuer)
    {
        issuer = findIssuerInStore(issuerStore, chain, leaf);
        if (issuer)
        {
            issuerOwner.reset(issuer);
        }
    }
    if (!issuer)
    {
        return false;
    }
    auto certificateId = OCSP_cert_to_id(nullptr, leaf, issuer);
    if (!certificateId)
    {
        return false;
    }
    auto request = OCSP_REQUEST_new();
    if (!request)
    {
        OCSP_CERTID_free(certificateId);
        return false;
    }
    const bool added = OCSP_request_add0_id(request, certificateId) != nullptr;
    if (!added)
    {
        OCSP_REQUEST_free(request);
        return false;
    }
    unsigned char* der = nullptr;
    const auto length = i2d_OCSP_REQUEST(request, &der);
    if (length > 0)
    {
        requestDer.assign(reinterpret_cast<const char*>(der), static_cast<size_t>(length));
    }
    OPENSSL_free(der);
    OCSP_REQUEST_free(request);
    return length > 0;
}

/// Validate a fetched OCSP response and return the status of the certificate it covers.
///
/// The response must parse, be successful, cover exactly the certificate named by certificateId,
/// carry a current validity window, and be signed by the issuer. The decision is returned as an
/// OCSP status code: V_OCSP_CERTSTATUS_GOOD, _REVOKED, or _UNKNOWN. Any condition that cannot be
/// decided throws: an unreachable or malformed response, a signature the issuer does not make.
int validateOcspResponse(const std::string& derBytes, const OCSP_CERTID* certificateId,
                         X509* issuer, X509_STORE* caStore)
{
    // The fetch layer leaves its own OpenSSL errors on the queue; a stale one would be appended
    // to a failure message below and name a problem that is not this response's.
    ERR_clear_error();
    auto bio = BIO_new_mem_buf(derBytes.data(), static_cast<int>(derBytes.size()));
    if (!bio)
    {
        throw std::runtime_error("OCSP response: cannot allocate the response reader");
    }
    const std::unique_ptr<BIO, decltype(&BIO_free)> bioOwner(bio, BIO_free);
    const unsigned char* der = reinterpret_cast<const unsigned char*>(derBytes.data());
    auto response = d2i_OCSP_RESPONSE(nullptr, &der, static_cast<long>(derBytes.size()));
    if (!response)
    {
        std::string problem {"OCSP response: response is not a valid OCSP response"};
        appendOpensslError(problem);
        throw std::runtime_error(problem);
    }
    const std::unique_ptr<OCSP_RESPONSE, decltype(&OCSP_RESPONSE_free)> responseOwner(response,
                                                                                      OCSP_RESPONSE_free);
    if (OCSP_response_status(responseOwner.get()) != OCSP_RESPONSE_STATUS_SUCCESSFUL)
    {
        throw std::runtime_error(std::string("OCSP response: responder answered ") +
                                 OCSP_response_status_str(OCSP_response_status(responseOwner.get())));
    }
    auto basic = OCSP_response_get1_basic(responseOwner.get());
    if (!basic)
    {
        std::string problem {"OCSP response: response carries no OCSP basic response"};
        appendOpensslError(problem);
        throw std::runtime_error(problem);
    }
    const std::unique_ptr<OCSP_BASICRESP, decltype(&OCSP_BASICRESP_free)> basicOwner(basic,
                                                                                     OCSP_BASICRESP_free);

    // The signature must verify against the issuer. The issuer certificate is passed in the
    // chain stack so the verifier can reach it without the system trust.
    const auto freeStack = [](STACK_OF(X509)* stack) { sk_X509_pop_free(stack, X509_free); };
    std::unique_ptr<STACK_OF(X509), decltype(freeStack)> issuerStack(sk_X509_new_null(), freeStack);
    if (!issuerStack)
    {
        throw std::runtime_error("OCSP response: cannot allocate the issuer stack");
    }
    if (issuer && sk_X509_push(issuerStack.get(), X509_dup(issuer)) != 1)
    {
        throw std::runtime_error("OCSP response: cannot store the issuer certificate");
    }
    if (OCSP_basic_verify(basicOwner.get(), issuerStack.get(), caStore, 0) != 1)
    {
        std::string problem {"OCSP response: signature does not verify against the issuer"};
        appendOpensslError(problem);
        throw std::runtime_error(problem);
    }

    int status = 0;
    int reason = 0;
    ASN1_GENERALIZEDTIME* revTime = nullptr;
    ASN1_GENERALIZEDTIME* thisUpdate = nullptr;
    ASN1_GENERALIZEDTIME* nextUpdate = nullptr;
    if (OCSP_resp_find_status(basicOwner.get(), const_cast<OCSP_CERTID*>(certificateId), &status, &reason,
                              &revTime, &thisUpdate, &nextUpdate) != 1)
    {
        std::string problem {"OCSP response: response does not cover the certificate"};
        appendOpensslError(problem);
        throw std::runtime_error(problem);
    }
    if (OCSP_check_validity(thisUpdate, nextUpdate, 300, -1) != 1)
    {
        throw std::runtime_error("OCSP response: validity window has passed");
    }
    return status;
}

/// The OCSP decision cache. A client that reconnects within the window is not asked the responder
/// twice. The key is the SHA-256 of the leaf DER plus the responder URL, so a listener with its
/// own responder never reuses another responder's answer for the same certificate.
struct OcspCache
{
    struct Entry
    {
        std::chrono::steady_clock::time_point expires {};
        int status {0};
    };
    std::mutex mutex;
    std::unordered_map<std::string, Entry> entries;
};

OcspCache& ocspCache()
{
    static OcspCache cache;
    return cache;
}

/// The SHA-256 hex of a certificate's DER encoding followed by the responder URL, used as the
/// cache key: the answer is about this certificate as given by this responder.
std::string cacheKeyOf(const X509* leaf, const std::string& responderUrl)
{
    unsigned char* der = nullptr;
    const auto length = i2d_X509(leaf, &der);
    if (length <= 0)
    {
        throw std::runtime_error("OCSP check: cannot encode the certificate");
    }
    auto digest = std::array<unsigned char, SHA256_DIGEST_LENGTH> {};
    SHA256(der, static_cast<size_t>(length), digest.data());
    OPENSSL_free(der);
    static const char* hex = "0123456789abcdef";
    std::string key(digest.size() * 2, '0');
    for (size_t index = 0; index < digest.size(); ++index)
    {
        key[index * 2] = hex[digest[index] >> 4];
        key[index * 2 + 1] = hex[digest[index] & 0x0f];
    }
    key += '|';
    key += responderUrl;
    return key;
}

} // namespace

std::string fetchOcspResponseDer(const std::string& responderUrl, const std::string& certificatePem,
                                 const std::string& chainPem, const std::string& caFile)
{
    ERR_clear_error();
    if (responderUrl.empty())
    {
        throw std::runtime_error("OCSP responder URL is not configured");
    }
    const sptk::URL url(responderUrl);
    if (urlProtocol(url) != "http" && urlProtocol(url) != "https")
    {
        throw std::runtime_error(responderUrl + ": OCSP responder must be an http:// or https:// URL");
    }

    X509* leaf = nullptr;
    auto chain = parseChainPem(certificatePem.empty() ? chainPem : certificatePem, &leaf);
    if (!leaf)
    {
        throw std::runtime_error("OCSP responder: no PEM certificate in the chain");
    }
    // leaf is chain[0]: the stack owns it and frees it; it must not be freed again by a second
    // owner at the end of this function.

    X509_STORE* caStore = nullptr;
    if (!caFile.empty() && !loadCaStore(caFile, &caStore))
    {
        throw std::runtime_error(caFile + ": no PEM certificate in the file");
    }
    const auto freeStore = [](X509_STORE* store) { X509_STORE_free(store); };
    const std::unique_ptr<X509_STORE, decltype(freeStore)> caStoreOwner(caStore, freeStore);

    std::string requestDer;
    if (!buildOcspRequestDer(leaf, chain.get(), caStore, requestDer))
    {
        throw std::runtime_error("OCSP responder: cannot build the OCSP request; the issuer is not "
                                 "in the chain or CA file");
    }
    const auto derBytes = fetchOcspResponseHttp(url, requestDer);

    // Validate against the issuer before the staple is handed to a client. The issuer is found
    // again so the signature can be verified; the store carries the CA file when configured.
    // The certificate id is rebuilt the same way the request was built, so the response is
    // checked against exactly the certificate that was asked about.
    X509* issuer = nullptr;
    for (int index = 0; index < sk_X509_num(chain.get()); ++index)
    {
        auto* candidate = sk_X509_value(chain.get(), index);
        // The chain's first entry is the leaf itself (parseChainPem stores one pointer both as
        // the leaf and as chain[0]), so the leaf is excluded by certificate comparison, not by
        // pointer comparison, and the issuer must actually be the leaf's issuer.
        if (X509_cmp(candidate, leaf) != 0 &&
            X509_check_issued(candidate, const_cast<X509*>(leaf)) == X509_V_OK)
        {
            issuer = candidate;
            break;
        }
    }
    const auto freeIssuer = [](X509* certificate) { X509_free(certificate); };
    std::unique_ptr<X509, decltype(freeIssuer)> issuerOwner(nullptr, freeIssuer);
    if (!issuer)
    {
        issuer = findIssuerInStore(caStore, chain.get(), leaf);
        if (issuer)
        {
            issuerOwner.reset(issuer);
        }
    }
    if (!issuer)
    {
        throw std::runtime_error("OCSP responder: no issuer certificate in the chain or CA file");
    }
    const auto certificateId = OCSP_cert_to_id(nullptr, leaf, issuer);
    if (!certificateId)
    {
        throw std::runtime_error("OCSP responder: cannot build the certificate identifier");
    }
    const auto freeCertificateId = [](OCSP_CERTID* id) { OCSP_CERTID_free(id); };
    const std::unique_ptr<OCSP_CERTID, decltype(freeCertificateId)> certificateIdOwner(certificateId,
                                                                                        freeCertificateId);
    validateOcspResponse(derBytes, certificateIdOwner.get(), issuer, caStore);
    return derBytes;
}

std::string fetchCrlPem(const std::string& crlUrl)
{
    ERR_clear_error();
    if (crlUrl.empty())
    {
        throw std::runtime_error("CRL distribution point is not configured");
    }
    std::string bytes;
    const sptk::URL url(crlUrl);
    const auto protocol = urlProtocol(url);
    if (protocol == "http" || protocol == "https")
    {
        const auto [host, port] = url.hostAndPort();
        sptk::Buffer response;
        long         status = 0;
        try
        {
            std::shared_ptr<sptk::TCPSocket> socket;
            if (protocol == "https")
            {
                auto tls = std::make_shared<sptk::SSLSocket>();
                tls->configureClientVerification(sptk::String(host.c_str()), sptk::String());
                socket = tls;
            }
            else
            {
                socket = std::make_shared<sptk::TCPSocket>();
            }
            socket->open(sptk::Host(sptk::String(host.c_str()), port), sptk::Socket::OpenMode::CONNECT,
                         true, fetchTimeout);
            sptk::HttpConnect http(socket);
            http.setResponseLimits(0, maxResponseBytes);
            http.requestHeaders()["Accept"] = "application/pkix-crl";
            status = http.cmd_get(sptk::String(url.path().c_str()), sptk::HttpParams(), response,
                                  nullptr, fetchTimeout);
        }
        catch (const std::exception& error)
        {
            throw std::runtime_error(crlUrl + ": CRL distribution point request failed: " + error.what());
        }
        if (status < 200 || status >= 300)
        {
            throw std::runtime_error(crlUrl + ": responder answered HTTP " + std::to_string(status));
        }
        bytes.assign(response.c_str(), response.bytes());
    }
    else
    {
        // A local distribution point: the same refresh cycle covers a file an operator replaces
        // on disk, so a replaced list is picked up without a restart.
        const auto openResult = fopen(crlUrl.c_str(), "rb");
        if (!openResult)
        {
            throw std::runtime_error(crlUrl + ": file not found");
        }
        const std::unique_ptr<FILE, int (*)(FILE*)> fileOwner(openResult, fclose);
        std::string content;
        char buffer[8192];
        size_t read = 0;
        while ((read = fread(buffer, 1, sizeof(buffer), fileOwner.get())) > 0)
        {
            content.append(buffer, read);
        }
        bytes = std::move(content);
    }

    if (bytes.empty())
    {
        throw std::runtime_error(crlUrl + ": empty response");
    }

    // Parse and re-encode as PEM, checking the validity window the CONNECT check requires: the
    // list must parse, carry a last update that is current, and not have expired.
    auto bio = BIO_new_mem_buf(bytes.data(), static_cast<int>(bytes.size()));
    if (!bio)
    {
        throw std::runtime_error(crlUrl + ": cannot allocate the CRL reader");
    }
    const std::unique_ptr<BIO, decltype(&BIO_free)> bioOwner(bio, BIO_free);
    auto out = BIO_new(BIO_s_mem());
    if (!out)
    {
        throw std::runtime_error(crlUrl + ": cannot allocate the PEM writer");
    }
    const std::unique_ptr<BIO, decltype(&BIO_free)> outOwner(out, BIO_free);

    size_t count = 0;
    const auto addCrl = [&](X509_CRL* crl)
    {
        const std::unique_ptr<X509_CRL, decltype(&X509_CRL_free)> crlOwner(crl, X509_CRL_free);
        const auto lastUpdate = X509_CRL_get0_lastUpdate(crlOwner.get());
        const auto nextUpdate = X509_CRL_get0_nextUpdate(crlOwner.get());
        if (!lastUpdate || !nextUpdate)
        {
            throw std::runtime_error(crlUrl + ": certificate revocation list update time missing");
        }
        if (ASN1_TIME_cmp_time_t(lastUpdate, std::time(nullptr)) > 0)
        {
            throw std::runtime_error(crlUrl + ": certificate revocation list not current yet");
        }
        if (ASN1_TIME_cmp_time_t(nextUpdate, std::time(nullptr)) <= 0)
        {
            throw std::runtime_error(crlUrl + ": certificate revocation list expired");
        }
        if (PEM_write_bio_X509_CRL(outOwner.get(), crlOwner.get()) != 1)
        {
            throw std::runtime_error(crlUrl + ": cannot re-encode the list as PEM");
        }
        ++count;
    };
    while (auto crl = PEM_read_bio_X509_CRL(bioOwner.get(), nullptr, nullptr, nullptr))
    {
        addCrl(crl);
    }
    if (count == 0)
    {
        // Distribution points usually serve the list as DER rather than PEM. Parse the bytes the
        // same way the PEM path does - one or more consecutive DER values - and validate each.
        ERR_clear_error();
        const auto* cursor = reinterpret_cast<const unsigned char*>(bytes.data());
        const auto* end = cursor + bytes.size();
        while (cursor < end)
        {
            auto crl = d2i_X509_CRL(nullptr, &cursor, static_cast<long>(end - cursor));
            if (!crl)
            {
                break;
            }
            addCrl(crl);
        }
        ERR_clear_error();
    }
    if (count == 0)
    {
        throw std::runtime_error(crlUrl + ": no PEM or DER certificate revocation list in the response");
    }
    char* pemData = nullptr;
    const auto pemLength = BIO_get_mem_data(outOwner.get(), &pemData);
    if (pemLength <= 0)
    {
        throw std::runtime_error(crlUrl + ": cannot read the re-encoded list");
    }
    return {pemData, static_cast<size_t>(pemLength)};
}

void checkCertificateOcsp(const std::string& responderUrl, const std::string& chainPem,
                          const std::string& caFile, std::chrono::seconds cacheValidFor)
{
    ERR_clear_error();
    if (responderUrl.empty())
    {
        throw std::runtime_error("OCSP responder URL is not configured");
    }
    if (chainPem.empty() || chainPem.size() > 1024 * 1024)
    {
        throw std::runtime_error("OCSP check: peer certificate is missing or too large");
    }
    const sptk::URL url(responderUrl);
    if (urlProtocol(url) != "http" && urlProtocol(url) != "https")
    {
        throw std::runtime_error(responderUrl + ": OCSP responder must be an http:// or https:// URL");
    }

    X509* leaf = nullptr;
    auto chain = parseChainPem(chainPem, &leaf);
    if (!leaf)
    {
        throw std::runtime_error("OCSP check: no PEM certificate in the chain");
    }
    // leaf is chain[0]: the stack owns it and frees it; it must not be freed again by a second
    // owner at the end of this function.

    // A cached GOOD answer is honoured and a cached REVOKED answer refuses; UNKNOWN is never
    // cached, so a certificate the responder did not know is asked about again.
    const auto key = cacheKeyOf(leaf, responderUrl);
    {
        auto& cache = ocspCache();
        const std::scoped_lock lock(cache.mutex);
        if (const auto entry = cache.entries.find(key); entry != cache.entries.end())
        {
            if (entry->second.expires > std::chrono::steady_clock::now())
            {
                if (entry->second.status == V_OCSP_CERTSTATUS_REVOKED)
                {
                    throw std::runtime_error("certificate revoked");
                }
                if (entry->second.status == V_OCSP_CERTSTATUS_GOOD)
                {
                    return;
                }
            }
            else
            {
                cache.entries.erase(entry);
            }
        }
    }

    X509_STORE* caStore = nullptr;
    if (!caFile.empty() && !loadCaStore(caFile, &caStore))
    {
        throw std::runtime_error(caFile + ": no PEM certificate in the file");
    }
    const auto freeStore = [](X509_STORE* store) { X509_STORE_free(store); };
    const std::unique_ptr<X509_STORE, decltype(freeStore)> caStoreOwner(caStore, freeStore);

    std::string requestDer;
    if (!buildOcspRequestDer(leaf, chain.get(), caStore, requestDer))
    {
        throw std::runtime_error("OCSP check: cannot build the OCSP request; the issuer is not in "
                                 "the chain or CA file");
    }
    const auto derBytes = fetchOcspResponseHttp(url, requestDer);

    // The issuer is found again so the response signature can be verified against it.
    X509* issuer = nullptr;
    for (int index = 0; index < sk_X509_num(chain.get()); ++index)
    {
        auto* candidate = sk_X509_value(chain.get(), index);
        // The chain's first entry is the leaf itself (parseChainPem stores one pointer both as
        // the leaf and as chain[0]), so the leaf is excluded by certificate comparison, not by
        // pointer comparison, and the issuer must actually be the leaf's issuer.
        // X509_check_issued returns X509_V_OK (0) when the candidate is the leaf's issuer.
        if (X509_cmp(candidate, leaf) != 0 &&
            X509_check_issued(candidate, const_cast<X509*>(leaf)) == X509_V_OK)
        {
            issuer = candidate;
            break;
        }
    }
    const auto freeIssuer = [](X509* certificate) { X509_free(certificate); };
    std::unique_ptr<X509, decltype(freeIssuer)> issuerOwner(nullptr, freeIssuer);
    if (!issuer)
    {
        issuer = findIssuerInStore(caStore, chain.get(), leaf);
        if (issuer)
        {
            issuerOwner.reset(issuer);
        }
    }
    if (!issuer)
    {
        throw std::runtime_error("OCSP check: no issuer certificate in the chain or CA file");
    }

    // Build the certificate id the response must cover. The id is built with the issuer the
    // response was signed by, so the lookup below matches the response's own certID.
    auto certificateId = OCSP_cert_to_id(nullptr, leaf, issuer);
    if (!certificateId)
    {
        throw std::runtime_error("OCSP check: cannot build the certificate id");
    }
    const auto freeCertificateId = [](OCSP_CERTID* id) { OCSP_CERTID_free(id); };
    const std::unique_ptr<OCSP_CERTID, decltype(freeCertificateId)> certificateIdOwner(certificateId,
                                                                                       freeCertificateId);

    // Any condition that cannot be decided is a refusal: an unreachable responder, an expired
    // answer, a signature the issuer does not make - the check never fails open.
    const int status = validateOcspResponse(derBytes, certificateId, issuer, caStore);

    // Cache the decision. Only GOOD and REVOKED are cached: UNKNOWN means the responder does
    // not know this certificate and is asked again, never trusted as a pass.
    if (status == V_OCSP_CERTSTATUS_GOOD || status == V_OCSP_CERTSTATUS_REVOKED)
    {
        auto& cache = ocspCache();
        const std::scoped_lock lock(cache.mutex);
        cache.entries[key] = {std::chrono::steady_clock::now() + cacheValidFor, status};
    }
    if (status == V_OCSP_CERTSTATUS_REVOKED)
    {
        throw std::runtime_error("certificate revoked");
    }
    if (status != V_OCSP_CERTSTATUS_GOOD)
    {
        throw std::runtime_error("OCSP check: responder does not vouch for the certificate");
    }
}

} // namespace xmq