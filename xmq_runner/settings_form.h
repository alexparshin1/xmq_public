/*
╔══════════════════════════════════════════════════════════════════════════════╗
║                       XMQ Message Queue                                      ║
║  copyright            © 1999-2026 by Alexey Parshin                          ║
║  email                alexeyp@gmail.com                                      ║
╚══════════════════════════════════════════════════════════════════════════════╝
*/

#pragma once

#include "ServerSettings.h"  // brings sptk::xdoc, sptk::Exception

#include <filesystem>
#include <string>
#include <vector>

namespace stand {

/// The default variable set, seeded into a missing or empty settings file on the runner's first
/// start. PRIMARY_BROKER and PRIMARY_BROKER_TLS are whole-server URIs; the rest are plain strings
/// a scenario references as ${NAME} or ${NAME:-default}. Adding a variable is a one-line change here.
[[nodiscard]] std::map<std::string, std::string> defaultServerSettings();

/// Create the settings file with the default variable set when it is missing or empty, and seed
/// it with mode 600. @return the file's path; an empty path when the directory could not be
/// created.
[[nodiscard]] std::filesystem::path seedServerSettings();

/// One settings row in the F6 editor.
struct SettingRow
{
    std::string name;
    std::string value;
};

enum class SettingsAction
{
    Cancelled,
    Saved,
};

/// The F6 Settings editor over ~/.config/xmq/xmq_scn.settings: a list of NAME value rows,
/// values edited inline as soon as the row is focused, names with F4 (or right after F3 add),
/// Tab/Shift+Tab moving between rows. On save the file is written as JSON with mode 600. On a
/// parse error the editor stays open and shows the message.
[[nodiscard]] SettingsAction editServerSettings(bool reportToShell = true);

/// The path the settings editor reports when it writes, for the F6 save message.
[[nodiscard]] std::string settingsPathText();

} // namespace stand