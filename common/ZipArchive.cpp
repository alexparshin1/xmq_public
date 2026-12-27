/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "ZipArchive.h"

#include <sptk5/Exception.h>

#include <zlib.h>

#include <algorithm>
#include <cstdint>
#include <ctime>
#include <limits>

using namespace std;
using namespace sptk;

namespace xmq {

namespace {

void put16(string& out, const uint16_t value)
{
    out.push_back(static_cast<char>(value & 0xff));
    out.push_back(static_cast<char>((value >> 8) & 0xff));
}

void put32(string& out, const uint32_t value)
{
    out.push_back(static_cast<char>(value & 0xff));
    out.push_back(static_cast<char>((value >> 8) & 0xff));
    out.push_back(static_cast<char>((value >> 16) & 0xff));
    out.push_back(static_cast<char>((value >> 24) & 0xff));
}

uint16_t read16(const string_view data, const size_t offset)
{
    if (offset + 2 > data.size())
    {
        throw Exception("ZIP archive is truncated.");
    }
    return static_cast<uint16_t>(static_cast<unsigned char>(data[offset]) |
                                 static_cast<unsigned char>(data[offset + 1]) << 8);
}

uint32_t read32(const string_view data, const size_t offset)
{
    if (offset + 4 > data.size())
    {
        throw Exception("ZIP archive is truncated.");
    }
    return static_cast<uint32_t>(static_cast<unsigned char>(data[offset]) |
                                 static_cast<unsigned char>(data[offset + 1]) << 8 |
                                 static_cast<unsigned char>(data[offset + 2]) << 16 |
                                 static_cast<unsigned char>(data[offset + 3]) << 24);
}

void dosTimeDate(uint16_t& dosTimeValue, uint16_t& date)
{
    const auto now = std::time(nullptr);
    tm local {};
#ifdef _WIN32
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    dosTimeValue = static_cast<uint16_t>(((local.tm_hour & 0x1f) << 11) |
                                         ((local.tm_min & 0x3f) << 5) |
                                         ((local.tm_sec / 2) & 0x1f));
    date = static_cast<uint16_t>((((local.tm_year - 80) & 0x7f) << 9) |
                                 (((local.tm_mon + 1) & 0x0f) << 5) |
                                 (local.tm_mday & 0x1f));
}

string safeName(const string& path)
{
    string result = path;
    while (!result.empty() && (result.front() == '/' || result.front() == '\\'))
    {
        result.erase(result.begin());
    }
    return result;
}

string deflateContent(const string& content)
{
    if (content.empty())
    {
        return {};
    }
    z_stream stream {};
    if (deflateInit2(&stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8,
                     Z_DEFAULT_STRATEGY) != Z_OK)
    {
        throw Exception("ZIP deflate could not be initialised");
    }
    stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(content.data()));
    stream.avail_in = static_cast<uInt>(content.size());
    string compressed;
    compressed.resize(deflateBound(&stream, static_cast<uLong>(content.size())));
    stream.next_out = reinterpret_cast<Bytef*>(compressed.data());
    stream.avail_out = static_cast<uInt>(compressed.size());
    const auto result = deflate(&stream, Z_FINISH);
    const auto written = stream.total_out;
    deflateEnd(&stream);
    if (result != Z_STREAM_END)
    {
        throw Exception("ZIP deflate failed with code " + to_string(result));
    }
    compressed.resize(written);
    return compressed;
}

string inflateContent(const string_view compressed, const size_t uncompressedSize)
{
    if (uncompressedSize == 0)
    {
        return {};
    }
    z_stream stream {};
    if (inflateInit2(&stream, -MAX_WBITS) != Z_OK)
    {
        throw Exception("ZIP inflate could not be initialised");
    }
    stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(compressed.data()));
    stream.avail_in = static_cast<uInt>(compressed.size());
    string content(uncompressedSize, '\0');
    stream.next_out = reinterpret_cast<Bytef*>(content.data());
    stream.avail_out = static_cast<uInt>(content.size());
    const auto result = inflate(&stream, Z_FINISH);
    const auto written = stream.total_out;
    inflateEnd(&stream);
    if (result != Z_STREAM_END || written != uncompressedSize)
    {
        throw Exception("ZIP entry could not be inflated");
    }
    return content;
}

uint32_t crcOf(const string& content)
{
    auto crc = crc32(0L, Z_NULL, 0);
    crc = crc32(crc, reinterpret_cast<const Bytef*>(content.data()),
                static_cast<uInt>(min<size_t>(content.size(), numeric_limits<uint32_t>::max())));
    return static_cast<uint32_t>(crc);
}

} // namespace

