#include "run_form.h"

#include "ServerSettings.h"
#include "frame.h"
#include "theme.h"
#include "tui.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>

#include <sys/stat.h>

using namespace std;
namespace fs = std::filesystem;

namespace stand {

namespace {

enum class Kind
{
    Text,
    Choice,
    Toggle,
    ScenarioList,
};

struct Field
{
    string         label;
    string         help;
    Kind           kind {Kind::Text};
    string*        value {nullptr};
    bool*          flag {nullptr};
    vector<string> choices;
    const char*    placeholder {nullptr}; ///< Shown while the value is empty; not a value itself.
};

class Form final
{
public:
    explicit Form(RunSpec& spec, const bool createOnly)
        : m_spec(spec), m_createOnly(createOnly)
    {
        build();
    }

    FormAction run()
    {
        while (!m_done)
        {
            draw();
            const auto press = m_terminal.readKey(200);
            if (tui::Terminal::terminateFlag() != 0)
            {
                return FormAction::Cancelled;
            }
            if (m_terminal.takeResized())
            {
                continue;
            }
            if (press.key == tui::Key::F10)
            {
                return FormAction::Cancelled;
            }
            handle(press);
        }
        return m_saved ? FormAction::Saved : FormAction::Cancelled;
    }

private:
    void build()
    {
        static const vector<string> yesNo {"no", "yes"};

        // The scenarios are the set: the form shows every *.scn in the merged user and package
        // view, and the chosen names are the run file's scenarios array. A name the file already
        // selected stays on the list even when its *.scn is gone, so it can be unchecked.
        m_scenarios = availableScenarios();
        for (const auto& name: m_spec.scenarios)
        {
            if (find(m_scenarios.begin(), m_scenarios.end(), name) == m_scenarios.end())
            {
                m_scenarios.push_back(name);
            }
        }

        // The profile choices come from xmq_scn.settings, so the field shows the active profile
        // and can be switched with Left/Right instead of being a blank, free-text name. The empty
        // value is the "(current: NAME)" choice and omits --profile from the run file.
        vector<string> profiles;
        string         currentProfile = "Default";
        try
        {
            const auto data = xmq::scn::ServerSettings::loadProfiles(xmq::scn::ServerSettings::settingsFile());
            currentProfile = data.currentProfile;
            for (const auto& profile: data.profiles)
            {
                profiles.push_back(profile.name);
            }
        }
        catch (...)
        {
            // A broken settings file is reported by Settings itself; the form still opens and
            // leaves the current profile as the only choice.
        }
        if (profiles.empty())
        {
            profiles.push_back(currentProfile);
        }
        m_currentProfileLabel = currentProfile.empty() ? string("(current)")
                                                       : "(current: " + currentProfile + ")";
        if (!m_spec.profile.empty() &&
            find(profiles.begin(), profiles.end(), m_spec.profile) == profiles.end())
        {
            profiles.push_back(m_spec.profile);
        }
        profiles.insert(profiles.begin(), "");

        // Broker, credentials, client NIC and source addresses live in xmq_scn.settings (F6), not
        // in a run file: one place to edit, one set of values for the runner and the scripts.
        m_fields.push_back({"Scenarios", "The scenarios to run: Space or Enter toggles a name, Up/Down move", Kind::ScenarioList, nullptr, nullptr, {}});
        m_fields.push_back({"Run file", "Where to write this run file (under ~/.config/xmq/xmq_runner)", Kind::Text, &m_runFilePath, nullptr, {}});
        m_fields.push_back({"Settings profile", "Profile in xmq_scn.settings; Left/Right switches, (current) uses the current profile", Kind::Choice, &m_spec.profile, nullptr, profiles, m_currentProfileLabel.c_str()});
        m_fields.push_back({"Wait after scenario", "Seconds to wait after each scenario, so TIME_WAIT sockets clear (0 or empty: no wait)", Kind::Text, &m_spec.settle, nullptr, {}, "0"});
        m_fields.push_back({"File results", "File the record with file_results.py when the set succeeds", Kind::Toggle, nullptr, &m_spec.fileResults, yesNo});
        m_fields.push_back({"Skip preflight", "Do not run preflight.py on either host", Kind::Toggle, nullptr, &m_spec.skipPreflight, yesNo});
        m_fields.push_back({"Note", "Free-text line for the record", Kind::Text, &m_spec.note, nullptr, {}});

        m_runFilePath = displayPath(m_spec.file.empty() ? defaultRunFile(m_spec) : m_spec.file);
    }

