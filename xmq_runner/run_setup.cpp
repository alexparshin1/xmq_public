#include "run_setup.h"

#include <sptk5/Exception.h>

#include "dialog.h"
#include "frame.h"
#include "theme.h"
#include "tui.h"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <sys/socket.h>
#if defined(__FreeBSD__)
#include <net/if.h>
#include <net/if_types.h>
#endif

#include <algorithm>
#include <optional>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <cstdio>
#include <fstream>
#include <set>
#include <string>
#include <vector>

using namespace std;

namespace stand {

namespace {

#if defined(__linux__)
/// @brief Trimmed contents of a small file, or empty when it cannot be read.
string readSmallFile(const string& path)
{
    ifstream in(path);
    string   text;
    if (in.is_open())
    {
        getline(in, text);
    }
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' '))
    {
        text.pop_back();
    }
    return text;
}

bool interfaceHasCarrier(const string& nic)
{
    return readSmallFile("/sys/class/net/" + nic + "/carrier") == "1";
}
#else
bool interfaceHasCarrier(const string& nic)
{
    const auto interfaces = clientInterfaces();
    return find(interfaces.begin(), interfaces.end(), nic) != interfaces.end();
}
#endif

#if defined(__linux__)
/// @brief Whether the interface is a physical ethernet port, not a bridge, tunnel or wireless one.
bool isEthernet(const string& nic)
{
    if (nic == "lo")
    {
        return false;
    }
    static const char* const others[] {"docker", "virbr", "veth", "br-", "tun", "tap", "wl", "vir"};
    for (const auto* prefix: others)
    {
        if (nic.starts_with(prefix))
        {
            return false;
        }
    }
    return readSmallFile("/sys/class/net/" + nic + "/type") == "1";
}
#endif

#if !defined(__linux__)
/// Names that are bridges, tunnels or wireless devices rather than physical ports.
bool lookLikeNonEthernet(const string& nic)
{
    if (nic == "lo" || nic == "lo0")
    {
        return true;
    }
    static const char* const others[] {"docker", "virbr", "veth", "br-", "tun", "tap", "wl", "vir", "bridge", "lagg", "pflog", "pfsync", "enc", "gif", "gre", "stf", "wg"};
    for (const auto* prefix: others)
    {
        if (nic.starts_with(prefix))
        {
            return true;
        }
    }
    return false;
}
#endif

} // namespace

vector<string> clientInterfaces()
{
#if defined(__linux__)
    error_code error;
    if (!filesystem::is_directory("/sys/class/net", error))
    {
        return {};
    }
    vector<string> result;
    for (const auto& entry: filesystem::directory_iterator("/sys/class/net"))
    {
        error_code ignored;
        if (!entry.is_symlink(ignored) && !filesystem::is_directory(entry.path(), ignored))
        {
            continue;
        }
        const auto name = entry.path().filename().string();
        // Only ports with a cable: a list of names a person has to know the machine to read is
        // not a choice, and picking one that is down binds the source addresses to nothing.
        if (isEthernet(name) && interfaceHasCarrier(name))
        {
            result.push_back(name);
        }
    }
    sort(result.begin(), result.end());
    return result;
#else
    // FreeBSD has no /sys: getifaddrs() reports the link layer as AF_LINK, with if_data carrying
    // the interface type and flags (up, running/carrier).
    vector<string> result;
    set<string>    seen;
    ifaddrs*       list = nullptr;
    if (getifaddrs(&list) != 0)
    {
        return result;
    }
    for (auto* item = list; item != nullptr; item = item->ifa_next)
    {
        if (item->ifa_addr == nullptr || item->ifa_addr->sa_family != AF_LINK || item->ifa_name == nullptr)
        {
            continue;
        }
        const auto name = string(item->ifa_name);
        if (lookLikeNonEthernet(name) || (item->ifa_flags & IFF_UP) == 0 || (item->ifa_flags & IFF_RUNNING) == 0)
        {
            continue;
        }
        const auto* data = static_cast<const if_data*>(item->ifa_data);
#if defined(__FreeBSD__)
        if (data == nullptr || data->ifi_type != IFT_ETHER)
        {
            continue;
        }
#else
        (void) data;
#endif
        if (seen.insert(name).second)
        {
            result.push_back(name);
        }
    }
    freeifaddrs(list);
    sort(result.begin(), result.end());
    return result;
#endif
}

