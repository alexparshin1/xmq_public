#include "settings_form.h"

#include "dialog.h"
#include "frame.h"
#include "run_setup.h"
#include "theme.h"
#include "tui.h"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <sstream>

#include <sys/stat.h>
#if defined(__FreeBSD__)
#include <net/if.h>
#endif

using namespace std;
namespace fs = filesystem;

namespace stand {

map<string, string> defaultServerSettings()
{
    // The seeded set, kept in one place: adding a variable is a one-line change here.
    return {
        {"PRIMARY_BROKER", "test_user:test_password@localhost:1883"},
        {"PRIMARY_BROKER_TLS", "test_user:test_password@localhost:8883"},
        {"PRIMARY_SSH_USER", ""},
        {"PUBLISHER_ID_PREFIX", "publisher-"},
        {"SUBSCRIBER_ID_PREFIX", "subscriber-"},
        {"CLIENT_ID_PREFIX", "client-"},
        {"PROTOCOL_VERSION", "5"},
        {"CONNECTION_RATE", "5000"},
        {"MAX_DURATION_SEC", "600"},
        {"PAYLOAD_SIZE", "16"},
        {"PERSISTENCE_DB_URI", "postgresql://test_user:test_password@localhost:5432"},
        {"CLIENT_NIC", clientInterfaces().empty() ? string {} : clientInterfaces().front()},
        {"CLIENT_SUBNET", "10.1.1"},
        {"CLIENT_FIRST", "150"},
        {"CLIENT_COUNT", "29"},
    };
}

vector<string> validateServerSettings(const map<string, string>& settings)
{
    vector<string> problems;
    const auto valueOf = [&settings](const string& name) -> const string*
    {
        const auto found = settings.find(name);
        return found == settings.end() ? nullptr : &found->second;
    };
    const auto parseInteger = [](const string& text, long long& value)
    {
        if (text.empty())
        {
            return false;
        }
        const auto* begin = text.data();
        const auto* end = begin + text.size();
        const auto [ptr, ec] = from_chars(begin, end, value);
        return ec == errc() && ptr == end;
    };
    const auto validateUri = [&](const string& name)
    {
        const auto* value = valueOf(name);
        if (value == nullptr)
        {
            return;
        }
        try
        {
            (void)xmq::scn::ServerSettings::parseServerUri(*value);
        }
        catch (const sptk::Exception& e)
        {
            problems.push_back(name + ": " + e.message());
        }
    };
    const auto validateInteger = [&](const string& name, const long long minimum, const long long maximum)
    {
        const auto* value = valueOf(name);
        if (value == nullptr)
        {
            return;
        }
        long long number = 0;
        if (!parseInteger(*value, number))
        {
            problems.push_back(name + ": value '" + *value + "' is not an integer");
            return;
        }
        if (number < minimum || number > maximum)
        {
            problems.push_back(name + ": value " + *value + " is outside " + to_string(minimum) + ".." + to_string(maximum));
        }
    };

    validateUri("PRIMARY_BROKER");
    validateUri("PRIMARY_BROKER_TLS");
    // PRIMARY_SSH_USER is optional: empty means ssh runs as the current account, exactly as
    // before it existed. A non-empty value must be a plain account name.
    if (const auto* sshUser = valueOf("PRIMARY_SSH_USER"); sshUser != nullptr && !sshUser->empty())
    {
        const auto valid = all_of(sshUser->begin(), sshUser->end(), [](const unsigned char c)
        {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                   c == '_' || c == '.' || c == '-';
        });
        if (!valid)
        {
            problems.push_back("PRIMARY_SSH_USER: value '" + *sshUser + "' is not a valid account name");
        }
    }
    validateInteger("PROTOCOL_VERSION", 3, 5);
    validateInteger("CONNECTION_RATE", 1, 2147483647);
    validateInteger("MAX_DURATION_SEC", 1, 2147483647);
    validateInteger("PAYLOAD_SIZE", 1, 268435455);

    if (const auto* uri = valueOf("PERSISTENCE_DB_URI"); uri != nullptr && uri->find("://") == string::npos)
    {
        problems.push_back("PERSISTENCE_DB_URI: value '" + *uri + "' has no scheme (expected scheme://...)");
    }
    if (const auto* nic = valueOf("CLIENT_NIC"); nic != nullptr)
    {
        if (nic->empty() || nic->find_first_of(" \t\r\n/") != string::npos || *nic == "." || *nic == "..")
        {
            problems.push_back("CLIENT_NIC: value '" + *nic + "' is not a network interface name");
        }
        else
        {
#if defined(__FreeBSD__)
            if (if_nametoindex(nic->c_str()) == 0)
            {
                problems.push_back("CLIENT_NIC: interface '" + *nic + "' does not exist");
            }
#else
            error_code error;
            const auto path = fs::path("/sys/class/net") / *nic;
            if (fs::is_directory("/sys/class/net", error) && !fs::is_directory(path, error))
            {
                problems.push_back("CLIENT_NIC: interface '" + *nic + "' does not exist (" + path.string() + " is missing)");
            }
#endif
        }
    }
    if (const auto* subnet = valueOf("CLIENT_SUBNET"); subnet != nullptr)
    {
        bool valid = true;
        int  parts = 0;
        size_t start = 0;
        for (const auto& part: [&]()
             {
                 vector<string> items;
                 string item;
                 istringstream stream(*subnet);
                 while (getline(stream, item, '.'))
                 {
                     while (!item.empty() && item.front() == ' ') item.erase(0, 1);
                     while (!item.empty() && item.back() == ' ') item.pop_back();
                     items.push_back(item);
                 }
                 return items;
             }())
        {
            long long number = 0;
            if (!parseInteger(part, number) || number < 0 || number > 255)
            {
                valid = false;
                break;
            }
            ++parts;
        }
        (void)start;
        if (!valid || parts != 3)
        {
            problems.push_back("CLIENT_SUBNET: value '" + *subnet + "' is not three IPv4 octets (for example 10.1.1)");
        }
    }
    const auto firstValue = valueOf("CLIENT_FIRST");
    const auto countValue = valueOf("CLIENT_COUNT");
    long long first = 0;
    long long count = 0;
    if (firstValue != nullptr)
    {
        if (!parseInteger(*firstValue, first) || first < 1 || first > 254)
        {
            problems.push_back("CLIENT_FIRST: value '" + *firstValue + "' is not a host octet in 1..254");
            first = 0;
        }
    }
    if (countValue != nullptr)
    {
        if (!parseInteger(*countValue, count) || count < 1 || count > 254)
        {
            problems.push_back("CLIENT_COUNT: value '" + *countValue + "' is not a count in 1..254");
            count = 0;
        }
    }
    if (first != 0 && count != 0 && first + count - 1 > 254)
    {
        problems.push_back("CLIENT_COUNT: addresses " + *firstValue + ".." + to_string(first + count - 1) +
                           " run past .254");
    }
    return problems;
}

fs::path seedServerSettings()
{
    const auto file = xmq::scn::ServerSettings::settingsFile();
    error_code error;
    if (fs::exists(file, error))
    {
        // A populated file (or a broken one the editor must show) is never overwritten; an
        // empty file - or an empty set of values - is seeded with the defaults.
        try
        {
            if (!xmq::scn::ServerSettings::load(file).empty())
            {
                return file;
            }
        }
        catch (const sptk::Exception&)
        {
            return file;
        }
    }
    if (!fs::exists(file.parent_path(), error))
    {
        fs::create_directories(file.parent_path(), error);
        if (error)
        {
            return {};
        }
    }

    // A missing or empty file is seeded with the defaults in the profiles format.
    xmq::scn::SettingsFile data;
    data.currentProfile = "Default";
    data.profiles.push_back({"Default", defaultServerSettings()});
    try
    {
        xmq::scn::ServerSettings::writeProfiles(file, data);
    }
    catch (const sptk::Exception&)
    {
        return {};
    }
    return file;
}

string settingsPathText()
{
    return xmq::scn::ServerSettings::settingsFile().string();
}

namespace {

// One profile in the editor: its name and its rows, kept as an ordered list so the file keeps
// the order the person sees.
struct ProfileState
{
    std::string name;
    vector<SettingRow> rows;
    bool operator==(const ProfileState&) const = default;
};

// The editor states that decide dirty() and what "discard" restores: every profile with its
// rows, and which profile is active.
struct EditorSnapshot
{
    vector<ProfileState> profiles;
    size_t current {0};
    bool operator==(const EditorSnapshot&) const = default;
};

class SettingsForm final
{
public:
    SettingsForm()
    {
        // A parse error is shown, not fatal: the person can fix the profile list here and
        // overwrite the file with the fixed rows.
        const auto error = load();
        if (!error.empty())
        {
            m_problems.push_back(error);
        }
        focusRow(0);
        // The profile bar is the first widget on the screen: the person sees the active profile
        // first and can move straight to it.
        m_barFocused = true;
        m_pending = m_current;
        m_initial = snapshot();
    }