    [[nodiscard]] string shownValue(const Field& field) const
    {
        if (field.kind == Kind::Toggle)
        {
            return *field.flag ? "[X]" : "[ ]";
        }
        if (field.kind == Kind::ScenarioList)
        {
            // The checklist below the fields is the value: the field line itself shows how many
            // scenarios are chosen, so the person sees the count without scrolling to the list.
            return to_string(m_spec.scenarios.size()) + " chosen";
        }
        const string value = *field.value;
        if (value.empty() && field.placeholder != nullptr)
        {
            return field.placeholder;
        }
        return value;
    }

    /// Paints the screen the way a Turbo Vision application painted a dialog: the dialog fills the
    /// screen, its own frame at the edges, buttons inside the bottom edge and the keys on a status
    /// bar. The frame is composed in memory and only the lines that changed are sent, so moving
    /// between fields does not repaint the whole screen - the same reason the viewer stopped
    /// blinking.
    void draw()
    {
        const auto width = m_terminal.width();
        const auto height = m_terminal.height();

        m_frame.resize(width, height);
        m_frame.clear(theme::desktop);

        // Edge to edge: the dialog fills the screen, as the window in a Turbo Vision application did
        // once it was maximised. A centred box wastes the width the values need - the paths are
        // long - and the edges are the only boundaries worth having.
        const auto left = 1;
        const auto innerWidth = max(30, width - 2);
        const auto contentLeft = left + 2;
        const auto labelWidth = 20;
        const auto valueLeft = contentLeft + labelWidth;
        const auto valueWidth = max(8, innerWidth - labelWidth - 2);

        const auto top = 1;
        const auto contentTop = top + 2;
        const auto rows = static_cast<int>(m_fields.size());
        const auto helpRow = contentTop + rows;
        const auto problemRow = helpRow + 1;
        // Keep the last row available for the status bar; on a short terminal the dialog body is
        // clipped rather than pushing its keyboard instructions off-screen.
        const auto bottom = min(height - 1, max(helpRow + 4, height - 1));
        const auto buttonRow = bottom - 1;

        // The scenario checklist owns the rows below the fields: as many as the dialog has, with
        // the cursor's row kept on screen and the rest scrolled past.
        const auto listTop = problemRow + static_cast<int>(m_problems.size());
        const auto listRoom = max(0, buttonRow - listTop - 1);
        m_listHeight = min(listRoom, static_cast<int>(m_scenarios.size()));
        const auto listHeight = m_listHeight;
        const auto listStart = m_listCursor < static_cast<size_t>(listHeight)
                                   ? 0
                                   : static_cast<size_t>(min(m_listCursor - static_cast<size_t>(listHeight) + 1,
                                                             static_cast<size_t>(max(0, static_cast<int>(m_scenarios.size()) - listHeight))));

        const auto put = [this](const int row, const int column, const char* color, const string& text)
        {
            m_frame.put(row, column, color, text);
        };
        const auto blank = [](const size_t count)
        {
            return string(count, ' ');
        };
        // Clipping by display width, not by bytes: a long path is clipped where the dialog ends
        // instead of pushing the field below it off the frame.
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

        // The dialog body, inside its frame, then the frame itself: single line, because Turbo
        // Vision drew dialogs with one line and windows with two.
        for (int row = top + 1; row < bottom; ++row)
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
        put(top, left, theme::frame, topLine);
        put(bottom, left, theme::frame, bottomLine);
        for (int row = top + 1; row < bottom; ++row)
        {
            put(row, left, theme::frame, "│");
            put(row, left + innerWidth + 1, theme::frame, "│");
        }

        const auto title = m_spec.file.empty() ? string {"xmq_runner --edit"}
                                               : "xmq_runner --edit  " + displayPath(m_spec.file);
        const auto titleText = " " + clip(title, innerWidth - 10) + " ";
        put(top, left + 4 + max(0, (innerWidth - 6 - static_cast<int>(titleText.size())) / 2), theme::frameActive, titleText);
        put(top, left + 1, theme::frameActive, "[■]");

        // One line per field: the label in the dialog's own colour with its first letter standing
        // out, and the value in an input line - white, which is what made a field look editable.
        int caretRow = contentTop;
        int caretColumn = valueLeft + 1;
        for (int index = 0; index < rows; ++index)
        {
            const auto& field = m_fields[static_cast<size_t>(index)];
            const bool  selected = static_cast<size_t>(index) == m_current;
            const bool  active = selected && field.kind == Kind::Text;
            const int   row = contentTop + index;

            fill(row, left + 1, innerWidth, theme::desktop);

            // The label is a name, not a shortcut: this screen has no Alt+letter to answer to, so
            // marking the first letter would promise a key that does nothing.
            const auto label = field.label;
            put(row, contentLeft + 1, theme::desktop,
                label + blank(static_cast<size_t>(max(0, labelWidth - 2 - static_cast<int>(label.size())))));

            string value = shownValue(field);
            if (field.kind == Kind::Choice)
            {
                value = "< " + value + " >";
            }

            if (active)
            {
                // While editing, scroll horizontally so the caret stays inside the input field.
                // The placeholder is not part of the value: an empty field shows blank with the
                // caret at the start, ready for the first character.
                const auto& editValue = *field.value;
                const auto  textWidth = max(1, valueWidth - 1);
                const auto cursorColumns = tui::Terminal::displayWidth(editValue.substr(0, m_cursor));
                const auto start = max(0, cursorColumns - (textWidth - 1));
                int        columns = 0;
                size_t     at = 0;
                while (at < editValue.size() && columns < start)
                {
                    at += 1;
                    while (at < editValue.size() && (static_cast<unsigned char>(editValue[at]) & 0xC0) == 0x80)
                    {
                        ++at;
                    }
                    ++columns;
                }
                const auto visible = clip(editValue.substr(at), textWidth);
                put(row, valueLeft + 1, theme::inputActive,
                    visible + blank(static_cast<size_t>(max(0, valueWidth - tui::Terminal::displayWidth(visible)))));
                caretRow = row;
                caretColumn = valueLeft + 1 + (cursorColumns - start);
            }
            else if (selected)
            {
                const auto text = clip(value, valueWidth - 1);
                put(row, valueLeft + 1, theme::inputActive,
                    text + blank(static_cast<size_t>(max(0, valueWidth - tui::Terminal::displayWidth(text)))));
            }
            else
            {
                const auto text = clip(value, valueWidth - 1);
                put(row, valueLeft + 1, theme::input,
                    text + blank(static_cast<size_t>(max(0, valueWidth - tui::Terminal::displayWidth(text)))));
            }
        }

        // The scenario checklist: one row per scenario, [X]/[ ] on the left, the cursor's row in
        // the selection colour. Scrolling shows the cursor's row and as much of the list as fits;
        // the list is skipped entirely when the dialog has no room below the fields.
        if (listHeight > 0)
        {
            for (int index = 0; index < listHeight; ++index)
            {
                const auto scenarioIndex = listStart + index;
                const auto  name = m_scenarios[static_cast<size_t>(scenarioIndex)];
                const auto  checked = any_of(m_spec.scenarios.begin(), m_spec.scenarios.end(),
                                             [&name](const string& chosen) { return chosen == name; });
                const bool  selected = static_cast<size_t>(scenarioIndex) == m_listCursor &&
                                       static_cast<int>(m_current) == scenarioListField();
                const auto  row = listTop + index;

                fill(row, left + 1, innerWidth, theme::desktop);
                auto text = checked ? string("[X] ") : string("[ ] ");
                text += name;
                if (isUserScenario(name))
                {
                    text += " (user)";
                }
                const auto shown = clip(text, innerWidth - 4);
                put(row, contentLeft + 1, selected ? theme::fileListSelected : theme::input,
                    shown + blank(static_cast<size_t>(max(0, innerWidth - 4 - tui::Terminal::displayWidth(shown)))));
            }
        }

        // The help for the field the keyboard is on, then anything that was refused.
        {
            const auto help = clip(m_fields[m_current].help, innerWidth - 4);
            put(helpRow, contentLeft, theme::desktop, " " + help + blank(static_cast<size_t>(max(0, innerWidth - 4 - tui::Terminal::displayWidth(help)))));
        }
        for (size_t index = 0; index < m_problems.size() && problemRow + static_cast<int>(index) < buttonRow; ++index)
        {
            const auto text = clip(m_problems[index], innerWidth - 6);
            put(problemRow + static_cast<int>(index), contentLeft, theme::warningDesktop,
                " ! " + text + blank(static_cast<size_t>(max(0, innerWidth - 6 - tui::Terminal::displayWidth(text)))));
        }

        // No buttons inside the frame: the keys are named on the status bar, which is where a
        // Turbo Vision screen put the keys it offered. A second copy inside the dialog was one
        // place too many to keep in step.

        // The status bar, grey with red keys, always owns the final terminal row. On the checklist
        // Up/Down move inside the list and Space toggles, so the hints say that instead of "edit".
        fill(height, 1, width, theme::status);
        if (static_cast<int>(m_current) == scenarioListField())
        {
            tui::putMarked(m_frame, height, 2, theme::status, theme::statusKey,
                           "~↑↓~ move   ~Space~ toggle   ~Tab/Shift+Tab~ next field   ~F2~ save   ~F10~ leave without saving");
        }
        else if (m_fields[m_current].kind == Kind::Text)
        {
            tui::putMarked(m_frame, height, 2, theme::status, theme::statusKey,
                           "~↑↓~ move   ~Tab/Shift+Tab~ next field   ~←/→~ cursor   ~F2~ save   ~F10~ leave without saving");
        }
        else
        {
            tui::putMarked(m_frame, height, 2, theme::status, theme::statusKey,
                           "~↑↓~ move   ~Tab~ next field   ~←/→~ change   ~F2~ save   ~F10~ leave without saving");
        }

        m_frame.flush();

        if (m_fields[m_current].kind == Kind::Text)
        {
            m_terminal.moveTo(caretRow, caretColumn);
            m_terminal.write("\033[?25h");
        }
        else
        {
            m_terminal.write("\033[?25l");
        }
    }