size_t boundAddressCount(const string& nic, const string& subnet, const int first, const int count)
{
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) != 0)
    {
        return 0;
    }
    size_t present = 0;
    const auto prefix = subnet + ".";
    for (auto* item = list; item != nullptr; item = item->ifa_next)
    {
        if (item->ifa_addr == nullptr || item->ifa_addr->sa_family != AF_INET)
        {
            continue;
        }
        if (nic != item->ifa_name)
        {
            continue;
        }
        char text[INET_ADDRSTRLEN] {};
        const auto* address = reinterpret_cast<const sockaddr_in*>(item->ifa_addr);
        if (inet_ntop(AF_INET, &address->sin_addr, text, sizeof(text)) == nullptr || !string(text).starts_with(prefix))
        {
            continue;
        }
        const auto last = atoi(text + prefix.size());
        if (last >= first && last < first + count)
        {
            ++present;
        }
    }
    freeifaddrs(list);
    return present;
}

bool sshReachable(const string& server, const string& sshUser)
{
    // stdin is redirected as well as the output: the child inherits the terminal otherwise, and
    // an ssh that reads from it eats the keys the screen is waiting for. That is what made every
    // press take several tries - the check runs between one key and the next.
    const auto command = "ssh -o BatchMode=yes -o ConnectTimeout=5 " + sshTarget(server, sshUser) + " echo ssh-ok </dev/null >/dev/null 2>&1";
    return system(command.c_str()) == 0;
}

namespace {

/// Addresses this process created, as "<address>/24 <interface>". Only these are removed at
/// exit: an address that was already on the machine is its owner's, not ours.
vector<string> createdAddresses;

/// @brief Which of the run's addresses are not on @p nic right now.
vector<string> missingAddresses(const string& nic, const string& subnet, const int first, const int count)
{
    vector<string> missing;
    const auto     present = boundAddressCount(nic, subnet, first, count);
    if (present == static_cast<size_t>(count))
    {
        return missing;
    }
    // Ask the kernel per address: the count alone cannot say which ones are missing.
    for (int last = first; last < first + count; ++last)
    {
        const auto address = subnet + "." + to_string(last);
        ifaddrs*   list = nullptr;
        if (getifaddrs(&list) != 0)
        {
            return missing;
        }
        bool found = false;
        for (auto* item = list; item != nullptr; item = item->ifa_next)
        {
            if (item->ifa_addr == nullptr || item->ifa_addr->sa_family != AF_INET || nic != item->ifa_name)
            {
                continue;
            }
            char text[INET_ADDRSTRLEN] {};
            const auto* in = reinterpret_cast<const sockaddr_in*>(item->ifa_addr);
            if (inet_ntop(AF_INET, &in->sin_addr, text, sizeof(text)) != nullptr && address == text)
            {
                found = true;
                break;
            }
        }
        freeifaddrs(list);
        if (!found)
        {
            missing.push_back(address);
        }
    }
    return missing;
}

} // namespace

void removeCreatedAddresses()
{
    for (const auto& entry: createdAddresses)
    {
        const auto space = entry.find(' ');
        if (space == string::npos)
        {
            continue;
        }
        const auto addressAndPrefix = entry.substr(0, space);
        const auto nic = entry.substr(space + 1);
#if defined(__FreeBSD__)
        const auto address = addressAndPrefix.substr(0, addressAndPrefix.find('/'));
        const auto command = "sudo -n /sbin/ifconfig " + nic + " inet " + address + " delete </dev/null >/dev/null 2>&1";
#else
        const auto command = "sudo -n ip addr del " + addressAndPrefix + " dev " + nic +
                             " </dev/null >/dev/null 2>&1";
#endif
        (void)system(command.c_str());
    }
    createdAddresses.clear();
}