    SettingsAction run()
    {
        // Leaving the editor asks first: a person who changed rows and then pressed Esc or F10
        // must not lose the change without seeing the question. F10 and Esc both reach tryExit().
        while (!m_done)
        {
            draw();
            const auto press = m_terminal.readKey(200);
            if (tui::Terminal::terminateFlag() != 0)
            {
                return SettingsAction::Cancelled;
            }
            if (m_terminal.takeResized())
            {
                continue;
            }
            if (press.key == tui::Key::F10)
            {
                m_exitRequested = true;
            }
            handle(press);
            if (m_exitRequested)
            {
                if (tryExit())
                {
                    m_done = true;
                }
                m_exitRequested = false;
            }
        }
        return m_saved ? SettingsAction::Saved : SettingsAction::Cancelled;
    }

private:
    /// The current profile: which rows the keyboard moves across.
    vector<SettingRow>& rows()
    {
        return m_profiles[m_current].rows;
    }
    const vector<SettingRow>& rows() const
    {
        return m_profiles[m_current].rows;
    }

    EditorSnapshot snapshot() const
    {
        EditorSnapshot s;
        s.profiles = m_profiles;
        s.current = m_current;
        return s;
    }

    /// Reads the file into m_profiles. @return "" on success, the parse error otherwise.
    string load()
    {
        m_profiles.clear();
        m_current = 0;
        m_pending = 0;
        const auto file = xmq::scn::ServerSettings::settingsFile();
        error_code error;
        if (!fs::exists(file, error))
        {
            m_profiles.push_back({"Default", {}});
            m_savedProfileName = "Default";
            return {}; // A missing file is the empty set, not an error.
        }
        try
        {
            const auto data = xmq::scn::ServerSettings::loadProfiles(file);
            for (const auto& profile: data.profiles)
            {
                ProfileState state;
                state.name = profile.name;
                for (const auto& [name, value]: profile.values)
                {
                    state.rows.push_back({name, value});
                }
                m_profiles.push_back(move(state));
            }
            m_current = 0;
            for (size_t index = 0; index < m_profiles.size(); ++index)
            {
                if (m_profiles[index].name == data.currentProfile)
                {
                    m_current = index;
                    break;
                }
            }
            m_savedProfileName = m_profiles[m_current].name;
            m_pending = m_current;
        }
        catch (const sptk::Exception& e)
        {
            m_profiles.assign(1, {"Default", {}});
            m_current = 0;
            m_pending = 0;
            return e.message();
        }
        return {};
    }

