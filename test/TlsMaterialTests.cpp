#include "server/TlsMaterial.h"
#include <gtest/gtest.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

using namespace std;
using namespace xmq;

namespace {

/// The directory this test writes its material into, made during SetUp.
///
/// Nothing is read from a path outside the test's own working area: a suite that skipped when
/// a hand-made directory was missing would report green without checking a single message.
filesystem::path fixtures;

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

string pem(EVP_PKEY* privateKey)
{
    unique_ptr<BIO, decltype(&BIO_free)> output(BIO_new(BIO_s_mem()), BIO_free);
    if (!output || PEM_write_bio_PrivateKey(output.get(), privateKey, nullptr, nullptr, 0, nullptr, nullptr) != 1)
    {
        throw runtime_error("Cannot encode test private key");
    }
    char* data = nullptr;
    const auto size = BIO_get_mem_data(output.get(), &data);
    return {data, static_cast<size_t>(size)};
}

void writeFile(const filesystem::path& path, const string& content)
{
    ofstream file(path, ios::binary);
    file << content;
}

class TlsMaterialTests : public testing::Test
{
protected:
    Key caKey = makeKey();
    Key clientKey = makeKey();
    Certificate caCertificate {nullptr, X509_free};

    Certificate certificate(EVP_PKEY* key, X509* issuer, const char* cn, long notBefore, long notAfter,
                            bool authority = false)
    {
        Certificate result(X509_new(), X509_free);
        if (!result)
        {
            throw runtime_error("Cannot create test certificate");
        }
        static long serial = 0;
        X509_set_version(result.get(), 2);
        ASN1_INTEGER_set(X509_get_serialNumber(result.get()), ++serial);
        X509_gmtime_adj(X509_getm_notBefore(result.get()), notBefore);
        X509_gmtime_adj(X509_getm_notAfter(result.get()), notAfter);
        X509_set_pubkey(result.get(), key);
        auto* name = const_cast<X509_NAME*>(X509_get_subject_name(result.get()));
        X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                                   reinterpret_cast<const unsigned char*>(cn), -1, -1, 0);
        X509_set_issuer_name(result.get(), authority ? name : X509_get_subject_name(issuer));
        X509V3_CTX context;
        X509V3_set_ctx(&context, authority ? result.get() : issuer, result.get(), nullptr, nullptr, 0);
        const auto add = [&](int nid, const char* value)
        {
            unique_ptr<X509_EXTENSION, decltype(&X509_EXTENSION_free)> extension(
                X509V3_EXT_conf_nid(nullptr, &context, nid, value), X509_EXTENSION_free);
            if (!extension || X509_add_ext(result.get(), extension.get(), -1) != 1)
            {
                throw runtime_error("Cannot create test certificate extension");
            }
        };
        add(NID_basic_constraints, authority ? "critical,CA:TRUE" : "critical,CA:FALSE");
        add(NID_key_usage, authority ? "critical,keyCertSign,cRLSign" : "critical,digitalSignature");
        if (!authority)
        {
            add(NID_ext_key_usage, "clientAuth");
        }
        if (X509_sign(result.get(), key, EVP_sha256()) <= 0)
        {
            throw runtime_error("Cannot sign test certificate");
        }
        return result;
    }

    void writePair(const char* certificateFile, const char* keyFile, EVP_PKEY* key, const char* cn,
                   long notBefore, long notAfter)
    {
        const auto leaf = certificate(key, caCertificate.get(), cn, notBefore, notAfter);
        writeFile(fixtures / certificateFile, pem(leaf.get()));
        writeFile(fixtures / keyFile, pem(key));
    }