bool confirmRunSetup(RunSpec& spec, tui::Terminal* shared, tui::Frame* canvas)
{
    if (!tui::Terminal::available())
    {
        return true;
    }
    // Broker host, credentials and client source addresses come from xmq_scn.settings; the
    // dialog shows them but does not offer a second place to change them.
    try
    {
        applyRunTargetSettings(spec);
    }
    catch (const sptk::Exception& e)
    {
        fprintf(stderr, "xmq_runner: %s\n", e.message().c_str());
        return false;
    }

    // The screen the run was started from keeps its own terminal open, and two objects driving
    // one descriptor put it in raw mode twice and restore it twice. Use the caller's when there
    // is one.
    std::optional<tui::Terminal> own;
    if (shared == nullptr)
    {
        own.emplace();
        shared = &*own;
    }
    tui::Terminal& terminal = *shared;
    tui::Frame     localFrame;
    tui::Frame&    frame = canvas != nullptr ? *canvas : localFrame;

    auto       first = max(1, atoi(spec.firstOctet.c_str()));
    auto       count = max(1, atoi(spec.count.c_str()));
    auto       row = 0;
    auto       done = false;
    auto       start = false;
    auto       okSelected = true;

    // The run file says what to measure, not whose numbers these are, and it no longer carries a
    // broker or a version at all. Both fields start empty on purpose: a form that arrived
    // prefilled invites an Ok that files fresh numbers under the last run's name.
    auto   broker = string {};
    auto   version = string {};
    auto   firstText = to_string(first);
    auto   countText = to_string(count);
    size_t brokerCursor = 0;
    size_t versionCursor = 0;
    size_t firstCursor = firstText.size();
    size_t countCursor = countText.size();
    const auto parseNumber = [](const string& text)
    {
        int value = 0;
        for (const char character: text)
        {
            if (character < '0' || character > '9')
            {
                continue;
            }
            value = min(1000, value * 10 + (character - '0'));
        }
        return value;
    };
    const auto setRow = [&](const int next)
    {
        firstText = to_string(first);
        countText = to_string(count);
        row = next;
        switch (row)
        {
            case 0: brokerCursor = broker.size(); break;
            case 1: versionCursor = version.size(); break;
            case 3: firstCursor = firstText.size(); break;
            case 4: countCursor = countText.size(); break;
            default: break;
        }
    };

    while (!done)
    {
        const auto nic = spec.nic;
        const auto present = boundAddressCount(nic, spec.subnet, first, count);
        const auto carrier = interfaceHasCarrier(nic);

        // Asked once every few seconds, not once per key: an ssh handshake is longer than a
        // person's patience between two presses.
        static string sshServer;
        static bool   sshOk = false;
        static auto   sshCheckedAt = chrono::steady_clock::time_point {};
        if (sshServer != spec.server + "|" + spec.sshUser || chrono::steady_clock::now() - sshCheckedAt > chrono::seconds(5))
        {
            sshOk = sshReachable(spec.server, spec.sshUser);
            sshServer = spec.server + "|" + spec.sshUser;
            sshCheckedAt = chrono::steady_clock::now();
        }
        const auto sshWorks = sshOk;

        string problem;
        if (broker.empty())
        {
            problem = "name the broker the run measures";
        }
        else if (version.empty())
        {
            problem = "name the broker's version";
        }
        else if (broker.find('/') != string::npos || broker.find("..") != string::npos)
        {
            problem = "the broker name cannot contain / or ..";
        }
        else if (nic.empty())
        {
            problem = "no interface with a link: plug the cable in and the list fills itself";
        }
        else if (!carrier)
        {
            problem = "the interface has no cable: pick another one";
        }

        const auto width = terminal.width();
        const auto height = terminal.height();
        if (canvas == nullptr)
        {
            frame.resize(width, height);
            frame.clear(theme::desktop);
        }

        // One dialog for everything the run cannot discover for itself, in the shape the run file
        // form uses: a framed window with a label and an input line per field, and [Ok]/[Cancel]
        // where a hand expects them. The broker and its version are asked here rather than in a
        // separate prompt, so starting a run is one screen and not two.
        // Without passwordless ssh the run still starts, but it cannot restart the broker, switch
        // its persistence mode or read its CPU and RSS; say so before [Ok] rather than after the
        // first scenario has already run without them.
        vector<string> notes;
        if (!problem.empty())
        {
            notes.push_back(" ! " + problem);
        }
        if (!sshWorks)
        {
            notes.push_back(" ! ssh to " + sshTarget(spec.server, spec.sshUser) + " is unavailable without a password");
            notes.push_back(" ! consequences: no broker restart before tests");
            notes.push_back(" !               no persistence mode switch");
            notes.push_back(" !               no broker RSS or CPU (recorded as 0)");
        }
        const int fieldCount = 6;
        const int buttonRow = fieldCount;
        const int extraRows = max(0, static_cast<int>(notes.size()) - 1);
        const auto active = [row](const int index)
        {
            return row == index;
        };
        tui::Dialog dialog(frame, width, height, min(max(46, width - 20), 64),
                           min(height - 1, 2 + 2 * fieldCount + 4 + extraRows), " Run setup ",
                           {"~O~k", "Cancel"});
        int  caretRow = dialog.contentTop();
        int  caretColumn = dialog.contentLeft();
        bool showCaret = false;
        const auto drawTextField = [&](const int index, const string& label, const string& value,
                                       const size_t cursor, const string& placeholder)
        {
            const int fieldRow = index * 2;
            if (row != index)
            {
                dialog.field(fieldRow, label, value.empty() ? placeholder : value, false);
                return;
            }
            const auto room = max(0, dialog.contentWidth() - 1);
            const auto cursorColumns = tui::Terminal::displayWidth(value.substr(0, cursor));
            const auto start = max(0, cursorColumns - room);
            int        columns = 0;
            size_t     at = 0;
            while (at < value.size() && columns < start)
            {
                at += 1;
                while (at < value.size() && (static_cast<unsigned char>(value[at]) & 0xC0) == 0x80)
                {
                    ++at;
                }
                ++columns;
            }
            dialog.field(fieldRow, label, tui::clipTo(value.substr(at), room), true);
            caretRow = dialog.contentTop() + fieldRow + 1;
            caretColumn = dialog.contentLeft() + (cursorColumns - start);
            showCaret = true;
        };
        drawTextField(0, "Broker", broker, brokerCursor, "(none)");
        drawTextField(1, "Version", version, versionCursor, "(none)");
        const auto drawChoiceField = [&](const int index, const string& label, const string& value)
        {
            dialog.field(index * 2, label, value, active(index));
            if (row == index)
            {
                showCaret = true;
                caretRow = dialog.contentTop() + index * 2 + 1;
                caretColumn = dialog.contentLeft();
            }
        };
        const auto shownInterface = nic.empty() ? "(none)" : "< " + nic + " >";
        drawChoiceField(2, "Interface (Settings)", shownInterface);
        drawTextField(3, "First address (" + spec.subnet + ".N, Settings)", firstText, firstCursor, "(none)");
        drawTextField(4, "Addresses (" + to_string(present) + " present, Settings)", countText, countCursor, "(none)");
        dialog.field(10, "Restart broker", "< " + string(spec.restartBroker ? "yes" : "no") + " >", active(5));
        for (size_t index = 0; index < notes.size(); ++index)
        {
            dialog.line(2 * fieldCount + static_cast<int>(index), notes[index], theme::warning);
        }
        dialog.drawButtons(okSelected ? 0 : 1);

        frame.put(height, 1, theme::status, string(static_cast<size_t>(width), ' '));
        tui::putMarked(frame, height, 2, theme::status, theme::statusKey,
                       row == 0 || row == 1 || row == 3 || row == 4
                           ? "~↑↓/Tab/Shift+Tab~ field  ~←/→~ cursor  ~Enter~ Ok  ~Esc~ cancel"
                           : row == 2
                               ? "~↑↓/Tab/Shift+Tab~ field  ~←/→~ interface  ~Enter~ Ok  ~Esc~ cancel"
                               : "~↑↓/Tab/Shift+Tab~ field  ~←/→~ change  ~Enter~ Ok  ~Esc~ cancel");
        frame.flush();
        if (showCaret)
        {
            terminal.moveTo(caretRow, caretColumn);
            terminal.write("\033[?25h");
        }
        else
        {
            terminal.write("\033[?25l");
        }

        const auto press = terminal.readKey(200);
        if (tui::Terminal::terminateFlag() != 0 || press.key == tui::Key::Escape ||
            press.key == tui::Key::F10)
        {
            return false;
        }

        const auto digit = [&press]() -> int
        {
            return press.text.size() == 1 && press.text[0] >= '0' && press.text[0] <= '9' ? press.text[0] - '0' : -1;
        };
        const auto clampAddress = [&]
        {
            first = max(1, min(first, 250));
            count = max(1, min(count, 251 - first));
        };

        // Ok does what the button does, wherever the keyboard is: Enter is what a hand presses after
        // typing the last field, and walking to [Ok] first is a step nobody expects.
        const auto accept = [&]
        {
            if (!problem.empty())
            {
                return;
            }
            // Starting is also what puts the stand in the state the run needs: the source
            // addresses a set binds are created here, before the run, and remembered so that
            // this process takes back only the ones it made.
            if (present < static_cast<size_t>(count))
            {
                const auto script = loadTestDirectory() / "make_ip_addresses.py";
                const auto before = missingAddresses(nic, spec.subnet, first, count);
                const auto command = script.string() + " -i " + nic + " -s " + spec.subnet + " -f " +
                                     to_string(first) + " -c " + to_string(count) +
                                     " </dev/null >/dev/null 2>&1";
                if (system(command.c_str()) == 0)
                {
                    const auto after = missingAddresses(nic, spec.subnet, first, count);
                    for (const auto& address: before)
                    {
                        if (find(after.begin(), after.end(), address) == after.end())
                        {
                            createdAddresses.push_back(address + "/24 " + nic);
                        }
                    }
                    if (!createdAddresses.empty())
                    {
                        static bool registered = false;
                        if (!registered)
                        {
                            registered = true;
                            atexit(removeCreatedAddresses);
                        }
                    }
                }
            }
            start = true;
            done = true;
        };

        if (press.key == tui::Key::Enter)
        {
            if (row == buttonRow && !okSelected)
            {
                return false;
            }
            accept();
        }
        else if (press.key == tui::Key::Up)
        {
            setRow(row == 0 ? buttonRow : row - 1);
        }
        else if (press.key == tui::Key::Down || press.key == tui::Key::Tab)
        {
            setRow((row + 1) % (buttonRow + 1));
        }
        else if (press.key == tui::Key::BackTab)
        {
            setRow(row == 0 ? buttonRow : row - 1);
        }
        else if (row == buttonRow)
        {
            if (press.key == tui::Key::Left || press.key == tui::Key::Right || press.text == " ")
            {
                okSelected = !okSelected;
            }
            else if (press.text == "o" || press.text == "O")
            {
                if (!okSelected)
                {
                    return false;
                }
                accept();
            }
        }
        else if (row == 0 || row == 1)
        {
            auto& text = row == 0 ? broker : version;
            auto& cursor = row == 0 ? brokerCursor : versionCursor;
            tui::editText(press, text, cursor);
        }
        else if (row == 2 &&
                 (press.key == tui::Key::Left || press.key == tui::Key::Right))
        {
            const auto interfaces = clientInterfaces();
            if (!interfaces.empty())
            {
                const auto found = find(interfaces.begin(), interfaces.end(), nic);
                size_t index = found == interfaces.end()
                    ? (press.key == tui::Key::Right ? 0 : interfaces.size() - 1)
                    : static_cast<size_t>(found - interfaces.begin());
                if (press.key == tui::Key::Left)
                {
                    index = index == 0 ? interfaces.size() - 1 : index - 1;
                }
                else
                {
                    index = index + 1 >= interfaces.size() ? 0 : index + 1;
                }
                spec.nic = interfaces[index];
            }
        }
        else if ((row == 3 || row == 4) && (press.key != tui::Key::Character || digit() >= 0))
        {
            auto& text = row == 3 ? firstText : countText;
            auto& cursor = row == 3 ? firstCursor : countCursor;
            tui::editText(press, text, cursor);
            if (row == 3)
            {
                first = max(1, min(parseNumber(text), 250));
                clampAddress();
                countText = to_string(count);
            }
            else
            {
                count = max(1, min(parseNumber(text), 251 - first));
                clampAddress();
                firstText = to_string(first);
            }
        }
        else if (row == 5 &&
                 (press.key == tui::Key::Left || press.key == tui::Key::Right || press.text == " "))
        {
            spec.restartBroker = !spec.restartBroker;
        }
        (void)terminal.takeResized();
    }

    if (!start)
    {
        return false;
    }
    spec.broker = broker;
    spec.version = version;
    spec.firstOctet = to_string(first);
    spec.count = to_string(count);
    return true;
}

} // namespace stand
