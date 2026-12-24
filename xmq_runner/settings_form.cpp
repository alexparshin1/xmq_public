#include "settings_form.h"

#include "frame.h"
#include "theme.h"
#include "tui.h"

#include <algorithm>
#include <cerrno>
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
        {"PUBLISHER_ID_PREFIX", "publisher-"},
        {"SUBSCRIBER_ID_PREFIX", "subscriber-"},
        {"CLIENT_ID_PREFIX", "client-"},
        {"PROTOCOL_VERSION", "5"},
        {"CONNECTION_RATE", "5000"},
        {"MAX_DURATION_SEC", "600"},
        {"PAYLOAD_SIZE", "16"},
        {"PERSISTENCE_DB_URI", "postgresql://test_user:test_password@localhost:5432"},
    };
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
    }

    SettingsAction run()
    {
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
                return SettingsAction::Cancelled;
            }
            handle(press);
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
        const auto contentTop = 3;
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

        // One row per variable: NAME = value. The selected row is the cursor; the row being
        // edited scrolls horizontally so the caret stays on screen.
        const auto first = static_cast<size_t>(max(0, m_cursor >= static_cast<size_t>(listRoom)
                                                       ? static_cast<int>(m_cursor) - listRoom + 1
                                                       : 0));
        int caretRow = contentTop;
        int caretColumn = contentLeft + 1;
        for (int index = 0; index < listRoom && first + static_cast<size_t>(index) < m_rows.size(); ++index)
        {
            const auto row = contentTop + index;
            const auto& setting = m_rows[first + static_cast<size_t>(index)];
            const bool  selected = first + static_cast<size_t>(index) == m_cursor;
            const bool  active = selected && m_editing;

            string text = setting.name + " = " + setting.value;
            int start = 0;
            if (active)
            {
                // Caret position in display columns of the unclipped "NAME = value" text.
                const auto caretPos = m_editingName
                    ? tui::Terminal::displayWidth(setting.name.substr(0, m_nameCursor))
                    : tui::Terminal::displayWidth(setting.name) + 3 +
                          tui::Terminal::displayWidth(setting.value.substr(0, m_valueCursor));
                start = max(0, caretPos - (innerWidth - 5));
                int    columns = 0;
                size_t at = 0;
                while (at < text.size() && columns < start)
                {
                    at += 1;
                    while (at < text.size() && (static_cast<unsigned char>(text[at]) & 0xC0) == 0x80)
                    {
                        ++at;
                    }
                    ++columns;
                }
                text = text.substr(at);
                caretRow = row;
                caretColumn = contentLeft + 1 + (caretPos - start);
            }

            const auto shown = clip(text, innerWidth - 4);
            put(row, contentLeft + 1,
                active ? theme::fileListSelected : (selected ? theme::selected : theme::input),
                shown + blank(static_cast<size_t>(max(0, innerWidth - 4 - tui::Terminal::displayWidth(shown)))));
        }

        // Problems: the parse error, then anything a save refused.
        for (size_t index = 0; index < m_problems.size() && problemRow + static_cast<int>(index) < bottom; ++index)
        {
            const auto text = clip(m_problems[index], innerWidth - 6);
            put(problemRow + static_cast<int>(index), contentLeft, theme::warningDesktop,
                " ! " + text + blank(static_cast<size_t>(max(0, innerWidth - 6 - tui::Terminal::displayWidth(text)))));
        }

        fill(height, 1, width, theme::status);
        tui::putMarked(m_frame, height, 2, theme::status, theme::statusKey,
                       "~↑↓~ move  ~Enter~ value  ~F4~ name  ~F3~ add  ~F8~ del  ~F2~ save  ~F10~ leave");

        m_frame.flush();

        if (m_editing)
        {
            m_terminal.moveTo(caretRow, caretColumn);
            m_terminal.write("\033[?25h");
        }
        else
        {
            m_terminal.write("\033[?25l");
        }
    }

    void handle(const tui::KeyPress& press)
    {
        if (m_editing)
        {
            handleEditing(press);
            return;
        }

        switch (press.key)
        {
            case tui::Key::Up:
                if (m_cursor > 0)
                {
                    --m_cursor;
                }
                return;
            case tui::Key::Down:
                if (!m_rows.empty() && m_cursor + 1 < m_rows.size())
                {
                    ++m_cursor;
                }
                return;
            case tui::Key::Home:
                m_cursor = 0;
                return;
            case tui::Key::End:
                m_cursor = m_rows.empty() ? 0 : m_rows.size() - 1;
                return;
            case tui::Key::Enter:
                if (!m_rows.empty())
                {
                    m_editing = true;
                    m_editingName = false;
                    m_valueCursor = m_rows[m_cursor].value.size();
                    m_editBackup = m_rows[m_cursor].value;
                }
                return;
            case tui::Key::F4:
                if (!m_rows.empty())
                {
                    m_editing = true;
                    m_editingName = true;
                    m_nameCursor = m_rows[m_cursor].name.size();
                    m_nameBackup = m_rows[m_cursor].name;
                }
                return;
            case tui::Key::F3:
                m_rows.push_back({"", ""});
                m_cursor = m_rows.size() - 1;
                m_editing = true;
                m_editingName = true;
                m_nameCursor = 0;
                m_nameBackup.clear();
                m_valueCursor = 0;
                m_editBackup.clear();
                m_problems.clear();
                return;
            case tui::Key::F8:
                if (!m_rows.empty())
                {
                    m_rows.erase(m_rows.begin() + static_cast<long>(m_cursor));
                    m_cursor = m_rows.empty() ? 0 : min(m_cursor, m_rows.size() - 1);
                }
                return;
            case tui::Key::F2:
                save();
                return;
            case tui::Key::Escape:
                m_done = true;
                return;
            default:
                return;
        }
    }

    void handleEditing(const tui::KeyPress& press)
    {
        auto& row = m_rows[m_cursor];
        auto& target = m_editingName ? row.name : row.value;
        auto& cursor = m_editingName ? m_nameCursor : m_valueCursor;

        switch (press.key)
        {
            case tui::Key::Enter:
                if (m_editingName)
                {
                    if (row.name.empty())
                    {
                        m_problems.assign(1, "a variable name cannot be empty");
                        return;
                    }
                    // A new row flows from its name straight into its value.
                    m_editingName = false;
                    m_problems.clear();
                    m_valueCursor = row.value.size();
                    m_editBackup = row.value;
                    return;
                }
                m_editing = false;
                return;
            case tui::Key::Escape:
                if (m_editingName)
                {
                    row.name = m_nameBackup;
                    if (row.name.empty())
                    {
                        // A brand-new row cancelled before it got a name disappears.
                        m_rows.erase(m_rows.begin() + static_cast<long>(m_cursor));
                        m_cursor = m_rows.empty() ? 0 : min(m_cursor, m_rows.size() - 1);
                    }
                }
                else
                {
                    row.value = m_editBackup;
                    m_valueCursor = row.value.size();
                }
                m_editing = false;
                m_editingName = false;
                return;
            case tui::Key::Left:
                if (cursor > 0)
                {
                    --cursor;
                    while (cursor > 0 && (static_cast<unsigned char>(target[cursor]) & 0xC0) == 0x80)
                    {
                        --cursor;
                    }
                }
                return;
            case tui::Key::Right:
                if (cursor < target.size())
                {
                    ++cursor;
                    while (cursor < target.size() && (static_cast<unsigned char>(target[cursor]) & 0xC0) == 0x80)
                    {
                        ++cursor;
                    }
                }
                return;
            case tui::Key::Home:
                cursor = 0;
                return;
            case tui::Key::End:
                cursor = target.size();
                return;
            case tui::Key::Backspace:
                if (cursor > 0)
                {
                    const auto bytes = tui::Terminal::lastCodePointBytes(target.substr(0, cursor));
                    target.erase(cursor - bytes, bytes);
                    cursor -= bytes;
                }
                return;
            case tui::Key::Delete:
                if (cursor < target.size())
                {
                    const auto bytes = tui::Terminal::lastCodePointBytes(target.substr(0, cursor + 1));
                    target.erase(cursor, bytes);
                }
                return;
            case tui::Key::Character:
            {
                const bool ok = m_editingName
                    ? (press.text.size() == 1 &&
                       ((press.text[0] >= 'A' && press.text[0] <= 'Z') ||
                        (press.text[0] >= 'a' && press.text[0] <= 'z') ||
                        (press.text[0] >= '0' && press.text[0] <= '9') || press.text[0] == '_'))
                    : (press.text.size() == 1 && static_cast<unsigned char>(press.text[0]) >= 0x20);
                if (ok)
                {
                    target.insert(cursor, press.text);
                    cursor += press.text.size();
                }
                return;
            }
            default:
                return;
        }
    }

    void save()
    {
        m_problems.clear();
        set<string> seen;
        for (const auto& row: m_rows)
        {
            if (row.name.empty())
            {
                m_problems.push_back("a variable name cannot be empty");
                return;
            }
            if (!seen.insert(row.name).second)
            {
                m_problems.push_back("duplicate variable name " + row.name);
                return;
            }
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
            return;
        }
        fchmod(fileno(output), 0600);
        const auto text = json.str();
        const bool written = fwrite(text.data(), 1, text.size(), output) == text.size();
        const bool closed = fclose(output) == 0;
        if (!written || !closed)
        {
            m_problems.push_back("cannot finish writing " + file.string());
            return;
        }
        chmod(file.c_str(), 0600);

        m_saved = true;
        m_done = true;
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
    size_t               m_cursor {0};
    size_t               m_valueCursor {0};
    bool                 m_editing {false};
    bool                 m_editingName {false};
    size_t               m_nameCursor {0};
    string               m_nameBackup;
    string               m_editBackup;
    vector<string>       m_problems;
    bool                 m_saved {false};
    bool                 m_done {false};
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