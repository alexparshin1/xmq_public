/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#pragma once

#include "base/xmq.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace xmq {

struct DiagnosticFile
{
    std::string path;     ///< Relative path inside the archive, forward slashes.
    std::string content;  ///< Bytes of the file.
};

/**
 * @brief Packs diagnostic files into one uncompressed ZIP archive.
 *
 * Stored (method 0) entries with CRC-32, a central directory and an end record: every unzip
 * implementation opens it, and the archive has no dependency beyond zlib's crc32.
 */
[[nodiscard]] XMQ_EXPORT std::string buildDiagnosticZip(const std::vector<DiagnosticFile>& files);

/**
 * @brief Reads the last @p maxBytes of a file, starting at the next whole line when cut.
 */
[[nodiscard]] XMQ_EXPORT std::string readDiagnosticFileTail(const std::filesystem::path& path,
                                                            std::size_t maxBytes);

} // namespace xmq