    void SetUp() override
    {
        fixtures = filesystem::temp_directory_path() /
                   ("xmq-tls-material-" +
                    to_string(chrono::steady_clock::now().time_since_epoch().count()));
        filesystem::create_directories(fixtures);

        caCertificate = certificate(caKey.get(), nullptr, "Test CA", -86400, 86400 * 365, true);
        writeFile(fixtures / "ca.pem", pem(caCertificate.get()));

        writePair("client.pem", "client.key", clientKey.get(), "client", -3600, 3600);

        // A key that belongs to none of the certificates here, for the pair that does not match.
        Key otherKey = makeKey();
        writeFile(fixtures / "mismatch.key", pem(otherKey.get()));

        Key expiredKey = makeKey();
        writePair("expired.pem", "expired.key", expiredKey.get(), "expired", -7200, -60);

        Key futureKey = makeKey();
        writePair("future.pem", "future.key", futureKey.get(), "future", 60, 3600);

        writeFile(fixtures / "empty.pem", "");
        writeFile(fixtures / "plain.txt", "This is a text file, not a PEM file.\n");
        filesystem::create_directories(fixtures / "adir");
    }

    void TearDown() override
    {
        error_code error;
        filesystem::remove_all(fixtures, error);
    }

    /// Write one CRL to the fixtures directory and return its path.
    static string writeCrl(const string& name, X509_CRL* crl)
    {
        const auto path = (fixtures / name).string();
        unique_ptr<BIO, decltype(&BIO_free)> file(BIO_new_file(path.c_str(), "w"), BIO_free);
        EXPECT_TRUE(file);
        EXPECT_EQ(1, PEM_write_bio_X509_CRL(file.get(), crl));
        BIO_flush(file.get());
        return path;
    }