    void draw()
    {
        const auto width = m_terminal.width();
        const auto height = m_terminal.height();

        m_frame.resize(width, height);
        m_frame.clear(theme::desktop);

        const auto left = 1;
        const auto innerWidth = max(30, width - 2);
        const auto contentLeft = left + 2;
        const auto wrapText = [](const string& text, const int columns)
        {
            vector<string> lines;
            istringstream  words(text);
            string         word;
            string         line;
            while (words >> word)
            {
                if (line.empty())
                {
                    line = word;
                }
                else if (tui::Terminal::displayWidth(line) + 1 + tui::Terminal::displayWidth(word) <= columns)
                {
                    line += " " + word;
                }
                else
                {
                    lines.push_back(line);
                    line = word;
                }
            }
            if (!line.empty())
            {
                lines.push_back(line);
            }
            return lines;
        };
        const auto introText =
            "Scenario server variables: NAME/value substituted for ${NAME}; environment values "
            "take precedence. Profiles hold separate NAME/value sets; the list under the title "
            "switches the active one. Changing a value keeps it in memory until you leave: "
            "leaving with changes asks before saving.";
        const auto introLines = wrapText(introText, max(10, innerWidth - 4));
        const auto introTop = 4;
        const auto profileBarTop = 2;
        const bool nicPicker = !rows().empty() && m_cursor < rows().size() &&
                               rows()[m_cursor].name == "CLIENT_NIC" && !m_editingName;
        const auto activeInterfaces = clientInterfaces();
        const auto introExtra = 1;
        const auto contentTop = introTop + static_cast<int>(introLines.size()) + introExtra + 1;
        const auto rowCount = static_cast<int>(rows().size());
        const auto problemRow = contentTop + rowCount;
        const auto bottom = min(height - 1, max(problemRow + static_cast<int>(m_problems.size()) + 1, height - 1));
        const auto listRoom = max(0, bottom - contentTop - 1);

        const auto put = [this](const int row, const int column, const char* color, const string& text)
        {
            m_frame.put(row, column, color, text);
        };
        const auto blank = [](const size_t count)
        {
            return string(count, ' ');
        };
        const auto clip = [](const string& text, const int columns)
        {
            if (columns <= 0)
            {
                return string {};
            }
            int    used = 0;
            size_t at = 0;
            while (at < text.size() && used < columns)
            {
                at += 1;
                while (at < text.size() && (static_cast<unsigned char>(text[at]) & 0xC0) == 0x80)
                {
                    ++at;
                }
                ++used;
            }
            return text.substr(0, at);
        };
        const auto fill = [&](const int row, const int column, const int count, const char* color)
        {
            put(row, column, color, blank(static_cast<size_t>(max(0, count))));
        };

        for (int row = 2; row < bottom; ++row)
        {
            fill(row, left + 1, innerWidth, theme::desktop);
        }

        string topLine {"┌"};
        string bottomLine {"└"};
        const string singleLine {"─"};
        for (int column = 0; column < innerWidth; ++column)
        {
            topLine += singleLine;
            bottomLine += singleLine;
        }
        topLine += "┐";
        bottomLine += "┘";
        put(1, left, theme::frame, topLine);
        put(bottom, left, theme::frame, bottomLine);
        for (int row = 2; row < bottom; ++row)
        {
            put(row, left, theme::frame, "│");
            put(row, left + innerWidth + 1, theme::frame, "│");
        }

        const auto titleText = " Settings " + settingsPathText() + " ";
        put(1, left + 4 + max(0, (innerWidth - 6 - static_cast<int>(titleText.size())) / 2), theme::frameActive,
            clip(titleText, innerWidth - 10));

        const auto labelWidth = labelColumnWidth(innerWidth);

        // The profile bar: one line under the title, the active profile highlighted, every
        // profile shown on it. Focused on entry, by Up from row 0, or by F5.
        drawProfileBar(profileBarTop, contentLeft, innerWidth, labelWidth, clip);

        for (size_t index = 0; index < introLines.size(); ++index)
        {
            put(introTop + static_cast<int>(index), contentLeft, theme::desktop,
                clip(introLines[index], innerWidth - 4));
        }
        {
            string choices;
            for (size_t index = 0; index < activeInterfaces.size(); ++index)
            {
                if (index > 0)
                {
                    choices += ", ";
                }
                choices += activeInterfaces[index];
            }
            if (choices.empty())
            {
                choices = "(none; plug a cable in or connect an interface)";
            }
            put(introTop + static_cast<int>(introLines.size()), contentLeft,
                nicPicker ? theme::dialogAccent : theme::desktop,
                clip("interfaces: " + choices, innerWidth - 4));
        }

        // One row per variable, laid out like the ordinary form: the name column is padded to
        // the longest variable name and stays on the form's desktop background; the value has
        // the input/selection colours. The value being edited scrolls horizontally so the caret
        // stays on screen.
        const auto rowLeft = contentLeft + 1;
        const auto rowWidth = max(1, innerWidth - 4);
        const auto gapWidth = 1;
        // The label column is shared with the profile bar and computed once, above.
        const auto valueLeft = rowLeft + labelWidth + gapWidth;
        const auto valueWidth = max(1, rowWidth - labelWidth - gapWidth);
        const auto textOffset = [](const string& text, const int columns)
        {
            int    used = 0;
            size_t at = 0;
            while (at < text.size() && used < columns)
            {
                at += 1;
                while (at < text.size() && (static_cast<unsigned char>(text[at]) & 0xC0) == 0x80)
                {
                    ++at;
                }
                ++used;
            }
            return at;
        };

        const auto first = static_cast<size_t>(max(0, m_cursor >= static_cast<size_t>(listRoom)
                                                       ? static_cast<int>(m_cursor) - listRoom + 1
                                                       : 0));
        int caretRow = contentTop;
        int caretColumn = rowLeft;
        bool caretVisible = true;
        for (int index = 0; index < listRoom && first + static_cast<size_t>(index) < rows().size(); ++index)
        {
            const auto row = contentTop + index;
            const auto& setting = rows()[first + static_cast<size_t>(index)];
            const bool  selected = first + static_cast<size_t>(index) == m_cursor;
            // The profile bar owns the active-input colour while it has focus (including while
            // naming a new profile); the cursor's row underneath is only the row the keyboard
            // returns to, not a second active field.
            const bool  active = selected && !m_barFocused && !m_addingProfile;
            const bool  editingName = active && m_editingName;

            if (editingName)
            {
                const auto caretPos = tui::Terminal::displayWidth(setting.name.substr(0, m_nameCursor));
                const auto start = tui::Terminal::displayWidth(setting.name) > labelWidth
                    ? max(0, caretPos - labelWidth + 1)
                    : 0;
                const auto shown = clip(setting.name.substr(textOffset(setting.name, start)), labelWidth);
                put(row, rowLeft, theme::inputActive,
                    shown + blank(static_cast<size_t>(max(0, labelWidth - tui::Terminal::displayWidth(shown)))));
                caretRow = row;
                caretColumn = rowLeft + (caretPos - start);
            }
            else
            {
                const auto shown = clip(setting.name, labelWidth);
                put(row, rowLeft, theme::desktop,
                    shown + blank(static_cast<size_t>(max(0, labelWidth - tui::Terminal::displayWidth(shown)))));
            }
            put(row, rowLeft + labelWidth, theme::desktop, " ");

            string shownValue;
            const bool settingNickPicker = active && !m_editingName && setting.name == "CLIENT_NIC";
            if (settingNickPicker)
            {
                shownValue = setting.value.empty() ? "(none)" : "< " + setting.value + " >";
                caretVisible = false;
            }
            else if (active && !m_editingName)
            {
                const auto caretPos = tui::Terminal::displayWidth(setting.value.substr(0, m_valueCursor));
                const auto start = max(0, caretPos - max(0, valueWidth - 1));
                shownValue = clip(setting.value.substr(textOffset(setting.value, start)), valueWidth);
                caretRow = row;
                caretColumn = valueLeft + (caretPos - start);
            }
            else
            {
                shownValue = clip(setting.value, valueWidth);
            }
            put(row, valueLeft, active ? theme::inputActive : theme::input,
                shownValue + blank(static_cast<size_t>(max(0, valueWidth - tui::Terminal::displayWidth(shownValue)))));
        }

        // Problems: the parse error, then anything a save refused.
        for (size_t index = 0; index < m_problems.size() && problemRow + static_cast<int>(index) < bottom; ++index)
        {
            const auto text = clip(m_problems[index], innerWidth - 6);
            put(problemRow + static_cast<int>(index), contentLeft, theme::warningDesktop,
                " ! " + text + blank(static_cast<size_t>(max(0, innerWidth - 6 - tui::Terminal::displayWidth(text)))));
        }
        if (!m_notice.empty() && problemRow + static_cast<int>(m_problems.size()) < bottom)
        {
            const auto text = clip(m_notice, innerWidth - 6);
            const auto row = problemRow + static_cast<int>(m_problems.size());
            put(row, contentLeft, theme::desktop,
                " ~ " + text + blank(static_cast<size_t>(max(0, innerWidth - 6 - tui::Terminal::displayWidth(text)))));
        }

        fill(height, 1, width, theme::status);
        if (m_barFocused)
        {
            tui::putMarked(m_frame, height, 2, theme::status, theme::statusKey,
                           "~←/→~ Profiles  ~Enter~ Switch  ~Esc~ Rows  ~F5~ Add Profile  ~F6~ Delete Profile  ~F10~ Leave");
        }
        else if (nicPicker)
        {
            tui::putMarked(m_frame, height, 2, theme::status, theme::statusKey,
                           "~←/→~ Choose   ~↑↓/Tab/Shift+Tab~ Rows  ~Esc~ Leave");
        }
        else
        {
            tui::putMarked(m_frame, height, 2, theme::status, theme::statusKey,
                           "~↑↓/Tab/Shift+Tab~ Rows  ~F3~ Add  ~F4~ Name  ~F5~ Add Profile  ~F6~ Delete Profile  ~F8~ Delete  ~F10~ Leave");
        }

        m_frame.flush();

        if (m_addingProfile)
        {
            const auto labelWidth = labelColumnWidth(innerWidth);
            m_terminal.moveTo(profileBarTop, contentLeft + 1 + labelWidth + 1 +
                              tui::Terminal::displayWidth(m_newName));
            m_terminal.write("\033[?25h");
        }
        else if (!rows().empty() && listRoom > 0 && caretVisible && !m_barFocused)
        {
            m_terminal.moveTo(caretRow, caretColumn);
            m_terminal.write("\033[?25h");
        }
        else
        {
            m_terminal.write("\033[?25l");
        }
    }

