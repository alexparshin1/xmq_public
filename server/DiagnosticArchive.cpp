/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "DiagnosticArchive.h"
#include "common/ZipArchive.h"

#include <algorithm>
#include <fstream>

using namespace std;

namespace xmq {

string buildDiagnosticZip(const vector<DiagnosticFile>& files)
{
    vector<ZipEntry> entries;
    entries.reserve(files.size());
    for (const auto& file: files)
    {
        entries.push_back({file.path, file.content});
    }
    return buildZipArchive(entries, false);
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
