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

/// Check the values the settings editor is about to save. One problem per entry, each naming the
/// setting and what is wrong with it; empty when every known value is usable.
[[nodiscard]] std::vector<std::string> validateServerSettings(const std::map<std::string, std::string>& settings);

/// Create the settings file with the default variable set when it is missing or empty, and seed
/// it with mode 600. @return the file's path; an empty path when the directory could not be
/// created.
[[nodiscard]] std::filesystem::path seedServerSettings();

/// One settings row in the F6 editor.
struct SettingRow
{
    std::string name;
    std::string value;
    bool operator==(const SettingRow&) const = default;
};

enum class SettingsAction
{
    Cancelled,
    Saved,
};

/// The F6 Settings editor over ~/.config/xmq/xmq_runner/xmq_scn.settings: a list of NAME value rows,
/// values edited inline as soon as the row is focused, names with F4 (or right after F3 add),
/// Tab/Shift+Tab moving between rows. The file holds named profiles - "Default" is always
/// present and cannot be deleted - with the current one chosen by the profile bar on the first
/// line: Left/Right switch to the neighbouring profile at once (the rows show that profile's
/// values; unsaved changes ask first, as leaving does), Enter returns to the rows, F5 adds a
/// profile (a copy of the active one), F6 deletes the pending one with confirmation. The file
/// is written as JSON with mode 600 when the person confirms the save in the Confirmation
/// popup on leave - Esc or F10 asks first when the rows or the profile list changed since the
/// editor opened; a profile switch alone is saved on leave without asking so the next entry
/// opens the profile picked. A refused save or a parse error keeps the editor open and shows
/// the message.
[[nodiscard]] SettingsAction editServerSettings(bool reportToShell = true);

/// The path the settings editor reports when it writes, for the F6 save message.
[[nodiscard]] std::string settingsPathText();

} // namespace stand