    /// Strip the nextUpdate field from a signed CRL's DER and re-write it. OpenSSL 3.6's
    /// template makes lastUpdate a required field, so a CRL can never be written without one,
    /// but a CRL whose next update was never set is reachable by hand-editing the DER: the
    /// decoder accepts a tbsCertList whose only time field is the lastUpdate.
    static string stripNextUpdate(const string& name, X509_CRL* crl, EVP_PKEY* key)
    {
        unsigned char* der = nullptr;
        const int len = i2d_X509_CRL(crl, &der);
        EXPECT_GT(len, 0);
        if (len <= 0)
        {
            return {};
        }
        const unsigned char* p = der;
        // Wrapper: SEQUENCE { tbsCertList, signatureAlgorithm, signatureValue }.
        long wrapperLen = 0, header = 0;
        if (p[1] < 0x80)
        {
            wrapperLen = p[1];
            header = 2;
        }
        else
        {
            const int n = p[1] & 0x7f;
            for (int i = 0; i < n; i++)
            {
                wrapperLen = (wrapperLen << 8) | p[2 + i];
            }
            header = 2 + n;
        }
        const unsigned char* tbsStart = p + header;
        long tbsLen = 0, tbsHeader = 0;
        if (tbsStart[1] < 0x80)
        {
            tbsLen = tbsStart[1];
            tbsHeader = 2;
        }
        else
        {
            const int n = tbsStart[1] & 0x7f;
            for (int i = 0; i < n; i++)
            {
                tbsLen = (tbsLen << 8) | tbsStart[2 + i];
            }
            tbsHeader = 2 + n;
        }
        const unsigned char* tbsEnd = tbsStart + tbsHeader + tbsLen;
        // Walk the tbs children and collect the two time fields (UTCTIME/GENERALIZEDTIME).
        const unsigned char* times[2] = {nullptr, nullptr};
        int nt = 0;
        for (const unsigned char* q = tbsStart + tbsHeader; q < tbsEnd && nt < 2;)
        {
            long l = 0, h = 0;
            if (q[1] < 0x80)
            {
                l = q[1];
                h = 2;
            }
            else
            {
                const int n = q[1] & 0x7f;
                for (int i = 0; i < n; i++)
                {
                    l = (l << 8) | q[2 + i];
                }
                h = 2 + n;
            }
            if (*q == 0x17 || *q == 0x18)
            {
                times[nt++] = q;
            }
            q += h + l;
        }
        if (nt != 2)
        {
            free(der);
            return {};
        }
        // Remove the second time field, the nextUpdate.
        const unsigned char* nu = times[1];
        long nuLen = 0, nuHeader = 0;
        if (nu[1] < 0x80)
        {
            nuLen = nu[1];
            nuHeader = 2;
        }
        else
        {
            const int n = nu[1] & 0x7f;
            for (int i = 0; i < n; i++)
            {
                nuLen = (nuLen << 8) | nu[2 + i];
            }
            nuHeader = 2 + n;
        }
        const unsigned char* nuEnd = nu + nuHeader + nuLen;
        const long removeLen = (long)(nuEnd - nu);
        const long newTbsLen = tbsLen - removeLen;
        const long contentLen = newTbsLen;
        unsigned char tmp[8];
        const int tbsLenBytes = derSetLength(tmp, contentLen);
        unsigned char* newTbs = static_cast<unsigned char*>(malloc(1 + tbsLenBytes + contentLen));
        if (!newTbs)
        {
            free(der);
            return {};
        }
        newTbs[0] = 0x30;
        memcpy(newTbs + 1, tmp, tbsLenBytes);
        const unsigned char* c = tbsStart + tbsHeader;
        memcpy(newTbs + 1 + tbsLenBytes, c, static_cast<size_t>(nu - c));
        memcpy(newTbs + 1 + tbsLenBytes + (nu - c), nuEnd, static_cast<size_t>(tbsEnd - nuEnd));

        // Re-wrap: SEQUENCE { newTbs, signatureAlgorithm, signatureValue }.
        const long restLen = static_cast<long>((p + header + wrapperLen) - tbsEnd);
        const long newWrapperLen = static_cast<long>(1 + tbsLenBytes + contentLen) + restLen;
        unsigned char* newDer = static_cast<unsigned char*>(malloc(8 + newWrapperLen));
        if (!newDer)
        {
            free(newTbs);
            free(der);
            return {};
        }
        newDer[0] = 0x30;
        const int wLenBytes = derSetLength(newDer + 1, newWrapperLen);
        memcpy(newDer + 1 + wLenBytes, newTbs, static_cast<size_t>(1 + tbsLenBytes + contentLen));
        memcpy(newDer + 1 + wLenBytes + 1 + tbsLenBytes + contentLen, tbsEnd, static_cast<size_t>(restLen));
        free(newTbs);

        const unsigned char* rp = newDer;
        unique_ptr<X509_CRL, decltype(&X509_CRL_free)> stripped(
            d2i_X509_CRL(nullptr, &rp, static_cast<long>(1 + wLenBytes + newWrapperLen)), X509_CRL_free);
        free(newDer);
        free(der);
        if (!stripped)
        {
            return {};
        }
        // Re-sign so the signature matches the stripped tbsCertList.
        if (X509_CRL_sign(stripped.get(), key, EVP_sha256()) <= 0)
        {
            return {};
        }
        const auto path = (fixtures / name).string();
        unique_ptr<BIO, decltype(&BIO_free)> file(BIO_new_file(path.c_str(), "w"), BIO_free);
        EXPECT_TRUE(file);
        EXPECT_EQ(1, PEM_write_bio_X509_CRL(file.get(), stripped.get()));
        BIO_flush(file.get());
        return path;
    }

    /// Write a DER length header into out; returns the number of bytes written.
    static int derSetLength(unsigned char* out, long len)
    {
        if (len < 0x80)
        {
            out[0] = static_cast<unsigned char>(len);
            return 1;
        }
        int n = 1;
        for (long v = len >> 8; v; v >>= 8)
        {
            n++;
        }
        out[0] = static_cast<unsigned char>(0x80 | n);
        for (int i = 0; i < n; i++)
        {
            out[1 + i] = static_cast<unsigned char>((len >> (8 * (n - 1 - i))) & 0xff);
        }
        return 1 + n;
    }
};

} // namespace

TEST_F(TlsMaterialTests, PathDoesNotExist)
{
    const auto problems = checkTlsMaterial((fixtures / "nonexistent.pem").string(),
                                           (fixtures / "nonexistent.key").string(),
                                           "", "");
    ASSERT_EQ(problems.size(), 2);
    EXPECT_NE(problems[0].find("nonexistent.pem: file not found"), string::npos);
    EXPECT_NE(problems[1].find("nonexistent.key: file not found"), string::npos);
}

