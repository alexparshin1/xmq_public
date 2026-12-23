#include "TlsMaterial.h"

#include "service/CSSLKeys.h"

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <sys/stat.h>

#ifdef _WIN32
#include <io.h>
#include <sys/types.h>
#else
#include <unistd.h>
#endif

#include <cerrno>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

/// OpenSSL 4.0 deprecated X509_cmp_current_time(); use ASN1_TIME_cmp_time_t() when available.
#if OPENSSL_VERSION_NUMBER >= 0x10101000L
#define XMQ_ASN1_TIME_CMP_TIME_T_AVAILABLE 1
#endif

namespace xmq {
namespace {

/// Compare an ASN1_TIME against the current time: returns <0 if before, 0 if equal, >0 if after.
inline int compareTimeToNow(const ASN1_TIME* time)
{
    const auto now = std::time(nullptr);
#ifdef XMQ_ASN1_TIME_CMP_TIME_T_AVAILABLE
    return ASN1_TIME_cmp_time_t(time, now);
#else
    return X509_cmp_current_time(time);
#endif
}

/// What one TLS file yielded: the parsed material, or the problem that stopped the parse.
struct ParsedFile
{
    std::string           path;               ///< The path exactly as configured.
    X509*                 certificate {nullptr};
    EVP_PKEY*             privateKey {nullptr};
    STACK_OF(X509_CRL)*   crlList {nullptr};
    bool                  parsed {false};     ///< Every block the file was asked for was read.

