/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "DiagnosticArchive.h"

#include <zlib.h>

#include <algorithm>
#include <ctime>
#include <fstream>
#include <limits>

using namespace std;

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

} // namespace

string buildDiagnosticZip(const vector<DiagnosticFile>& files)
{
    struct CentralEntry
    {
        string   name;
        string   content;
        uint32_t crc {0};
        uint32_t offset {0};
    };

    uint16_t time = 0;
    uint16_t date = 0;
    dosTimeDate(time, date);

    string                    zip;
    vector<CentralEntry>      entries;
    entries.reserve(files.size());
    constexpr uint16_t utf8Flag = 0x0800;

    for (const auto& file: files)
    {
        const auto name = safeName(file.path);
        if (name.empty())
        {
            continue;
        }
        const auto size = static_cast<uint32_t>(
            min<size_t>(file.content.size(), numeric_limits<uint32_t>::max()));
        uLong crc = crc32(0L, Z_NULL, 0);
        crc = crc32(crc, reinterpret_cast<const Bytef*>(file.content.data()), static_cast<uInt>(size));

        const auto offset = static_cast<uint32_t>(zip.size());
        put32(zip, 0x04034b50); // local file header
        put16(zip, 20);          // version needed
        put16(zip, utf8Flag);
        put16(zip, 0);           // stored
        put16(zip, time);
        put16(zip, date);
        put32(zip, static_cast<uint32_t>(crc));
        put32(zip, size);
        put32(zip, size);
        put16(zip, static_cast<uint16_t>(name.size()));
        put16(zip, 0);           // extra length
        zip.append(name);
        zip.append(file.content.data(), size);

        entries.push_back({name, file.content, static_cast<uint32_t>(crc), offset});
    }

    const auto centralStart = static_cast<uint32_t>(zip.size());
    for (const auto& entry: entries)
    {
        const auto size = static_cast<uint32_t>(
            min<size_t>(entry.content.size(), numeric_limits<uint32_t>::max()));
        put32(zip, 0x02014b50); // central directory header
        put16(zip, 20);          // version made by
        put16(zip, 20);          // version needed
        put16(zip, utf8Flag);
        put16(zip, 0);           // stored
        put16(zip, time);
        put16(zip, date);
        put32(zip, entry.crc);
        put32(zip, size);
        put32(zip, size);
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
    put16(zip, static_cast<uint16_t>(entries.size()));
    put16(zip, static_cast<uint16_t>(entries.size()));
    put32(zip, centralSize);
    put32(zip, centralStart);
    put16(zip, 0);           // comment length
    return zip;
}

string readDiagnosticFileTail(const std::filesystem::path& path, const size_t maxBytes)
{
    ifstream input(path, ios::binary | ios::ate);
    if (!input)
    {
        return {};
    }
    const auto total = input.tellg();
    if (total <= 0)
    {
        return {};
    }
    const auto totalSize = static_cast<unsigned long long>(total);
    const auto bytes = min<unsigned long long>(totalSize, maxBytes);
    const auto start = totalSize - bytes;
    input.seekg(static_cast<streamoff>(start));
    string content(static_cast<size_t>(bytes), '\0');
    input.read(content.data(), static_cast<streamsize>(content.size()));
    content.resize(static_cast<size_t>(input.gcount()));
    if (start > 0)
    {
        const auto newline = content.find('\n');
        if (newline != string::npos)
        {
            content.erase(0, newline + 1);
        }
    }
    return content;
}

} // namespace xmq
