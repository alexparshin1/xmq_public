/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

// Small crypto and encoding helpers shared by the demo authentication extension and its CLI.
// Demo code: only the primitives the two SCRAM-SHA-256 and HMAC-SHA256 exchanges need.

#pragma once

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>

#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>

namespace demo_auth {

inline std::string sha256(const std::string_view data)
{
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int  length = 0;
    if (EVP_Digest(data.empty() ? "" : data.data(), data.size(), digest, &length,
                   EVP_sha256(), nullptr) != 1)
    {
        throw std::runtime_error("SHA-256 failed");
    }
    return std::string(reinterpret_cast<const char*>(digest), length);
}

inline std::string hmacSha256(const std::string_view key, const std::string_view data)
{
    unsigned char out[EVP_MAX_MD_SIZE];
    size_t        outLength = 0;
    if (EVP_Q_mac(nullptr, "HMAC", nullptr, "SHA256", nullptr,
                  key.empty() ? "" : key.data(), key.size(),
                  reinterpret_cast<const unsigned char*>(data.empty() ? "" : data.data()), data.size(),
                  out, sizeof(out), &outLength) == nullptr)
    {
        throw std::runtime_error("HMAC-SHA256 failed");
    }
    return std::string(reinterpret_cast<const char*>(out), outLength);
}

inline std::string pbkdf2Sha256(const std::string_view password, const std::string_view salt,
                                const int iterations, const size_t length = 32)
{
    std::string out(length, '\0');
    if (PKCS5_PBKDF2_HMAC(password.empty() ? "" : password.data(),
                          static_cast<int>(password.size()),
                          reinterpret_cast<const unsigned char*>(salt.empty() ? "" : salt.data()),
                          static_cast<int>(salt.size()), iterations, EVP_sha256(),
                          static_cast<int>(length), reinterpret_cast<unsigned char*>(out.data())) != 1)
    {
        throw std::runtime_error("PBKDF2-HMAC-SHA256 failed");
    }
    return out;
}

inline std::string randomBytes(const size_t count)
{
    std::string out(count, '\0');
    if (RAND_bytes(reinterpret_cast<unsigned char*>(out.data()), static_cast<int>(count)) != 1)
    {
        throw std::runtime_error("random bytes could not be generated");
    }
    return out;
}

inline bool constantTimeEquals(const std::string_view left, const std::string_view right)
{
    return left.size() == right.size() &&
           CRYPTO_memcmp(left.data(), right.data(), left.size()) == 0;
}

inline std::string xorBytes(const std::string_view left, const std::string_view right)
{
    if (left.size() != right.size())
    {
        throw std::runtime_error("xor length mismatch");
    }
    std::string out(left.size(), '\0');
    for (size_t i = 0; i < left.size(); ++i)
    {
        out[i] = static_cast<char>(static_cast<unsigned char>(left[i]) ^
                                   static_cast<unsigned char>(right[i]));
    }
    return out;
}

inline std::string base64Encode(const std::string_view bytes)
{
    static constexpr char alphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((bytes.size() + 2) / 3 * 4);
    for (size_t i = 0; i < bytes.size(); i += 3)
    {
        const auto b0 = static_cast<unsigned char>(bytes[i]);
        const auto b1 = i + 1 < bytes.size() ? static_cast<unsigned char>(bytes[i + 1]) : 0;
        const auto b2 = i + 2 < bytes.size() ? static_cast<unsigned char>(bytes[i + 2]) : 0;
        const auto triple = (static_cast<uint32_t>(b0) << 16) |
                            (static_cast<uint32_t>(b1) << 8) | b2;
        out.push_back(alphabet[(triple >> 18) & 63]);
        out.push_back(alphabet[(triple >> 12) & 63]);
        out.push_back(i + 1 < bytes.size() ? alphabet[(triple >> 6) & 63] : '=');
        out.push_back(i + 2 < bytes.size() ? alphabet[triple & 63] : '=');
    }
    return out;
}

inline bool base64Decode(const std::string_view text, std::string& out)
{
    out.clear();
    if (text.size() % 4 != 0)
    {
        return false;
    }
    const auto value = [](const char c) -> int
    {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    for (size_t i = 0; i < text.size(); i += 4)
    {
        const int a = value(text[i]);
        const int b = value(text[i + 1]);
        const int c = text[i + 2] == '=' ? 0 : value(text[i + 2]);
        const int d = text[i + 3] == '=' ? 0 : value(text[i + 3]);
        if (a < 0 || b < 0 || c < 0 || d < 0)
        {
            return false;
        }
        if (text[i + 2] == '=' && text[i + 3] != '=')
        {
            return false;
        }
        const auto triple = (static_cast<uint32_t>(a) << 18) | (static_cast<uint32_t>(b) << 12) |
                            (static_cast<uint32_t>(c) << 6) | static_cast<uint32_t>(d);
        out.push_back(static_cast<char>((triple >> 16) & 0xFF));
        if (text[i + 2] != '=') out.push_back(static_cast<char>((triple >> 8) & 0xFF));
        if (text[i + 3] != '=') out.push_back(static_cast<char>(triple & 0xFF));
    }
    return true;
}

inline std::string hexEncode(const std::string_view bytes)
{
    static constexpr char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const auto ch: bytes)
    {
        const auto byte = static_cast<unsigned char>(ch);
        out.push_back(digits[byte >> 4]);
        out.push_back(digits[byte & 0x0F]);
    }
    return out;
}

inline bool hexDecode(const std::string_view text, std::string& out)
{
    out.clear();
    if (text.size() % 2 != 0)
    {
        return false;
    }
    const auto value = [](const char c) -> int
    {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    out.reserve(text.size() / 2);
    for (size_t i = 0; i < text.size(); i += 2)
    {
        const int high = value(text[i]);
        const int low = value(text[i + 1]);
        if (high < 0 || low < 0)
        {
            return false;
        }
        out.push_back(static_cast<char>((high << 4) | low));
    }
    return true;
}

} // namespace demo_auth