TEST_F(TlsMaterialTests, PathIsDirectory)
{
    const auto problems = checkTlsMaterial(fixtures.string(), "", "", "");
    ASSERT_EQ(problems.size(), 1);
    EXPECT_NE(problems[0].find("path is a directory, not a file"), string::npos);
}

TEST_F(TlsMaterialTests, FileIsEmpty)
{
    const auto problems = checkTlsMaterial((fixtures / "empty.pem").string(), "", "", "");
    ASSERT_EQ(problems.size(), 1);
    EXPECT_NE(problems[0].find("empty.pem: file is empty"), string::npos);
}

TEST_F(TlsMaterialTests, FileIsNotReadable)
{
#ifdef _WIN32
    GTEST_SKIP() << "POSIX file permission tests do not apply on Windows";
#else
    // In Docker containers running as root, chmod 0 does not prevent reading (root bypasses
    // permission checks). Skip the test entirely in that case.
    if (geteuid() == 0) {
        GTEST_SKIP() << "running as root; chmod cannot make a file unreadable";
    }

    // Create a file with mode 0.
    const auto testFile = fixtures / "unreadable.pem";
    {
        ofstream file(testFile);
        file << "test";
    }
    chmod(testFile.c_str(), 0);

    const auto problems = checkTlsMaterial(testFile.string(), "", "", "");
    ASSERT_EQ(problems.size(), 1);
    EXPECT_NE(problems[0].find("file is not readable"), string::npos);

    // Restore permissions for cleanup.
    chmod(testFile.c_str(), 0644);
    filesystem::remove(testFile);
#endif
}

TEST_F(TlsMaterialTests, TextFileNotPem)
{
    const auto problems = checkTlsMaterial((fixtures / "plain.txt").string(), "", "", "");
    ASSERT_EQ(problems.size(), 1);
    EXPECT_NE(problems[0].find("plain.txt: no PEM certificate in the file"), string::npos);
}

TEST_F(TlsMaterialTests, KeyWhereCertificateNamed)
{
    const auto problems = checkTlsMaterial((fixtures / "client.key").string(), "", "", "");
    ASSERT_EQ(problems.size(), 1);
    EXPECT_NE(problems[0].find("client.key: no PEM certificate in the file"), string::npos);
}

TEST_F(TlsMaterialTests, CertificateWhereKeyNamed)
{
    const auto problems = checkTlsMaterial("", (fixtures / "client.pem").string(), "", "");
    ASSERT_EQ(problems.size(), 1);
    EXPECT_NE(problems[0].find("client.pem: no PEM private key in the file"), string::npos);
}

TEST_F(TlsMaterialTests, KeyDoesNotMatchCertificate)
{
    // Use the mismatched pair: mismatch.pem with mismatch.key from a different certificate.
    const auto problems = checkTlsMaterial((fixtures / "client.pem").string(),
                                           (fixtures / "mismatch.key").string(),
                                           "", "");
    ASSERT_EQ(problems.size(), 1);
    EXPECT_NE(problems[0].find("mismatch.key: private key does not match the certificate"), string::npos);
    EXPECT_NE(problems[0].find("client.pem"), string::npos);
}

TEST_F(TlsMaterialTests, ExpiredLeaf)
{
    const auto problems = checkTlsMaterial((fixtures / "expired.pem").string(),
                                           (fixtures / "expired.key").string(),
                                           "", "");
    ASSERT_EQ(problems.size(), 1);
    EXPECT_NE(problems[0].find("expired.pem: certificate expired"), string::npos);
    EXPECT_NE(problems[0].find("not after"), string::npos);
}

TEST_F(TlsMaterialTests, NotYetValidLeaf)
{
    const auto problems = checkTlsMaterial((fixtures / "future.pem").string(),
                                           (fixtures / "future.key").string(),
                                           "", "");
    ASSERT_EQ(problems.size(), 1);
    EXPECT_NE(problems[0].find("future.pem: certificate not valid yet"), string::npos);
    EXPECT_NE(problems[0].find("not before"), string::npos);
}

