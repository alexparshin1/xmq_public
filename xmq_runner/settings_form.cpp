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
#include <map>
#include <set>
#include <sstream>

#include <sys/stat.h>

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
            error_code error;
            const auto path = fs::path("/sys/class/net") / *nic;
            if (fs::is_directory("/sys/class/net", error) && !fs::is_directory(path, error))
            {
                problems.push_back("CLIENT_NIC: interface '" + *nic + "' does not exist (" + path.string() + " is missing)");
            }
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
        // empty file - or an empty JSON object - is seeded with the defaults.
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

    ostringstream json;
    json << "{";
    bool first = true;
    for (const auto& [name, value]: defaultServerSettings())
    {
        json << (first ? "\n" : ",\n");
        first = false;
        json << "  \"" << name << "\": \"" << value << "\"";
    }
    json << "\n}\n";

    auto* output = fopen(file.c_str(), "wb");
    if (output == nullptr)
    {
        return {};
    }
    fchmod(fileno(output), 0600); // Mode 600 before any secret value reaches the file.
    const auto text = json.str();
    const bool written = fwrite(text.data(), 1, text.size(), output) == text.size();
    const bool closed = fclose(output) == 0;
    if (!written || !closed)
    {
        return {};
    }
    chmod(file.c_str(), 0600);
    return file;
}

string settingsPathText()
{
    return xmq::scn::ServerSettings::settingsFile().string();
}