string buildZipArchive(const vector<ZipEntry>& entries, const bool compress)
{
    struct CentralEntry
    {
        string   name;
        uint16_t method {0};
        uint32_t crc {0};
        uint32_t compressedSize {0};
        uint32_t uncompressedSize {0};
        uint32_t offset {0};
    };

    uint16_t time = 0;
    uint16_t date = 0;
    dosTimeDate(time, date);

    string               zip;
    vector<CentralEntry> central;
    central.reserve(entries.size());
    constexpr uint16_t utf8Flag = 0x0800;

    for (const auto& entry: entries)
    {
        const auto name = safeName(entry.path);
        if (name.empty())
        {
            continue;
        }
        const auto size = static_cast<uint32_t>(
            min<size_t>(entry.content.size(), numeric_limits<uint32_t>::max()));
        const auto crc = crcOf(entry.content);
        auto       stored = entry.content;
        auto       method = uint16_t {0};
        if (compress && !stored.empty())
        {
            auto compressed = deflateContent(stored);
            if (compressed.size() < stored.size())
            {
                stored = std::move(compressed);
                method = 8;
            }
        }
        const auto offset = static_cast<uint32_t>(zip.size());
        put32(zip, 0x04034b50); // local file header
        put16(zip, method == 8 ? 20 : 20); // version needed (2.0 handles both)
        put16(zip, utf8Flag);
        put16(zip, method);
        put16(zip, time);
        put16(zip, date);
        put32(zip, crc);
        put32(zip, static_cast<uint32_t>(stored.size()));
        put32(zip, size);
        put16(zip, static_cast<uint16_t>(name.size()));
        put16(zip, 0);           // extra length
        zip.append(name);
        zip.append(stored.data(), stored.size());

        central.push_back({name, method, crc, static_cast<uint32_t>(stored.size()), size, offset});
    }

    const auto centralStart = static_cast<uint32_t>(zip.size());
    for (const auto& entry: central)
    {
        put32(zip, 0x02014b50); // central directory header
        put16(zip, 20);          // version made by
        put16(zip, 20);          // version needed
        put16(zip, utf8Flag);
        put16(zip, entry.method);
        put16(zip, time);
        put16(zip, date);
        put32(zip, entry.crc);
        put32(zip, entry.compressedSize);
        put32(zip, entry.uncompressedSize);
        put16(zip, static_cast<uint16_t>(entry.name.size()));
        put16(zip, 0);           // extra length
        put16(zip, 0);           // comment length
        put16(zip, 0);           // disk number
        put16(zip, 0);           // internal attributes
        put32(zip, 0);           // external attributes
        put32(zip, entry.offset);
        zip.append(entry.name);
    }
    const auto centralSize = static_cast<uint32_t>(zip.size()) - centralStart;

    put32(zip, 0x06054b50); // end of central directory
    put16(zip, 0);           // disk number
    put16(zip, 0);           // central directory disk
    put16(zip, static_cast<uint16_t>(central.size()));
    put16(zip, static_cast<uint16_t>(central.size()));
    put32(zip, centralSize);
    put32(zip, centralStart);
    put16(zip, 0);           // comment length
    return zip;
}

vector<ZipEntry> extractZipArchive(const string_view archive)
{
    if (archive.size() < 22)
    {
        throw Exception("ZIP archive is too short: " + to_string(archive.size()) + " bytes");
    }
    // The end record is last, or followed only by a comment of at most 65535 bytes. Search from
    // the end so an archive with a comment still opens.
    const auto searchStart = archive.size() > 65557 ? archive.size() - 65557 : size_t {0};
    size_t     endOffset = string_view::npos;
    for (auto offset = archive.size() - 22; offset + 4 <= archive.size(); --offset)
    {
        if (read32(archive, offset) == 0x06054b50U)
        {
            endOffset = offset;
            break;
        }
        if (offset == searchStart)
        {
            break;
        }
    }
    if (endOffset == string_view::npos)
    {
        throw Exception("ZIP archive has no end-of-central-directory record");
    }
    const auto entryCount = read16(archive, endOffset + 10);
    const auto centralSize = read32(archive, endOffset + 12);
    const auto centralOffset = read32(archive, endOffset + 16);
    if (static_cast<size_t>(centralOffset) + centralSize > endOffset)
    {
        throw Exception("ZIP archive central directory is out of range");
    }

    vector<ZipEntry> entries;
    entries.reserve(entryCount);
    size_t position = centralOffset;
    for (uint16_t index = 0; index < entryCount; ++index)
    {
        if (position + 46 > archive.size() || read32(archive, position) != 0x02014b50U)
        {
            throw Exception("ZIP central directory entry " + to_string(index) + " is malformed");
        }
        const auto method = read16(archive, position + 10);
        const auto crc = read32(archive, position + 16);
        const auto compressedSize = read32(archive, position + 20);
        const auto uncompressedSize = read32(archive, position + 24);
        const auto nameLength = read16(archive, position + 28);
        const auto extraLength = read16(archive, position + 30);
        const auto commentLength = read16(archive, position + 32);
        const auto localOffset = read32(archive, position + 42);
        if (position + 46 + nameLength + extraLength + commentLength > archive.size())
        {
            throw Exception("ZIP central directory entry is truncated");
        }
        const string name(archive.substr(position + 46, nameLength));
        position += 46 + nameLength + extraLength + commentLength;

        if (localOffset + 30 > archive.size() || read32(archive, localOffset) != 0x04034b50U)
        {
            throw Exception("ZIP local header for '" + name + "' is malformed");
        }
        const auto localNameLength = read16(archive, localOffset + 26);
        const auto localExtraLength = read16(archive, localOffset + 28);
        const auto dataOffset = static_cast<size_t>(localOffset) + 30 + localNameLength + localExtraLength;
        if (dataOffset + compressedSize > archive.size())
        {
            throw Exception("ZIP entry '" + name + "' is truncated");
        }
        const string_view compressed(archive.substr(dataOffset, compressedSize));
        string            content;
        if (method == 0)
        {
            content.assign(compressed);
        }
        else if (method == 8)
        {
            try
            {
                content = inflateContent(compressed, uncompressedSize);
            }
            catch (const Exception& error)
            {
                throw Exception("ZIP entry '" + name + "': " + error.message().c_str());
            }
        }
        else
        {
            throw Exception("ZIP entry '" + name + "' uses unsupported compression method " + to_string(method));
        }
        if (crcOf(content) != crc)
        {
            throw Exception("ZIP entry '" + name + "' failed its CRC check");
        }
        entries.push_back({name, std::move(content)});
    }
    return entries;
}

} // namespace xmq
