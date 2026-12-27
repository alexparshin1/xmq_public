/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#pragma once

#include "base/xmq.h"

#include <string>
#include <string_view>
#include <vector>

namespace xmq {

/**
 * @brief One file inside a ZIP archive.
 */
struct ZipEntry
{
    std::string path;     ///< Relative path inside the archive; leading slashes are removed.
    std::string content;  ///< Uncompressed bytes of the file.
};

/**
 * @brief Packs files into one ZIP archive.
 *
 * When @p compress is true an entry is deflated (method 8) if that makes it smaller, and stored
 * (method 0) otherwise. Every entry carries its CRC-32 and the archive a central directory and end
 * record, so any ZIP reader opens it. False keeps the historical stored-only form.
 */
[[nodiscard]] XMQ_EXPORT std::string buildZipArchive(const std::vector<ZipEntry>& entries,
                                                     bool compress = false);

/**
 * @brief Reads every entry of a ZIP archive made by buildZipArchive().
 *
 * Stored and deflated entries are supported; CRC-32, sizes and structure are checked. Throws
 * sptk::Exception naming the damaged entry or record when the archive cannot be read.
 */
[[nodiscard]] XMQ_EXPORT std::vector<ZipEntry> extractZipArchive(std::string_view archive);

} // namespace xmq