namespace {

class SettingsForm final
{
public:
    SettingsForm()
    {
        // A parse error is shown, not fatal: the person can fix the name/value list here and
        // overwrite the file with the fixed rows.
        const auto error = load();
        if (!error.empty())
        {
            m_problems.push_back(error);
        }
        focusRow(0);
        m_initial = m_rows;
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
    /// Reads the file into m_rows. @return "" on success, the parse error otherwise.
    string load()
    {
        m_rows.clear();
        const auto file = xmq::scn::ServerSettings::settingsFile();
        error_code error;
        if (!fs::exists(file, error))
        {
            return {}; // A missing file is the empty set, not an error.
        }
        try
        {
            const auto settings = xmq::scn::ServerSettings::load(file);
            for (const auto& [name, value]: settings)
            {
                m_rows.push_back({name, value});
            }
        }
        catch (const sptk::Exception& e)
        {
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
            "take precedence. Changing a value keeps it in memory until you leave: leaving with "
            "changes asks before saving.";
        const auto introLines = wrapText(introText, max(10, innerWidth - 4));
        const auto introTop = 3;
        const bool nicPicker = !m_rows.empty() && m_cursor < m_rows.size() &&
                                m_rows[m_cursor].name == "CLIENT_NIC" && !m_editingName;
        const auto activeInterfaces = clientInterfaces();
        const auto introExtra = 1;
        const auto contentTop = introTop + static_cast<int>(introLines.size()) + introExtra + 1;
        const auto rows = static_cast<int>(m_rows.size());
        const auto problemRow = contentTop + rows;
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
        int        labelWidth = 1;
        for (const auto& setting: m_rows)
        {
            labelWidth = max(labelWidth, tui::Terminal::displayWidth(setting.name));
        }
        const auto gapWidth = 1;
        // Leave room for the value when a loaded variable name is wider than the terminal.
        labelWidth = min(labelWidth, max(1, rowWidth - gapWidth - 8));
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
        for (int index = 0; index < listRoom && first + static_cast<size_t>(index) < m_rows.size(); ++index)
        {
            const auto row = contentTop + index;
            const auto& setting = m_rows[first + static_cast<size_t>(index)];
            const bool  selected = first + static_cast<size_t>(index) == m_cursor;
            const bool  active = selected;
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

        fill(height, 1, width, theme::status);
        if (nicPicker)
        {
            tui::putMarked(m_frame, height, 2, theme::status, theme::statusKey,
                           "~←/→~ Choose   ~↑↓/Tab/Shift+Tab~ Rows  ~Esc~ Leave");
        }
        else
        {
            tui::putMarked(m_frame, height, 2, theme::status, theme::statusKey,
                           "~↑↓/Tab/Shift+Tab~ Move  ~F3~ Add  ~F4~ Name  ~F8~ Delete  ~F10~ Leave");
        }

        m_frame.flush();

        if (!m_rows.empty() && listRoom > 0 && caretVisible)
        {
            m_terminal.moveTo(caretRow, caretColumn);
            m_terminal.write("\033[?25h");
        }
        else
        {
            m_terminal.write("\033[?25l");
        }
    }

    void focusRow(const size_t index)
    {
        if (m_rows.empty())
        {
            m_cursor = 0;
            m_valueCursor = 0;
            m_editBackup.clear();
            m_editingName = false;
            return;
        }
        m_cursor = min(index, m_rows.size() - 1);
        m_editingName = false;
        m_valueCursor = m_rows[m_cursor].value.size();
        m_editBackup = m_rows[m_cursor].value;
    }

    void startNameEdit()
    {
        if (m_rows.empty())
        {
            return;
        }
        m_editingName = true;
        m_nameCursor = m_rows[m_cursor].name.size();
        m_nameBackup = m_rows[m_cursor].name;
    }

    bool finishNameEdit()
    {
        if (!m_editingName)
        {
            return true;
        }
        if (m_rows[m_cursor].name.empty())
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
        m_rows.push_back({"", ""});
        m_cursor = m_rows.size() - 1;
        m_editingName = true;
        m_nameCursor = 0;
        m_nameBackup.clear();
        m_valueCursor = 0;
        m_editBackup.clear();
        m_problems.clear();
    }

    void deleteRow()
    {
        if (m_rows.empty())
        {
            return;
        }
        m_rows.erase(m_rows.begin() + static_cast<long>(m_cursor));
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

    void handle(const tui::KeyPress& press)
    {
        if (m_rows.empty())
        {
            if (press.key == tui::Key::F3)
            {
                addRow();
            }
            else if (press.key == tui::Key::F10 || press.key == tui::Key::Escape)
            {
                m_exitRequested = true;
            }
            return;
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

        auto& row = m_rows[m_cursor];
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
                        focusRow(min(m_cursor + 1, m_rows.size() - 1));
                    }
                    return;
                case tui::Key::Tab:
                case tui::Key::BackTab:
                    if (!finishNameEdit())
                    {
                        return;
                    }
                    if (press.key == tui::Key::Tab || m_rows.size() <= 1)
                    {
                        m_valueCursor = row.value.size();
                        m_editBackup = row.value;
                        return;
                    }
                    focusRow(m_cursor == 0 ? m_rows.size() - 1 : m_cursor - 1);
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
                        m_rows.erase(m_rows.begin() + static_cast<long>(m_cursor));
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
                focusRow(m_cursor == 0 ? 0 : m_cursor - 1);
                return;
            case tui::Key::Down:
                focusRow(min(m_cursor + 1, m_rows.size() - 1));
                return;
            case tui::Key::Tab:
                focusRow((m_cursor + 1) % m_rows.size());
                return;
            case tui::Key::BackTab:
                focusRow(m_cursor == 0 ? m_rows.size() - 1 : m_cursor - 1);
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

    [[nodiscard]] bool save()
    {
        m_problems.clear();
        set<string> seen;
        for (const auto& row: m_rows)
        {
            if (row.name.empty())
            {
                m_problems.push_back("a variable name cannot be empty");
                return false;
            }
            if (!seen.insert(row.name).second)
            {
                m_problems.push_back("duplicate variable name " + row.name);
                return false;
            }
        }

        map<string, string> values;
        for (const auto& row: m_rows)
        {
            values[row.name] = row.value;
        }
        m_problems = validateServerSettings(values);
        if (!m_problems.empty())
        {
            return false;
        }

        const auto file = xmq::scn::ServerSettings::settingsFile();
        ostringstream json;
        json << "{";
        bool first = true;
        for (const auto& row: m_rows)
        {
            json << (first ? "\n" : ",\n");
            first = false;
            json << "  \"" << jsonEscape(row.name) << "\": \"" << jsonEscape(row.value) << "\"";
        }
        json << "\n}\n";

        error_code error;
        if (!fs::exists(file.parent_path(), error))
        {
            fs::create_directories(file.parent_path(), error);
        }
        auto* output = fopen(file.c_str(), "wb");
        if (output == nullptr)
        {
            m_problems.push_back("cannot write " + file.string() + ": " + string(strerror(errno)));
            return false;
        }
        fchmod(fileno(output), 0600);
        const auto text = json.str();
        const bool written = fwrite(text.data(), 1, text.size(), output) == text.size();
        const bool closed = fclose(output) == 0;
        if (!written || !closed)
        {
            m_problems.push_back("cannot finish writing " + file.string());
            return false;
        }
        chmod(file.c_str(), 0600);

        m_saved = true;
        m_initial = m_rows;
        return true;
    }

    /// True when the rows differ from what was loaded, added, edited or deleted.
    [[nodiscard]] bool dirty() const
    {
        return m_rows != m_initial;
    }

    /// Leaving the editor: unsaved changes ask first. @return true to leave, false to stay.
    bool tryExit()
    {
        if (!dirty())
        {
            return true;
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

    [[nodiscard]] static string jsonEscape(const string& text)
    {
        string escaped;
        for (const char ch: text)
        {
            switch (ch)
            {
                case '"': escaped += "\\\""; break;
                case '\\': escaped += "\\\\"; break;
                case '\n': escaped += "\\n"; break;
                case '\r': escaped += "\\r"; break;
                case '\t': escaped += "\\t"; break;
                default: escaped += ch; break;
            }
        }
        return escaped;
    }

    tui::Terminal        m_terminal;
    tui::Frame           m_frame;
    vector<SettingRow>   m_rows;
    vector<SettingRow>   m_initial;
    size_t               m_cursor {0};
    size_t               m_valueCursor {0};
    bool                 m_editingName {false};
    size_t               m_nameCursor {0};
    string               m_nameBackup;
    string               m_editBackup;
    vector<string>       m_problems;
    bool                 m_saved {false};
    bool                 m_done {false};
    bool                 m_exitRequested {false};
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