    /// The profile bar: "Current Profile:" in the shared label column and the shown profile
    /// in the same value column the rows use, in the same colors. The pending profile is shown
    /// while the bar is focused (Left/Right move it, Enter switches); the active profile otherwise.
    void drawProfileBar(const int row, const int contentLeft, const int innerWidth,
                        const int labelWidth,
                        const function<string(const string&, int)>& clip)
    {
        const auto rowLeft = contentLeft + 1;
        const auto rowWidth = max(1, innerWidth - 4);
        const auto valueLeft = rowLeft + labelWidth + 1;
        const auto valueWidth = max(1, rowWidth - labelWidth - 1);
        const auto blank = [](const size_t count)
        {
            return string(count, ' ');
        };
        const auto label = clip("Current Profile:", labelWidth);
        m_frame.put(row, rowLeft, theme::desktop,
                    label + blank(static_cast<size_t>(max(0, labelWidth - tui::Terminal::displayWidth(label)))));
        if (m_addingProfile)
        {
            const auto shown = clip(m_newName + " ", valueWidth);
            m_frame.put(row, valueLeft, theme::inputActive,
                        shown + blank(static_cast<size_t>(max(0, valueWidth - tui::Terminal::displayWidth(shown)))));
            return;
        }
        const auto& name = m_barFocused ? m_profiles[m_pending].name : m_profiles[m_current].name;
        const auto shown = name.empty() ? "(none)" : clip("< " + name + " >", valueWidth);
        m_frame.put(row, valueLeft, m_barFocused ? theme::inputActive : theme::input,
                    shown + blank(static_cast<size_t>(max(0, valueWidth - tui::Terminal::displayWidth(shown)))));
    }

