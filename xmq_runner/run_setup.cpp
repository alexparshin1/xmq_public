#include "run_setup.h"

#include "frame.h"
#include "theme.h"
#include "tui.h"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <algorithm>
#include <optional>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

using namespace std;

namespace stand {

namespace {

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

string clip(const string& text, const int columns)
{
    if (columns <= 0)
    {
        return {};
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
}

} // namespace

vector<string> clientInterfaces()
{
    vector<string> result;
    for (const auto& entry: filesystem::directory_iterator("/sys/class/net"))
    {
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

bool sshReachable(const string& server)
{
    // stdin is redirected as well as the output: the child inherits the terminal otherwise, and
    // an ssh that reads from it eats the keys the screen is waiting for. That is what made every
    // press take several tries - the check runs between one key and the next.
    const auto command = "ssh -o BatchMode=yes -o ConnectTimeout=5 " + server + " true </dev/null >/dev/null 2>&1";
    return system(command.c_str()) == 0;
}

string& setupPassword()
{
    static string password;
    return password;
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
        const auto command = "sudo -n ip addr del " + entry.substr(0, space) + " dev " + entry.substr(space + 1) +
                             " </dev/null >/dev/null 2>&1";
        (void)system(command.c_str());
    }
    createdAddresses.clear();
}

bool confirmRunSetup(RunSpec& spec, tui::Terminal* shared)
{
    if (!tui::Terminal::available())
    {
        return true;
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
    tui::Frame    frame;

    auto interfaces = clientInterfaces();
    if (interfaces.empty())
    {
        interfaces.emplace_back();
    }
    auto chosen = find(interfaces.begin(), interfaces.end(), spec.nic);
    if (chosen == interfaces.end())
    {
        chosen = interfaces.begin();
    }

    auto interfaceIndex = static_cast<size_t>(distance(interfaces.begin(), chosen));
    auto       first = max(1, atoi(spec.firstOctet.c_str()));
    auto       count = max(1, atoi(spec.count.c_str()));
    auto       row = 0;
    auto       done = false;
    auto       start = false;

    string password;
    bool   needingPassword = false;

    while (!done)
    {
        const auto nic = interfaces[interfaceIndex];
        const auto present = boundAddressCount(nic, spec.subnet, first, count);
        const auto carrier = interfaceHasCarrier(nic);

        // Asked once every few seconds, not once per key: an ssh handshake is longer than a
        // person's patience between two presses.
        static string sshServer;
        static bool   sshOk = false;
        static auto   sshCheckedAt = chrono::steady_clock::time_point {};
        if (sshServer != spec.server || chrono::steady_clock::now() - sshCheckedAt > chrono::seconds(5))
        {
            sshOk = sshReachable(spec.server);
            sshServer = spec.server;
            sshCheckedAt = chrono::steady_clock::now();
        }
        const auto sshWorks = sshOk;
        if (!sshWorks)
        {
            needingPassword = true;
        }

        string problem;
        if (nic.empty())
        {
            problem = "no interface with a link: plug the cable in and the list fills itself";
        }
        else if (!carrier)
        {
            problem = "the interface has no cable: pick another one";
        }
        else if (spec.restartBroker && !sshWorks)
        {
            problem = "restarting the broker needs a passwordless ssh to " + spec.server +
                      " (ssh-copy-id " + spec.server + "), or turn the restart off";
        }

        const auto width = terminal.width();
        const auto height = terminal.height();
        frame.resize(width, height);
        frame.clear(theme::desktop);

        const auto put = [&frame](const int at, const char* color, const string& text)
        {
            frame.put(at, 2, color, text);
        };
        const auto value = [&](const int at, const char* label, const string& text, const bool current)
        {
            frame.put(at, 2, theme::desktop, label);
            frame.put(at, 2 + 28, current ? theme::selected : theme::desktop, " " + text + " ");
        };

        put(1, theme::desktopStrong, " Start run: " + spec.broker + " " + spec.version + " / " + spec.setFile);
        put(3, theme::desktop, "Client");
        value(4, "  interface", nic.empty() ? "(none with a link)" : nic + "  (link up)", row == 0);
        value(5, "  first address", spec.subnet + "." + to_string(first), row == 1);
        value(6, "  addresses", to_string(count), row == 2);
        frame.put(7, 2, theme::desktop,
                  "  range       " + spec.subnet + "." + to_string(first) + " .. " + spec.subnet + "." +
                      to_string(first + count - 1) + "      present " + to_string(present) + " of " +
                      to_string(count) + (present < count && !nic.empty() ? ", created on start" : ""));
        put(9, theme::desktop, "Broker");
        value(10, "  restart broker", spec.restartBroker ? "yes" : "no", row == 3);
        frame.put(11, 2, theme::desktop,
                  string("  ssh ") + spec.server + ": " + (sshWorks ? "passwordless" : "needs a key"));
        if (needingPassword)
        {
            // Kept for this process only, the way sudo keeps it: never written to the run file,
            // and the line shows the length rather than the characters.
            frame.put(12, 2, theme::desktop, "  password");
            frame.put(12, 30, row == 4 ? theme::selected : theme::desktop,
                      " " + string(password.size(), '*') + (row == 4 ? "_" : "") +
                          string(password.empty() ? 24 : 1, ' '));
        }

        if (!problem.empty())
        {
            put(height - 3, theme::warningDesktop, clip(problem, width - 4));
        }
        // A status hint, not a bare button: "F5 Start" says what F5 does, its colour reports
        // whether the run may start, and "F10 Cancel" is always the same.
        const auto ready = problem.empty();
        frame.put(height, 1, theme::status, string(static_cast<size_t>(width), ' '));
        const int col = 2;
        if (ready)
        {
            // Ready: F5 red, Start black; F10 red, Cancel black.
            tui::putMarked(frame, height, col, theme::status, theme::statusKey,
                           "~F5~ Start  ~F10~ Cancel");
        }
        else
        {
            // Not ready: F5 Start grey; F10 red, Cancel black (colours unchanged).
            frame.put(height, col, theme::statusDim, "F5 Start  ");
            tui::putMarked(frame, height, col + 10, theme::status, theme::statusKey,
                           "~F10~ Cancel");
        }
        frame.flush();

        const auto press = terminal.readKey(200);
        if (tui::Terminal::terminateFlag() != 0 || press.key == tui::Key::F10)
        {
            return false;
        }
        const auto lastRow = needingPassword ? 4 : 3;
        const auto digit = [&press]() -> int
        {
            return press.text.size() == 1 && press.text[0] >= '0' && press.text[0] <= '9' ? press.text[0] - '0' : -1;
        };
        const auto clampAddress = [&]
        {
            first = max(1, min(first, 250));
            count = max(1, min(count, 251 - first));
        };

        if (press.key == tui::Key::Up)
        {
            row = max(0, row - 1);
        }
        else if (press.key == tui::Key::Down)
        {
            row = min(lastRow, row + 1);
        }
        else if (row == 1 && (digit() >= 0 || press.key == tui::Key::Backspace))
        {
            // Typing replaces the number, one digit at a time; the arrows below nudge it.
            static string typed;
            if (press.key == tui::Key::Backspace)
            {
                typed = typed.empty() ? string {} : typed.substr(0, typed.size() - 1);
            }
            else
            {
                typed += static_cast<char>('0' + digit());
            }
            first = typed.empty() ? 0 : atoi(typed.c_str());
            if (press.key == tui::Key::Backspace)
            {
                first = max(first, 0);
            }
            clampAddress();
        }
        else if (row == 2 && (digit() >= 0 || press.key == tui::Key::Backspace))
        {
            static string typed;
            if (press.key == tui::Key::Backspace)
            {
                typed = typed.empty() ? string {} : typed.substr(0, typed.size() - 1);
            }
            else
            {
                typed += static_cast<char>('0' + digit());
            }
            count = typed.empty() ? 1 : atoi(typed.c_str());
            clampAddress();
        }
        else if (row == 4 && press.key == tui::Key::Backspace)
        {
            if (!password.empty())
            {
                password.pop_back();
            }
        }
        else if (row == 4 && !press.text.empty() && press.text[0] >= ' ')
        {
            password += press.text;
        }
        else if (press.key == tui::Key::Left || press.key == tui::Key::Right || press.text == " ")
        {
            const auto forward = press.key != tui::Key::Left;
            if (row == 0)
            {
                if (interfaces.size() > 1)
                {
                    const auto step = forward ? 1 : interfaces.size() - 1;
                    interfaceIndex = (interfaceIndex + step) % interfaces.size();
                }
            }
            else if (row == 1)
            {
                first += forward ? 1 : -1;
                clampAddress();
            }
            else if (row == 2)
            {
                count += forward ? 1 : -1;
                clampAddress();
            }
            else if (row == 3)
            {
                spec.restartBroker = !spec.restartBroker;
            }
        }
        else if (press.key == tui::Key::F5)
        {
            if (problem.empty())
            {
                // Starting is also what puts the stand in the state the run needs: the source
                // addresses a set binds are created here, before the run, and remembered so that
                // this process takes back only the ones it made.
                if (present < count)
                {
                    const auto script = loadTestDirectory() / "make_ip_addresses.sh";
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
            }
        }
        (void)terminal.takeResized();
    }

    if (!start)
    {
        return false;
    }
    spec.nic = interfaces[interfaceIndex];
    spec.firstOctet = to_string(first);
    spec.count = to_string(count);
    setupPassword() = password;
    return true;
}

} // namespace stand