TEST_F(TlsMaterialTests, CaFileWithNoCertificate)
{
    const auto problems = checkTlsMaterial((fixtures / "client.pem").string(),
                                           (fixtures / "client.key").string(),
                                           (fixtures / "plain.txt").string(),
                                           "");
    ASSERT_EQ(problems.size(), 1);
    EXPECT_NE(problems[0].find("plain.txt: no PEM CA certificate in the file"), string::npos);
}

TEST_F(TlsMaterialTests, MalformedCrl)
{
    const auto problems = checkTlsMaterial((fixtures / "client.pem").string(),
                                           (fixtures / "client.key").string(),
                                           "",
                                           (fixtures / "plain.txt").string());
    ASSERT_EQ(problems.size(), 1);
    EXPECT_NE(problems[0].find("plain.txt: no PEM certificate revocation list in the file"), string::npos);
}

TEST_F(TlsMaterialTests, ExpiredCrl)
{
    // A CRL signed by the fixture key: last update two hours ago, next update yesterday.
    EVP_PKEY* key = clientKey.get();
    ASSERT_TRUE(key);
    std::unique_ptr<X509_CRL, decltype(&X509_CRL_free)> list(X509_CRL_new(), X509_CRL_free);
    ASSERT_TRUE(list);
    X509_CRL_set_version(list.get(), 1);
    X509_CRL_set_issuer_name(list.get(), X509_get_subject_name(caCertificate.get()));
    std::unique_ptr<ASN1_TIME, decltype(&ASN1_TIME_free)> time(ASN1_TIME_new(), ASN1_TIME_free);
    ASSERT_TRUE(time);
    X509_gmtime_adj(time.get(), -7200);
    X509_CRL_set1_lastUpdate(list.get(), time.get());
    X509_gmtime_adj(time.get(), -86400); // from last update: next update was yesterday.
    X509_CRL_set1_nextUpdate(list.get(), time.get());
    ASSERT_GT(X509_CRL_sign(list.get(), key, EVP_sha256()), 0);

    const auto crlPath = writeCrl("expired-crl.pem", list.get());
    const auto problems = checkTlsMaterial((fixtures / "client.pem").string(),
                                           (fixtures / "client.key").string(), "", crlPath);
    ASSERT_EQ(problems.size(), 1);
    EXPECT_NE(problems[0].find("expired-crl.pem: certificate revocation list expired"), string::npos);
    EXPECT_NE(problems[0].find("next update"), string::npos);
}

TEST_F(TlsMaterialTests, CrlWithoutDates)
{
    // A CRL with a lastUpdate but no nextUpdate. OpenSSL 3.6's template makes lastUpdate a
    // required field and its encoder refuses a CRL without one, so the reachable "update time
    // missing" file is one whose next update was never set: build the CRL with both dates,
    // sign it, then strip the nextUpdate from the DER by hand.
    EVP_PKEY* key = clientKey.get();
    ASSERT_TRUE(key);
    std::unique_ptr<X509_CRL, decltype(&X509_CRL_free)> list(X509_CRL_new(), X509_CRL_free);
    ASSERT_TRUE(list);
    X509_CRL_set_version(list.get(), 1);
    X509_CRL_set_issuer_name(list.get(), X509_get_subject_name(caCertificate.get()));
    std::unique_ptr<ASN1_TIME, decltype(&ASN1_TIME_free)> time(ASN1_TIME_new(), ASN1_TIME_free);
    ASSERT_TRUE(time);
    X509_gmtime_adj(time.get(), -7200);
    X509_CRL_set1_lastUpdate(list.get(), time.get());
    X509_gmtime_adj(time.get(), -86400);
    X509_CRL_set1_nextUpdate(list.get(), time.get());
    ASSERT_GT(X509_CRL_sign(list.get(), key, EVP_sha256()), 0);

    const auto crlPath = stripNextUpdate("no-dates-crl.pem", list.get(), key);
    ASSERT_FALSE(crlPath.empty());
    const auto problems = checkTlsMaterial((fixtures / "client.pem").string(),
                                          (fixtures / "client.key").string(), "", crlPath);
    ASSERT_EQ(problems.size(), 1);
    EXPECT_NE(problems[0].find("no-dates-crl.pem: certificate revocation list update time missing"),
              string::npos);
}