    /// The label column width shared by the profile bar and the rows: the widest loaded
    /// variable name and the bar's label, clamped so the value keeps room.
    int labelColumnWidth(const int innerWidth) const
    {
        const auto rowWidth = max(1, innerWidth - 4);
        int labelWidth = tui::Terminal::displayWidth("Current Profile:");
        for (const auto& setting: rows())
        {
            labelWidth = max(labelWidth, tui::Terminal::displayWidth(setting.name));
        }
        return min(labelWidth, max(1, rowWidth - 1 - 8));
    }

    void focusRow(const size_t index)
    {
        if (rows().empty())
        {
            m_cursor = 0;
            m_valueCursor = 0;
            m_editingName = false;
            m_editBackup.clear();
            return;
        }
        m_cursor = min(index, rows().size() - 1);
        m_editingName = false;
        m_valueCursor = rows()[m_cursor].value.size();
        m_editBackup = rows()[m_cursor].value;
    }

    void startNameEdit()
    {
        if (rows().empty())
        {
            return;
        }
        m_editingName = true;
        m_nameCursor = rows()[m_cursor].name.size();
        m_nameBackup = rows()[m_cursor].name;
    }

    bool finishNameEdit()
    {
        if (!m_editingName)
        {
            return true;
        }
        if (rows()[m_cursor].name.empty())
        {
            m_problems.assign(1, "a variable name cannot be empty");
            return false;
        }
        m_editingName = false;
        m_problems.clear();
        return true;
    }

    void addRow()
    {
        rows().push_back({"", ""});
        m_cursor = rows().size() - 1;
        m_editingName = true;
        m_nameCursor = 0;
        m_nameBackup.clear();
        m_valueCursor = 0;
        m_editBackup.clear();
        m_problems.clear();
    }

    void deleteRow()
    {
        if (rows().empty())
        {
            return;
        }
        rows().erase(rows().begin() + static_cast<long>(m_cursor));
        m_editingName = false;
        focusRow(m_cursor);
    }

    void cycleInterface(string& value, tui::Key direction)
    {
        const auto interfaces = clientInterfaces();
        if (interfaces.empty())
        {
            m_problems.assign(1, "CLIENT_NIC: no active interface to choose");
            return;
        }
        const auto found = find(interfaces.begin(), interfaces.end(), value);
        size_t index = found == interfaces.end()
            ? (direction == tui::Key::Right ? 0 : interfaces.size() - 1)
            : static_cast<size_t>(found - interfaces.begin());
        if (direction == tui::Key::Left)
        {
            index = index == 0 ? interfaces.size() - 1 : index - 1;
        }
        else
        {
            index = index + 1 >= interfaces.size() ? 0 : index + 1;
        }
        value = interfaces[index];
        m_editBackup = value;
        m_valueCursor = value.size();
        m_problems.clear();
    }

    /// Start the inline name entry for a new profile: F5, the bar becomes an input.
    void startAddProfile()
    {
        if (m_addingProfile)
        {
            return;
        }
        m_addingProfile = true;
        m_newName.clear();
        m_newNameCursor = 0;
        m_barFocused = true;
        m_problems.clear();
    }

    /// Accept the new profile's name, or refuse an empty one.
    void commitAddProfile()
    {
        const auto name = m_newName;
        if (name.empty())
        {
            m_problems.assign(1, "profile name cannot be empty");
            return;
        }
        for (const auto& profile: m_profiles)
        {
            if (profile.name == name)
            {
                m_problems.assign(1, "profile '" + name + "' already exists");
                return;
            }
        }
        ProfileState newProfile {name, m_profiles[m_current].rows};
        m_profiles.push_back(move(newProfile));
        m_pending = m_profiles.size() - 1;
        m_current = m_pending;
        m_addingProfile = false;
        m_barFocused = false;
        focusRow(0);
    }

    /// Cancel the inline name entry.
    void cancelAddProfile()
    {
        m_addingProfile = false;
        m_newName.clear();
        m_newNameCursor = 0;
    }