    ~ParsedFile()
    {
        if (certificate)
        {
            X509_free(certificate);
        }
        if (privateKey)
        {
            EVP_PKEY_free(privateKey);
        }
        if (crlList)
        {
            sk_X509_CRL_pop_free(crlList, X509_CRL_free);
        }
    }
};

/// What to look for in one file. A set names at most one certificate and one private key, and
/// the CA and the CRL are each their own file, so no file is asked for two kinds.
enum class FileKind
{
    Certificate,
    PrivateKey,
    CaCertificate,
    Crl,
};

/// The errno text for a detail line, e.g. "Permission denied (errno 13)".
std::string errnoDetail()
{
    return std::string(std::strerror(errno)) + " (errno " + std::to_string(errno) + ")";
}

/// Parse the material one file is named for. Nothing throws for a file problem: the answer is the
/// problem list, and an entry in it means the file could not be used. @p name is what the messages
/// call the source: a path for an installed file, a field name for uploaded content.
bool parsePem(BIO* bio, const FileKind kind, const std::string& name, ParsedFile& read,
              std::vector<TlsMaterialProblem>& problems)
{
    read.path = name;

    switch (kind)
    {
    case FileKind::Certificate:
        read.certificate = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
        if (!read.certificate)
        {
            problems.emplace_back(name + ": no PEM certificate in the file");
            return false;
        }
        break;
    case FileKind::CaCertificate:
        read.certificate = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
        if (!read.certificate)
        {
            problems.emplace_back(name + ": no PEM CA certificate in the file");
            return false;
        }
        break;
    case FileKind::PrivateKey:
        read.privateKey = PEM_read_bio_PrivateKey(bio, nullptr, nullptr, nullptr);
        if (!read.privateKey)
        {
            problems.emplace_back(name + ": no PEM private key in the file");
            return false;
        }
        break;
    case FileKind::Crl:
        read.crlList = sk_X509_CRL_new_null();
        if (!read.crlList)
        {
            problems.emplace_back(name + ": file is not readable; " + errnoDetail());
            return false;
        }
        while (auto* entry = PEM_read_bio_X509_CRL(bio, nullptr, nullptr, nullptr))
        {
            if (sk_X509_CRL_push(read.crlList, entry) == 0)
            {
                X509_CRL_free(entry);
                sk_X509_CRL_pop_free(read.crlList, X509_CRL_free);
                read.crlList = nullptr;
                problems.emplace_back(name + ": file is not readable; " + errnoDetail());
                return false;
            }
        }
        if (sk_X509_CRL_num(read.crlList) == 0)
        {
            problems.emplace_back(name + ": no PEM certificate revocation list in the file");
            return false;
        }
        break;
    }
    read.parsed = true;
    return true;
}

/// Read one file and parse the material it is named for. Nothing throws for a file problem:
/// the answer is the problem list, and an entry in it means the file could not be used.
void readPemFile(const std::string& path, const FileKind kind, ParsedFile& read,
                 std::vector<TlsMaterialProblem>& problems)
{
    struct stat attributes {};
    if (stat(path.c_str(), &attributes) != 0)
    {
        problems.emplace_back(path + ": file not found");
        return;
    }
#ifdef _WIN32
    if (attributes.st_mode & _S_IFDIR)
#else
    if (S_ISDIR(attributes.st_mode))
#endif
    {
        problems.emplace_back(path + ": path is a directory, not a file");
        return;
    }
    if (attributes.st_size == 0)
    {
        problems.emplace_back(path + ": file is empty");
        return;
    }
#ifdef _WIN32
    if (_access(path.c_str(), 4) != 0)  // 4 = R_OK on Windows
#else
    if (access(path.c_str(), R_OK) != 0)
#endif
    {
        problems.emplace_back(path + ": file is not readable; " + errnoDetail());
        return;
    }

    std::unique_ptr<BIO, decltype(&BIO_free)> bio(BIO_new_file(path.c_str(), "r"), BIO_free);
    if (!bio)
    {
        problems.emplace_back(path + ": file is not readable; " + errnoDetail());
        return;
    }

    parsePem(bio.get(), kind, path, read, problems);
}

/// Parse uploaded content, with the field it came from as the name in the messages.
void readPemContent(const std::string& content, const FileKind kind, const std::string& fieldName,
                    ParsedFile& read, std::vector<TlsMaterialProblem>& problems)
{
    if (content.empty())
    {
        problems.emplace_back(fieldName + ": file is empty");
        return;
    }
    std::unique_ptr<BIO, decltype(&BIO_free)> bio(
        BIO_new_mem_buf(content.data(), static_cast<int>(content.size())), BIO_free);
    if (!bio)
    {
        problems.emplace_back(fieldName + ": file is not readable");
        return;
    }
    parsePem(bio.get(), kind, fieldName, read, problems);
}

/// The leaf dates of a certificate the port presents: expired, not valid yet.
void checkCertificateDates(const std::string& path, const X509* certificate,
                           std::vector<TlsMaterialProblem>& problems)
{
    const auto* notBefore = X509_get0_notBefore(certificate);
    const auto* notAfter = X509_get0_notAfter(certificate);
    if (notAfter && compareTimeToNow(notAfter) < 0)
    {
        problems.emplace_back(path + ": certificate expired; " + timeDetail(notAfter, "not after"));
    }
    if (notBefore && compareTimeToNow(notBefore) > 0)
    {
        problems.emplace_back(path + ": certificate not valid yet; " + timeDetail(notBefore, "not before"));
    }
}

/// The CRL dates: expired, not current yet, update time missing.
void checkCrlDates(const std::string& path, const X509_CRL* crl, std::vector<TlsMaterialProblem>& problems)
{
    const auto* lastUpdate = X509_CRL_get0_lastUpdate(crl);
    const auto* nextUpdate = X509_CRL_get0_nextUpdate(crl);
    if (!lastUpdate || !nextUpdate)
    {
        problems.emplace_back(path + ": certificate revocation list update time missing");
        return;
    }
    if (compareTimeToNow(nextUpdate) < 0)
    {
        problems.emplace_back(path + ": certificate revocation list expired; " +
                              timeDetail(nextUpdate, "next update"));
    }
    if (compareTimeToNow(lastUpdate) > 0)
    {
        problems.emplace_back(path + ": certificate revocation list not current yet; " +
                              timeDetail(lastUpdate, "last update"));
    }
}

/// The pair check: the key must sign what the certificate's own public key verifies. Both files
/// were read; a pair that does not match is named with the certificate's path, as the table says.
void checkKeyPair(const ParsedFile& certificateRead, const ParsedFile& keyRead,
                  std::vector<TlsMaterialProblem>& problems)
{
    if (!certificateRead.parsed || !certificateRead.certificate || !keyRead.parsed || !keyRead.privateKey)
    {
        return;
    }
    // X509_check_private_key is the OpenSSL pair check: it proves the key and the certificate
    // carry the same public key, which is all "private key does not match the certificate" means.
    if (X509_check_private_key(certificateRead.certificate, keyRead.privateKey) != 1)
    {
        problems.emplace_back(keyRead.path + ": private key does not match the certificate " +
                              certificateRead.path);
    }
}

/// Whether anything at all is at the path, of any kind.
bool pathExists(const std::string& path)
{
    struct stat attributes {};
    return stat(path.c_str(), &attributes) == 0;
}

/// Read and check one set of raw paths, in the order the set is read: certificate, key, CA, CRL.
std::vector<TlsMaterialProblem> checkPaths(const std::string& certfile, const std::string& keyfile,
                                           const std::string& cafile, const std::string& crlfile,
                                           const bool certificateMayBeGenerated = false)
{
    std::vector<TlsMaterialProblem> problems;
    ParsedFile                       certificateRead;
    ParsedFile                       keyRead;
    ParsedFile                       caRead;
    ParsedFile                       crlRead;

    // The global set's rule: a certificate and a key that are both absent are what a start
    // replaces with a self-signed pair. Half a pair is not: the start stops and names the file
    // that is left, so only a complete absence is forgiven here.
    const bool generatePair = certificateMayBeGenerated && !certfile.empty() && !keyfile.empty() &&
                              !pathExists(certfile) && !pathExists(keyfile);

    if (!certfile.empty() && !generatePair)
    {
        readPemFile(certfile, FileKind::Certificate, certificateRead, problems);
    }
    if (!keyfile.empty() && !generatePair)
    {
        readPemFile(keyfile, FileKind::PrivateKey, keyRead, problems);
    }
    if (certificateRead.parsed && certificateRead.certificate)
    {
        checkCertificateDates(certfile, certificateRead.certificate, problems);
    }
    if (keyRead.parsed && keyRead.privateKey && certificateRead.parsed && certificateRead.certificate)
    {
        checkKeyPair(certificateRead, keyRead, problems);
    }
    if (!cafile.empty())
    {
        readPemFile(cafile, FileKind::CaCertificate, caRead, problems);
    }
    if (!crlfile.empty())
    {
        readPemFile(crlfile, FileKind::Crl, crlRead, problems);
        if (crlRead.parsed)
        {
            for (int index = 0; index < sk_X509_CRL_num(crlRead.crlList); ++index)
            {
                checkCrlDates(crlfile, sk_X509_CRL_value(crlRead.crlList, index), problems);
            }
        }
    }
    return problems;
}

} // namespace

/// "not after 2026-11-02T10:00:00Z" and its siblings, from an ASN1 time.
std::string timeDetail(const ASN1_TIME* time, const char* label)
{
    if (!time)
    {
        return {};
    }
    std::tm utc {};
    if (ASN1_TIME_to_tm(time, &utc) != 1)
    {
        return {};
    }
    char buffer[64];
#ifdef _WIN32
    const auto size = _snprintf(buffer, sizeof(buffer), "%s %04d-%02d-%02dT%02d:%02d:%02dZ", label,
#else
    const auto size = std::snprintf(buffer, sizeof(buffer), "%s %04d-%02d-%02dT%02d:%02d:%02dZ", label,
#endif
                                    utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday, utc.tm_hour, utc.tm_min,
                                    utc.tm_sec);
    return size > 0 ? std::string(buffer, static_cast<size_t>(size)) : std::string {};
}

std::vector<TlsMaterialProblem> checkTlsMaterial(const CSSLKeys& keys)
{
    return checkPaths(keys.m_certfile.asString(), keys.m_keyfile.asString(), keys.m_cafile.asString(),
                      keys.m_crlfile.asString());
}

std::vector<TlsMaterialProblem> checkGlobalTlsMaterial(const CSSLKeys& keys)
{
    return checkPaths(keys.m_certfile.asString(), keys.m_keyfile.asString(), keys.m_cafile.asString(),
                      keys.m_crlfile.asString(), true);
}

std::vector<TlsMaterialProblem> checkTlsMaterialContent(const std::string& certfile, const std::string& keyfile)
{
    std::vector<TlsMaterialProblem> problems;
    ParsedFile                       certificateRead;
    ParsedFile                       keyRead;

    if (!certfile.empty())
    {
        readPemContent(certfile, FileKind::Certificate, "certfile", certificateRead, problems);
    }
    if (!keyfile.empty())
    {
        readPemContent(keyfile, FileKind::PrivateKey, "keyfile", keyRead, problems);
    }
    if (certificateRead.parsed && certificateRead.certificate)
    {
        checkCertificateDates("certfile", certificateRead.certificate, problems);
    }
    if (certificateRead.parsed && certificateRead.certificate && keyRead.parsed && keyRead.privateKey)
    {
        checkKeyPair(certificateRead, keyRead, problems);
    }
    return problems;
}

std::vector<TlsMaterialProblem> checkTlsMaterial(const std::string& certfile, const std::string& keyfile,
                                                 const std::string& cafile, const std::string& crlfile)
{
    return checkPaths(certfile, keyfile, cafile, crlfile);
}

} // namespace xmq