    void focusField(const size_t index)
    {
        m_current = index;
        m_cursor = m_fields[m_current].kind == Kind::Text ? m_fields[m_current].value->size() : 0;
        if (static_cast<int>(m_current) == scenarioListField() && m_scenarios.empty())
        {
            m_listCursor = 0;
        }
    }

    void moveField(const int direction)
    {
        const auto count = m_fields.size();
        focusField(direction > 0 ? (m_current + 1) % count : (m_current + count - 1) % count);
    }

    void handle(const tui::KeyPress& press)
    {
        auto& field = m_fields[m_current];
        if (field.kind == Kind::Text)
        {
            switch (press.key)
            {
                case tui::Key::Up:
                    moveField(-1);
                    return;
                case tui::Key::Down:
                case tui::Key::Tab:
                    moveField(1);
                    return;
                case tui::Key::BackTab:
                    moveField(-1);
                    return;
                case tui::Key::F2:
                    save();
                    return;
                case tui::Key::Escape:
                    m_done = true;
                    return;
                default:
                    tui::editText(press, *field.value, m_cursor);
                    return;
            }
        }

        // On the scenario field the arrows belong to the checklist, not to the field list: the
        // checklist is the field's whole body, and Up/Down on a checkbox is what moves a cursor.
        // Tab and BackTab still leave for the next field, so the list cannot trap the keyboard.
        if (static_cast<int>(m_current) == scenarioListField())
        {
            switch (press.key)
            {
                case tui::Key::Up:
                    m_listCursor = m_scenarios.empty() ? 0
                                                       : (m_listCursor == 0 ? m_scenarios.size() - 1 : m_listCursor - 1);
                    return;
                case tui::Key::Down:
                    m_listCursor = m_scenarios.empty() ? 0 : (m_listCursor + 1) % m_scenarios.size();
                    return;
                case tui::Key::Home:
                    m_listCursor = 0;
                    return;
                case tui::Key::End:
                    m_listCursor = m_scenarios.empty() ? 0 : m_scenarios.size() - 1;
                    return;
                case tui::Key::PageUp:
                    m_listCursor = m_listCursor >= static_cast<size_t>(m_listHeight) ? m_listCursor - m_listHeight : 0;
                    return;
                case tui::Key::PageDown:
                    m_listCursor = min(m_listCursor + m_listHeight, m_scenarios.empty() ? size_t {0} : m_scenarios.size() - 1);
                    return;
                case tui::Key::Enter:
                    toggleScenario(m_listCursor);
                    return;
                case tui::Key::Character:
                    if (press.text == " ")
                    {
                        toggleScenario(m_listCursor);
                    }
                    return;
                default:
                    break;
            }
        }

        switch (press.key)
        {
            case tui::Key::Up:
                moveField(-1);
                return;
            case tui::Key::Down:
            case tui::Key::Tab:
                moveField(1);
                return;
            case tui::Key::BackTab:
                moveField(-1);
                return;
            case tui::Key::Enter:
                activate();
                return;
            case tui::Key::Character:
                if (press.text == " ")
                {
                    step(1);
                }
                return;
            case tui::Key::Left:
                step(-1);
                return;
            case tui::Key::Right:
                step(1);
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

    void activate()
    {
        step(1);
    }

    /// The index of the scenario checklist field, or -1 when the form has none.
    [[nodiscard]] int scenarioListField() const
    {
        for (size_t index = 0; index < m_fields.size(); ++index)
        {
            if (m_fields[index].kind == Kind::ScenarioList)
            {
                return static_cast<int>(index);
            }
        }
        return -1;
    }

    /// Toggles a scenario name in the run's scenario list, keeping the order the list was chosen
    /// in: a checked name is appended, an unchecked one is removed.
    void toggleScenario(size_t index)
    {
        if (index >= m_scenarios.size())
        {
            return;
        }
        const auto& name = m_scenarios[index];
        const auto  found = find(m_spec.scenarios.begin(), m_spec.scenarios.end(), name);
        if (found != m_spec.scenarios.end())
        {
            m_spec.scenarios.erase(found);
        }
        else
        {
            m_spec.scenarios.push_back(name);
        }
    }

    /// Cycles a choice or a toggle. Text fields keep their value: arrows in edit mode move the
    /// cursor, and out of it they belong to whatever else the field can be.
    void step(const int direction)
    {
        auto& field = m_fields[m_current];
        if (field.kind == Kind::Toggle)
        {
            *field.flag = !*field.flag;
            return;
        }
        if (field.kind != Kind::Choice || field.choices.empty())
        {
            return;
        }
        const auto found = find(field.choices.begin(), field.choices.end(), *field.value);
        auto       index = found == field.choices.end() ? 0 : static_cast<size_t>(distance(field.choices.begin(), found));
        index = (index + field.choices.size() + static_cast<size_t>(direction < 0 ? field.choices.size() - 1 : 1)) % field.choices.size();
        *field.value = field.choices[index];
    }

    void save()
    {
        // The path is taken from the field first: validation has to see the file that would be
        // written, not the one the form started with.
        m_spec.file = m_runFilePath.empty() ? defaultRunFile(m_spec) : resolveRunPath(m_runFilePath);
        m_spec.env = resultEnvironment();
        // The output directory is deliberately left empty: it is stamped at the start, so a file
        // that is kept and reused names the run it produces, not the run that was saved into it.
        // Both are now part of what the file says, so show them as such if the person stays here.
        m_runFilePath = displayPath(m_spec.file);

        m_problems = validate(m_spec);
        if (!m_problems.empty())
        {
            return;
        }

        error_code error;
        if (!m_spec.file.parent_path().empty())
        {
            fs::create_directories(m_spec.file.parent_path(), error);
        }
        const auto text = toScript(m_spec);
        auto* output = fopen(m_spec.file.string().c_str(), m_createOnly ? "wbx" : "wb");
        if (!output)
        {
            m_problems.push_back("cannot write " + m_spec.file.string() + ": " + string(strerror(errno)));
            return;
        }
        const bool written = fwrite(text.data(), 1, text.size(), output) == text.size();
        const bool closed = fclose(output) == 0;
        if (!written || !closed)
        {
            m_problems.push_back("cannot finish writing " + m_spec.file.string());
            return;
        }
#ifndef _WIN32
        chmod(m_spec.file.c_str(), 0755);
#endif

        m_saved = true;
        m_done = true;
    }

    tui::Terminal  m_terminal;
    tui::Frame     m_frame;
    RunSpec&       m_spec;
    bool           m_createOnly;
    vector<Field>  m_fields;
    string         m_runFilePath;
    string         m_currentProfileLabel;
    size_t         m_current {0};
    size_t         m_cursor {0};
    vector<string> m_problems;
    bool           m_saved {false};
    bool           m_done {false};

    // The scenario checklist: every *.scn next to stand_run.py, the cursor's row, and how many
    // rows the dialog gives it.
    vector<string> m_scenarios;
    size_t         m_listCursor {0};
    int            m_listHeight {0};
};

} // namespace

FormAction editRunFile(RunSpec& spec, const bool reportToShell, const bool createOnly)
{
    if (!tui::Terminal::available())
    {
        fprintf(stderr, "xmq_runner --edit: needs a terminal; use --view for scripted output\n");
        return FormAction::Cancelled;
    }

    FormAction action = FormAction::Cancelled;
    {
        Form form(spec, createOnly);
        action = form.run();
    }

    if (!reportToShell)
    {
        return action;
    }

    // The alternate screen is gone by now and the terminal is back to whatever was behind it: the
    // report belongs on a clean screen, not pasted over the shell's earlier output.
    printf("\033[2J\033[H");

    if (action == FormAction::Saved)
    {
        printf("saved: %s\n\n", spec.file.string().c_str());
        printf("run it:    %s\n", spec.file.string().c_str());
        printf("watch it:  xmq_runner --run %s\n", spec.file.string().c_str());
    }
    return action;
}

} // namespace stand