    /// Switch the active profile to `pending`. Unsaved changes ask first, on the same rule as
    /// F10: Save keeps and switches, Discard reverts and switches.
    void switchProfile(const bool keepBarFocus = false)
    {
        const auto targetName = m_profiles[m_pending].name;
        if (m_pending == m_current)
        {
            if (!keepBarFocus)
            {
                m_barFocused = false;
            }
            return;
        }
        if (dirty())
        {
            if (askSaveChanges())
            {
                if (!save(targetName))
                {
                    m_pending = m_current;
                    return; // Refused: stay on the current profile, nothing switched.
                }
            }
            else
            {
                revertCurrentProfile(); // drops the unsaved edits and may erase this profile
            }
        }
        size_t target = 0;
        for (size_t index = 0; index < m_profiles.size(); ++index)
        {
            if (m_profiles[index].name == targetName)
            {
                target = index;
                break;
            }
        }
        m_current = target;
        m_pending = target;
        m_barFocused = keepBarFocus;
        if (!keepBarFocus)
        {
            focusRow(0);
        }
        m_initial = snapshot();
    }

    /// Restore the active profile's rows to the state they were in when the editor opened
    /// (or the last save), dropping the unsaved edits of that profile.
    void revertCurrentProfile()
    {
        const auto& current = m_profiles[m_current];
        for (const auto& initial: m_initial.profiles)
        {
            if (initial.name == current.name)
            {
                m_profiles[m_current] = initial;
                return;
            }
        }
        // The active profile was added since the last save: it disappears entirely.
        m_profiles.erase(m_profiles.begin() + static_cast<long>(m_current));
        m_current = 0;
        for (size_t index = 0; index < m_profiles.size(); ++index)
        {
            if (m_profiles[index].name == "Default")
            {
                m_current = index;
                break;
            }
        }
        m_pending = m_current;
    }

    /// Delete the pending profile after confirmation. The Default profile cannot be deleted.
    void deletePendingProfile()
    {
        const auto target = m_pending;
        const auto& name = m_profiles[target].name;
        if (name == "Default")
        {
            m_problems.assign(1, "the Default profile cannot be deleted");
            return;
        }
        if (!askProfileDelete(name))
        {
            return;
        }
        m_profiles.erase(m_profiles.begin() + static_cast<long>(target));
        if (m_current == target)
        {
            m_current = 0;
            for (size_t index = 0; index < m_profiles.size(); ++index)
            {
                if (m_profiles[index].name == "Default")
                {
                    m_current = index;
                    break;
                }
            }
        }
        else if (m_current > target)
        {
            --m_current;
        }
        if (m_pending > target)
        {
            --m_pending;
        }
        else
        {
            m_pending = m_current;
        }
        m_barFocused = false;
        focusRow(0);
        m_notice = "profile '" + name + "' deleted";
    }

    /// The delete-profile confirmation: [Yes] deletes, [No] keeps. Reuses the same popup rule as
    /// the save confirmation.
    bool askProfileDelete(const string& name)
    {
        const auto width = m_terminal.width();
        const auto height = m_terminal.height();
        const auto boxWidth = min(50, max(28, width - 6));
        const auto boxHeight = 10;
        int selected = 0;
        while (tui::Terminal::terminateFlag() == 0)
        {
            tui::Dialog dialog(m_frame, width, height, boxWidth, boxHeight, " Delete Profile ",
                               {"~Y~es", "No"});
            dialog.line(0, "Delete profile '" + name + "'?");
            dialog.line(1, "Unsaved changes will be lost.");
            dialog.drawButtons(selected);
            m_frame.flush();
            const auto press = m_terminal.readKey(200);
            if (press.key == tui::Key::None)
            {
                continue;
            }
            if (press.key == tui::Key::Left || press.key == tui::Key::Right ||
                press.key == tui::Key::Tab || press.key == tui::Key::BackTab ||
                (press.key == tui::Key::Character && (press.text == " " || press.text == "\t")))
            {
                selected = 1 - selected;
                continue;
            }
            if (press.key == tui::Key::Enter)
            {
                return selected == 0;
            }
            if (press.key == tui::Key::Escape)
            {
                return false;
            }
            if (press.key == tui::Key::Character)
            {
                if (press.text == "y" || press.text == "Y")
                {
                    return true;
                }
                if (press.text == "n" || press.text == "N" || press.text == "c" || press.text == "C")
                {
                    return false;
                }
            }
        }
        return false;
    }

    void handle(const tui::KeyPress& press)
    {
        m_notice.clear();

        // The inline new-profile name entry owns the keyboard until it is accepted or cancelled.
        if (m_addingProfile)
        {
            if (press.key == tui::Key::Escape)
            {
                cancelAddProfile();
                return;
            }
            if (press.key == tui::Key::Enter)
            {
                commitAddProfile();
                return;
            }
            if (press.key == tui::Key::F10)
            {
                cancelAddProfile();
                m_exitRequested = true;
                return;
            }
            if (press.key == tui::Key::F5)
            {
                return; // Already typing a name.
            }
            if (press.key == tui::Key::Character)
            {
                // A profile name prints as-is; anything non-printable is refused.
                for (const auto byte: press.text)
                {
                    if (static_cast<unsigned char>(byte) < 0x20 || static_cast<unsigned char>(byte) > 0x7e)
                    {
                        return;
                    }
                }
            }
            tui::editText(press, m_newName, m_newNameCursor);
            return;
        }

        // The profile bar: Left/Right move the pending profile, Enter switches, Esc returns to rows.
        if (m_barFocused)
        {
            switch (press.key)
            {
                case tui::Key::Down:
                    m_barFocused = false;
                    focusRow(m_cursor);
                    return;
                case tui::Key::Left:
                    m_pending = m_pending == 0 ? m_profiles.size() - 1 : m_pending - 1;
                    switchProfile(true);
                    return;
                case tui::Key::Right:
                    m_pending = m_pending + 1 >= m_profiles.size() ? 0 : m_pending + 1;
                    switchProfile(true);
                    return;
                case tui::Key::Enter:
                case tui::Key::Character:
                    if (press.key == tui::Key::Enter || (press.text == " "))
                    {
                        switchProfile();
                    }
                    return;
                case tui::Key::Escape:
                    m_barFocused = false;
                    m_pending = m_current;
                    return;
                case tui::Key::F10:
                    m_exitRequested = true;
                    return;
                case tui::Key::F3: addRow(); return;
                case tui::Key::F4: startNameEdit(); return;
                case tui::Key::F5: startAddProfile(); return;
                case tui::Key::F6: deletePendingProfile(); return;
                case tui::Key::F8: deleteRow(); return;
                default:
                    return;
            }
        }

        switch (press.key)
        {
            case tui::Key::F10:
                m_exitRequested = true;
                return;
            case tui::Key::F3:
                if (finishNameEdit())
                {
                    addRow();
                }
                return;
            case tui::Key::F5:
                startAddProfile();
                return;
            case tui::Key::F6:
                m_pending = m_current;
                deletePendingProfile();
                return;
            case tui::Key::F8:
                deleteRow();
                return;
            case tui::Key::F4:
                if (!m_editingName)
                {
                    startNameEdit();
                }
                return;
            default:
                break;
        }

        if (rows().empty())
        {
            // No rows yet: F3 adds one, F10/Esc exits; everything else is ignored.
            if (press.key == tui::Key::Escape)
            {
                m_exitRequested = true;
            }
            return;
        }

        auto& row = rows()[m_cursor];
        if (m_editingName)
        {
            switch (press.key)
            {
                case tui::Key::Up:
                    if (finishNameEdit())
                    {
                        focusRow(m_cursor == 0 ? 0 : m_cursor - 1);
                    }
                    return;
                case tui::Key::Down:
                    if (finishNameEdit())
                    {
                        focusRow(min(m_cursor + 1, rows().size() - 1));
                    }
                    return;
                case tui::Key::Tab:
                case tui::Key::BackTab:
                    if (!finishNameEdit())
                    {
                        return;
                    }
                    if (press.key == tui::Key::Tab || rows().size() <= 1)
                    {
                        m_valueCursor = row.value.size();
                        m_editBackup = row.value;
                        return;
                    }
                    focusRow(m_cursor == 0 ? rows().size() - 1 : m_cursor - 1);
                    return;
                case tui::Key::Enter:
                    if (!finishNameEdit())
                    {
                        return;
                    }
                    m_valueCursor = row.value.size();
                    m_editBackup = row.value;
                    return;
                case tui::Key::Escape:
                    row.name = m_nameBackup;
                    if (row.name.empty())
                    {
                        // A brand-new row cancelled before it got a name disappears.
                        rows().erase(rows().begin() + static_cast<long>(m_cursor));
                        focusRow(m_cursor);
                    }
                    else
                    {
                        m_editingName = false;
                        m_valueCursor = row.value.size();
                        m_editBackup = row.value;
                    }
                    return;
                case tui::Key::Character:
                {
                    const bool ok = press.text.size() == 1 &&
                        ((press.text[0] >= 'A' && press.text[0] <= 'Z') ||
                         (press.text[0] >= 'a' && press.text[0] <= 'z') ||
                         (press.text[0] >= '0' && press.text[0] <= '9') || press.text[0] == '_');
                    if (ok)
                    {
                        row.name.insert(m_nameCursor, press.text);
                        m_nameCursor += press.text.size();
                        m_problems.clear();
                    }
                    return;
                }
                default:
                    tui::editText(press, row.name, m_nameCursor);
                    return;
            }
        }

        switch (press.key)
        {
            case tui::Key::Up:
                if (m_cursor == 0)
                {
                    // Up from the first row leaves the list and focuses the profile bar.
                    m_barFocused = true;
                    m_pending = m_current;
                    return;
                }
                focusRow(m_cursor - 1);
                return;
            case tui::Key::Down:
                focusRow(min(m_cursor + 1, rows().size() - 1));
                return;
            case tui::Key::Tab:
                focusRow((m_cursor + 1) % rows().size());
                return;
            case tui::Key::BackTab:
                focusRow(m_cursor == 0 ? rows().size() - 1 : m_cursor - 1);
                return;
            case tui::Key::Escape:
                if (row.value != m_editBackup)
                {
                    row.value = m_editBackup;
                    m_valueCursor = row.value.size();
                }
                else
                {
                    m_exitRequested = true;
                }
                return;
            case tui::Key::Enter:
                return;
            default:
                if (row.name == "CLIENT_NIC" && !m_editingName)
                {
                    if (press.key == tui::Key::Left || press.key == tui::Key::Right)
                    {
                        cycleInterface(row.value, press.key);
                    }
                    return;
                }
                tui::editText(press, row.value, m_valueCursor);
                return;
        }
    }

    [[nodiscard]] bool save(const std::string& currentProfileOverride = {})
    {
        m_problems.clear();
        set<string> seenProfiles;
        for (const auto& profile: m_profiles)
        {
            if (profile.name.empty())
            {
                m_problems.push_back("a profile name cannot be empty");
                return false;
            }
            if (!seenProfiles.insert(profile.name).second)
            {
                m_problems.push_back("duplicate profile name \"" + profile.name + "\"");
                return false;
            }
        }
        bool hasDefault = false;
        for (const auto& profile: m_profiles)
        {
            if (profile.name == "Default")
            {
                hasDefault = true;
                break;
            }
        }
        if (!hasDefault)
        {
            m_problems.push_back("Default profile is missing");
            return false;
        }

        for (const auto& profile: m_profiles)
        {
            map<string, string> values;
            set<string> seen;
            for (const auto& row: profile.rows)
            {
                if (row.name.empty())
                {
                    m_problems.push_back("a variable name cannot be empty");
                    return false;
                }
                if (!seen.insert(row.name).second)
                {
                    m_problems.push_back("duplicate variable name " + row.name + " in profile \"" + profile.name + "\"");
                    return false;
                }
                values[row.name] = row.value;
            }
            m_problems = validateServerSettings(values);
            for (auto& problem: m_problems)
            {
                problem = profile.name + ": " + problem;
            }
            if (!m_problems.empty())
            {
                return false;
            }
        }

        xmq::scn::SettingsFile data;
        data.currentProfile = !currentProfileOverride.empty()
                                  ? currentProfileOverride
                                  : m_profiles[m_current].name;
        for (const auto& profile: m_profiles)
        {
            xmq::scn::Profile out;
            out.name = profile.name;
            for (const auto& row: profile.rows)
            {
                out.values[row.name] = row.value;
            }
            data.profiles.push_back(move(out));
        }

        try
        {
            xmq::scn::ServerSettings::writeProfiles(
                xmq::scn::ServerSettings::settingsFile(), data);
        }
        catch (const sptk::Exception& e)
        {
            m_problems.push_back(e.message());
            return false;
        }

        m_savedProfileName = data.currentProfile;
        m_saved = true;
        m_initial = snapshot();
        return true;
    }

    /// True when the profiles differ from what was loaded, added, edited or deleted.
    [[nodiscard]] bool dirty() const
    {
        return snapshot() != m_initial;
    }

    /// Leaving the editor: unsaved changes ask first. @return true to leave, false to stay.
    bool tryExit()
    {
        if (!dirty())
        {
            // A profile switch is a change on its own: leaving stores current_profile so the
            // next entry opens the profile the person picked, without asking about it.
            if (m_profiles[m_current].name == m_savedProfileName)
            {
                return true;
            }
            return save();
        }
        if (askSaveChanges())
        {
            // A failed save leaves the screen open with the problems shown, as before.
            return save();
        }
        return true;
    }

    /// The confirmation popup: [Yes] saves and leaves, [No] leaves without saving.
    /// @return true when the person chose Save.
    bool askSaveChanges()
    {
        const auto width = m_terminal.width();
        const auto height = m_terminal.height();
        const auto boxWidth = min(46, max(26, width - 6));
        const auto boxHeight = 8;
        int selected = 0;
        while (tui::Terminal::terminateFlag() == 0)
        {
            tui::Dialog dialog(m_frame, width, height, boxWidth, boxHeight, " Confirmation ",
                               {"~Y~es", "No"});
            dialog.line(0, "Save changes?");
            dialog.drawButtons(selected);
            m_frame.flush();
            const auto press = m_terminal.readKey(200);
            if (press.key == tui::Key::None)
            {
                continue;
            }
            if (press.key == tui::Key::Left || press.key == tui::Key::Right ||
                press.key == tui::Key::Tab || press.key == tui::Key::BackTab ||
                (press.key == tui::Key::Character && (press.text == " " || press.text == "\t")))
            {
                selected = 1 - selected;
                continue;
            }
            if (press.key == tui::Key::Enter)
            {
                return selected == 0;
            }
            if (press.key == tui::Key::Escape)
            {
                return false;
            }
            if (press.key == tui::Key::Character)
            {
                if (press.text == "y" || press.text == "Y")
                {
                    return true;
                }
                if (press.text == "n" || press.text == "N" || press.text == "c" || press.text == "C")
                {
                    return false;
                }
            }
        }
        return false;
    }

    tui::Terminal        m_terminal;
    tui::Frame           m_frame;
    vector<ProfileState> m_profiles;
    size_t               m_current {0};
    size_t               m_pending {0};
    size_t               m_cursor {0};
    size_t               m_valueCursor {0};
    bool                 m_editingName {false};
    size_t               m_nameCursor {0};
    string               m_nameBackup;
    string               m_editBackup;
    vector<string>       m_problems;
    string               m_notice;
    bool                 m_barFocused {false};
    bool                 m_addingProfile {false};
    string               m_newName;
    size_t               m_newNameCursor {0};
    string               m_savedProfileName;
    bool                 m_saved {false};
    bool                 m_done {false};
    bool                 m_exitRequested {false};
    EditorSnapshot       m_initial;
};

} // namespace

SettingsAction editServerSettings(const bool reportToShell)
{
    if (!tui::Terminal::available())
    {
        fprintf(stderr, "xmq_runner: Settings needs a terminal\n");
        return SettingsAction::Cancelled;
    }

    SettingsAction action;
    {
        SettingsForm form;
        action = form.run();
    }

    if (!reportToShell)
    {
        return action;
    }

    // The alternate screen is gone by now and the terminal is back to whatever was behind it: the
    // report belongs on a clean screen, not pasted over the shell's earlier output.
    printf("\033[2J\033[H");
    if (action == SettingsAction::Saved)
    {
        printf("saved: %s\n", settingsPathText().c_str());
    }
    return action;
}

} // namespace stand