#include "tui.h"

#include <cerrno>
#include <cstring>
#include <deque>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#ifndef ENABLE_VIRTUAL_TERMINAL_PROCESSING
#define ENABLE_VIRTUAL_TERMINAL_PROCESSING 0x0004
#endif
#else
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>
#endif

using namespace std;

namespace tui {

namespace {

volatile sig_atomic_t g_terminate = 0;
volatile sig_atomic_t g_resized = 0;
bool g_rawMode = false;

#if defined(_WIN32)
HANDLE g_inputHandle = nullptr;
HANDLE g_outputHandle = nullptr;
DWORD  g_savedInputMode = 0;
DWORD  g_savedOutputMode = 0;
bool   g_inputModeSaved = false;
bool   g_outputModeSaved = false;
deque<KeyPress> g_pendingKeys;

BOOL WINAPI onConsoleCtrl(const DWORD type)
{
    switch (type)
    {
        case CTRL_C_EVENT:
        case CTRL_BREAK_EVENT:
        case CTRL_CLOSE_EVENT:
        case CTRL_LOGOFF_EVENT:
        case CTRL_SHUTDOWN_EVENT:
            g_terminate = 1;
            return TRUE;
        default:
            return FALSE;
    }
}

wstring utf8ToWide(const string& text)
{
    if (text.empty())
    {
        return {};
    }
    const auto length = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (length <= 0)
    {
        return {};
    }
    wstring result(static_cast<size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), length);
    return result;
}

string wideCharToUtf8(const wchar_t character)
{
    const auto length = WideCharToMultiByte(CP_UTF8, 0, &character, 1, nullptr, 0, nullptr, nullptr);
    if (length <= 0)
    {
        return {};
    }
    string result(static_cast<size_t>(length), '\0');
    WideCharToMultiByte(CP_UTF8, 0, &character, 1, result.data(), length, nullptr, nullptr);
    return result;
}

KeyPress translateConsoleKey(const KEY_EVENT_RECORD& key)
{
    KeyPress press;
    if (!key.bKeyDown)
    {
        return press;
    }
    const auto hasShift = (key.dwControlKeyState & SHIFT_PRESSED) != 0;
    const auto hasCtrl = (key.dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) != 0;
    switch (key.wVirtualKeyCode)
    {
        case VK_UP: press.key = Key::Up; return press;
        case VK_DOWN: press.key = Key::Down; return press;
        case VK_LEFT: press.key = Key::Left; return press;
        case VK_RIGHT: press.key = Key::Right; return press;
        case VK_HOME: press.key = Key::Home; return press;
        case VK_END: press.key = Key::End; return press;
        case VK_PRIOR: press.key = Key::PageUp; return press;
        case VK_NEXT: press.key = Key::PageDown; return press;
        case VK_DELETE: press.key = Key::Delete; return press;
        case VK_BACK: press.key = Key::Backspace; return press;
        case VK_RETURN: press.key = Key::Enter; return press;
        case VK_TAB:
            press.key = hasShift ? Key::BackTab : Key::Tab;
            return press;
        case VK_ESCAPE: press.key = Key::Escape; return press;
        case VK_F1: press.key = Key::F1; return press;
        case VK_F2: press.key = Key::F2; return press;
        case VK_F3: press.key = Key::F3; return press;
        case VK_F4: press.key = Key::F4; return press;
        case VK_F5: press.key = Key::F5; return press;
        case VK_F6: press.key = Key::F6; return press;
        case VK_F7: press.key = Key::F7; return press;
        case VK_F8: press.key = Key::F8; return press;
        case VK_F9: press.key = Key::F9; return press;
        case VK_F10: press.key = Key::F10; return press;
        default:
            break;
    }
    const auto character = key.uChar.UnicodeChar;
    if (character == 0)
    {
        return press;
    }
    if (hasCtrl && (character == 3 || character == 4))
    {
        g_terminate = 1;
        return press;
    }
    if (character == L'\r' || character == L'\n')
    {
        press.key = Key::Enter;
        return press;
    }
    if (character == L'\t')
    {
        press.key = hasShift ? Key::BackTab : Key::Tab;
        return press;
    }
    if (character == L'\b' || character == 127)
    {
        press.key = Key::Backspace;
        return press;
    }
    if (character == 27)
    {
        press.key = Key::Escape;
        return press;
    }
    if (character < 32)
    {
        return press;
    }
    press.key = Key::Character;
    press.text = wideCharToUtf8(character);
    return press;
}

#else
termios g_savedTerminal {};
bool    g_alternateScreen = false;

void onSignal(int)
{
    g_terminate = 1;
}

void onResize(int)
{
    g_resized = 1;
}

int readByte(const int timeoutMs)
{
    pollfd input {STDIN_FILENO, POLLIN, 0};
    const auto ready = poll(&input, 1, timeoutMs);
    if (ready <= 0)
    {
        return -1;
    }
    unsigned char byte = 0;
    if (read(STDIN_FILENO, &byte, 1) != 1)
    {
        return -1;
    }
    return byte;
}
#endif

} // namespace

volatile sig_atomic_t& Terminal::terminateFlag()
{
    return g_terminate;
}

void restoreScreen()
{
#if defined(_WIN32)
    if (!g_rawMode)
    {
        return;
    }
    static constexpr char restore[] = "\033[?25h\033[?1049l";
    if (g_outputHandle != nullptr)
    {
        DWORD written = 0;
        WriteFile(g_outputHandle, restore, static_cast<DWORD>(sizeof(restore) - 1), &written, nullptr);
    }
    if (g_outputModeSaved && g_outputHandle != nullptr)
    {
        SetConsoleMode(g_outputHandle, g_savedOutputMode);
    }
    if (g_inputModeSaved && g_inputHandle != nullptr)
    {
        SetConsoleMode(g_inputHandle, g_savedInputMode);
    }
    g_outputModeSaved = false;
    g_inputModeSaved = false;
    g_rawMode = false;
#else
    // Only async-signal-safe things here: this is called from the handler as well as from the
    // destructor, and a form must never leave the terminal with echo off and no cursor.
    if (g_rawMode)
    {
        tcsetattr(STDIN_FILENO, TCSANOW, &g_savedTerminal);
        g_rawMode = false;
    }
    static constexpr char restore[] = "\033[?25h\033[?1049l";
    if (g_alternateScreen && ::write(STDOUT_FILENO, restore, sizeof(restore) - 1) < 0)
    {
        // Nothing useful to do about a failed write from a signal handler.
    }
    g_alternateScreen = false;
#endif
}

bool Terminal::available()
{
#if defined(_WIN32)
    const auto input = GetStdHandle(STD_INPUT_HANDLE);
    DWORD      mode = 0;
    return input != nullptr && input != INVALID_HANDLE_VALUE && GetConsoleMode(input, &mode) != 0;
#else
    return isatty(STDIN_FILENO) != 0;
#endif
}

Terminal::Terminal()
{
#if defined(_WIN32)
    g_inputHandle = GetStdHandle(STD_INPUT_HANDLE);
    g_outputHandle = GetStdHandle(STD_OUTPUT_HANDLE);
    if (g_inputHandle == nullptr || g_inputHandle == INVALID_HANDLE_VALUE ||
        g_outputHandle == nullptr || g_outputHandle == INVALID_HANDLE_VALUE)
    {
        return;
    }
    if (!GetConsoleMode(g_inputHandle, &g_savedInputMode) || !GetConsoleMode(g_outputHandle, &g_savedOutputMode))
    {
        return;
    }
    g_inputModeSaved = true;
    g_outputModeSaved = true;
    const DWORD outputMode = (g_savedOutputMode | ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING) &
                             ~ENABLE_WRAP_AT_EOL_OUTPUT;
    SetConsoleMode(g_outputHandle, outputMode);
    const DWORD inputMode = (g_savedInputMode &
                             ~(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | ENABLE_PROCESSED_INPUT | ENABLE_MOUSE_INPUT | ENABLE_QUICK_EDIT_MODE)) |
                            ENABLE_EXTENDED_FLAGS | ENABLE_WINDOW_INPUT;
    SetConsoleMode(g_inputHandle, inputMode);
    SetConsoleCtrlHandler(onConsoleCtrl, TRUE);
    g_rawMode = true;
    const string sequence = "\033[?1049h\033[?25l\033[H\033[2J";
    write(sequence);
#else
    if (!isatty(STDIN_FILENO))
    {
        return;
    }
    if (tcgetattr(STDIN_FILENO, &g_savedTerminal) == 0)
    {
        termios raw = g_savedTerminal;
        // Byte-at-a-time, no echo, no line editing: the form draws what was typed itself, and a
        // key must arrive when it is pressed rather than when Enter follows it.
        raw.c_lflag &= ~static_cast<tcflag_t>(ICANON | ECHO | ISIG);
        raw.c_iflag &= ~static_cast<tcflag_t>(IXON | ICRNL);
        raw.c_cc[VMIN] = 0;
        raw.c_cc[VTIME] = 0;
        if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) == 0)
        {
            g_rawMode = true;
        }
    }

    signal(SIGTERM, onSignal);
    signal(SIGINT, onSignal);
    signal(SIGHUP, onSignal);
    signal(SIGWINCH, onResize);

    const string sequence = "\033[?1049h\033[?25l\033[H\033[2J";
    if (::write(STDOUT_FILENO, sequence.data(), sequence.size()) < 0)
    {
        return;
    }
    g_alternateScreen = true;
#endif
}

Terminal::~Terminal()
{
    restoreScreen();
}

int Terminal::width() const
{
#if defined(_WIN32)
    CONSOLE_SCREEN_BUFFER_INFO info {};
    const auto output = GetStdHandle(STD_OUTPUT_HANDLE);
    if (output != nullptr && output != INVALID_HANDLE_VALUE && GetConsoleScreenBufferInfo(output, &info))
    {
        const auto columns = info.srWindow.Right - info.srWindow.Left + 1;
        if (columns > 0)
        {
            return columns;
        }
    }
    return 80;
#else
    winsize size {};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) == 0 && size.ws_col > 0)
    {
        return size.ws_col;
    }
    return 80;
#endif
}

int Terminal::height() const
{
#if defined(_WIN32)
    CONSOLE_SCREEN_BUFFER_INFO info {};
    const auto output = GetStdHandle(STD_OUTPUT_HANDLE);
    if (output != nullptr && output != INVALID_HANDLE_VALUE && GetConsoleScreenBufferInfo(output, &info))
    {
        const auto rows = info.srWindow.Bottom - info.srWindow.Top + 1;
        if (rows > 0)
        {
            return rows;
        }
    }
    return 24;
#else
    winsize size {};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) == 0 && size.ws_row > 0)
    {
        return size.ws_row;
    }
    return 24;
#endif
}

bool Terminal::takeResized()
{
    if (g_resized == 0)
    {
        return false;
    }
    g_resized = 0;
    return true;
}

void Terminal::clear()
{
    const string sequence = "\033[H\033[2J";
    write(sequence);
}

void Terminal::moveTo(const int row, const int column)
{
    // One-based, as every terminal expects, and clamped so a form drawn beyond the window shows a
    // blank line rather than wrapping into the field below it.
    const auto r = row < 1 ? 1 : row;
    const auto c = column < 1 ? 1 : column;
    write("\033[" + to_string(r) + ";" + to_string(c) + "H");
}

void Terminal::write(const string& text)
{
    if (text.empty())
    {
        return;
    }
#if defined(_WIN32)
    const auto output = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD      mode = 0;
    if (output != nullptr && output != INVALID_HANDLE_VALUE && GetConsoleMode(output, &mode))
    {
        const auto wide = utf8ToWide(text);
        size_t written = 0;
        while (written < wide.size())
        {
            DWORD count = 0;
            if (!WriteConsoleW(output, wide.data() + written, static_cast<DWORD>(wide.size() - written), &count, nullptr) || count == 0)
            {
                return;
            }
            written += count;
        }
        return;
    }
    size_t written = 0;
    while (written < text.size())
    {
        DWORD count = 0;
        if (!WriteFile(output, text.data() + written, static_cast<DWORD>(text.size() - written), &count, nullptr) || count == 0)
        {
            return;
        }
        written += count;
    }
#else
    size_t written = 0;
    while (written < text.size())
    {
        const auto result = ::write(STDOUT_FILENO, text.data() + written, text.size() - written);
        if (result < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return;
        }
        written += static_cast<size_t>(result);
    }
#endif
}

void Terminal::flush() const
{
    // write() above is unbuffered, so there is nothing to flush; the method exists so that a
    // caller can say when a frame is complete.
}

KeyPress Terminal::readKey(const int timeoutMs)
{
#if defined(_WIN32)
    if (!g_pendingKeys.empty())
    {
        auto press = g_pendingKeys.front();
        g_pendingKeys.pop_front();
        return press;
    }
    const auto input = GetStdHandle(STD_INPUT_HANDLE);
    if (input == nullptr || input == INVALID_HANDLE_VALUE)
    {
        return {};
    }
    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(timeoutMs < 0 ? 0 : timeoutMs);
    for (;;)
    {
        DWORD wait = INFINITE;
        if (timeoutMs >= 0)
        {
            const auto now = GetTickCount64();
            if (now >= deadline)
            {
                return {};
            }
            wait = static_cast<DWORD>(deadline - now);
        }
        const auto ready = WaitForSingleObject(input, wait);
        if (ready == WAIT_TIMEOUT)
        {
            return {};
        }
        if (ready != WAIT_OBJECT_0)
        {
            return {};
        }
        INPUT_RECORD record {};
        DWORD        count = 0;
        if (!ReadConsoleInputW(input, &record, 1, &count) || count == 0)
        {
            return {};
        }
        if (record.EventType == WINDOW_BUFFER_SIZE_EVENT)
        {
            g_resized = 1;
            continue;
        }
        if (record.EventType == KEY_EVENT)
        {
            const auto& key = record.Event.KeyEvent;
            if (!key.bKeyDown)
            {
                continue;
            }
            auto press = translateConsoleKey(key);
            if (press.key == Key::None)
            {
                continue;
            }
            for (WORD repeat = 1; repeat < key.wRepeatCount && repeat < 32; ++repeat)
            {
                g_pendingKeys.push_back(press);
            }
            return press;
        }
    }
#else
    KeyPress press;

    auto byte = readByte(timeoutMs);
    if (byte < 0)
    {
        return press;
    }

    switch (byte)
    {
        case '\r':
        case '\n':
            press.key = Key::Enter;
            return press;
        case '\t':
            press.key = Key::Tab;
            return press;
        case 127:
        case 8:
            press.key = Key::Backspace;
            return press;
        case 27:
            break; // Possibly the start of a sequence; decided below.
        default:
            if (byte < 32)
            {
                return press;
            }
            break;
    }

    if (byte != 27)
    {
        // One UTF-8 code point, so a Cyrillic letter in a note arrives whole.
        string text(1, static_cast<char>(byte));
        const auto expected = byte >= 0xF0 ? 4 : byte >= 0xE0 ? 3 : byte >= 0xC0 ? 2 : 1;
        for (int index = 1; index < expected; ++index)
        {
            const auto next = readByte(50);
            if (next < 0)
            {
                break;
            }
            text += static_cast<char>(next);
        }
        press.key = Key::Character;
        press.text = text;
        return press;
    }

    // ESC: on its own it is the Escape key, followed by '[' or 'O' it introduces a sequence. The
    // wait is what tells the two apart on a terminal that sends a bare ESC. It is generous
    // because the bytes of a sequence do not always arrive together: a terminal behind ssh, or
    // one that paces its output, sent ESC and '[' further apart than the 30ms this used to allow,
    // and the sequence was then read as three ordinary keys - a key press that did nothing.
    const auto second = readByte(120);
    if (second < 0)
    {
        press.key = Key::Escape;
        return press;
    }
    if (second != '[' && second != 'O')
    {
        return press;
    }

    const auto third = readByte(120);
    if (third < 0)
    {
        return press;
    }

    switch (third)
    {
        case 'A':
            press.key = Key::Up;
            return press;
        case 'B':
            press.key = Key::Down;
            return press;
        case 'C':
            press.key = Key::Right;
            return press;
        case 'D':
            press.key = Key::Left;
            return press;
        case 'H':
            press.key = Key::Home;
            return press;
        case 'F':
            press.key = Key::End;
            return press;
        case 'Z':
            press.key = Key::BackTab;
            return press;
        case 'P':
            press.key = Key::F1;
            return press;
        case 'Q':
            press.key = Key::F2;
            return press;
        case 'R':
            press.key = Key::F3;
            return press;
        case 'S':
            press.key = Key::F4;
            return press;
        case 'T':
            press.key = Key::F6;
            return press;
        default:
            break;
    }

    if (third < '0' || third > '9')
    {
        return press;
    }

    // A number and then '~': xterm's spelling of the keys that have no letter code.
    string number(1, static_cast<char>(third));
    while (true)
    {
        const auto next = readByte(50);
        if (next < '0' || next > '9')
        {
            break;
        }
        number += static_cast<char>(next);
    }

    if (number == "1" || number == "7")
    {
        press.key = Key::Home;
    }
    else if (number == "4" || number == "8")
    {
        press.key = Key::End;
    }
    else if (number == "3")
    {
        press.key = Key::Delete;
    }
    else if (number == "5")
    {
        press.key = Key::PageUp;
    }
    else if (number == "6")
    {
        press.key = Key::PageDown;
    }
    else if (number == "14")
    {
        press.key = Key::F4;
    }
    else if (number == "15")
    {
        press.key = Key::F5;
    }
    else if (number == "17")
    {
        press.key = Key::F6;
    }
    else if (number == "18")
    {
        press.key = Key::F7;
    }
    else if (number == "19")
    {
        press.key = Key::F8;
    }
    else if (number == "20")
    {
        press.key = Key::F9;
    }
    else if (number == "21")
    {
        press.key = Key::F10;
    }
    return press;
#endif
}

int Terminal::displayWidth(const string& text)
{
    int columns = 0;
    for (size_t at = 0; at < text.size();)
    {
        const auto lead = static_cast<unsigned char>(text[at]);
        const auto length = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : lead >= 0xC0 ? 2 : 1;
        at += length;
        ++columns;
    }
    return columns;
}

size_t Terminal::lastCodePointBytes(const string& text)
{
    if (text.empty())
    {
        return 0;
    }
    size_t at = text.size();
    // Walk back over continuation bytes (10xxxxxx) to the start of the code point.
    while (at > 0 && (static_cast<unsigned char>(text[at - 1]) & 0xC0) == 0x80)
    {
        --at;
    }
    if (at > 0)
    {
        --at;
    }
    return text.size() - at;
}

bool editText(const KeyPress& press, string& text, size_t& cursor)
{
    if (cursor > text.size())
    {
        cursor = text.size();
    }
    switch (press.key)
    {
        case Key::Left:
            if (cursor > 0)
            {
                --cursor;
                while (cursor > 0 && (static_cast<unsigned char>(text[cursor]) & 0xC0) == 0x80)
                {
                    --cursor;
                }
            }
            return true;
        case Key::Right:
            if (cursor < text.size())
            {
                ++cursor;
                while (cursor < text.size() && (static_cast<unsigned char>(text[cursor]) & 0xC0) == 0x80)
                {
                    ++cursor;
                }
            }
            return true;
        case Key::Home:
            cursor = 0;
            return true;
        case Key::End:
            cursor = text.size();
            return true;
        case Key::Backspace:
            if (cursor > 0)
            {
                const auto bytes = Terminal::lastCodePointBytes(text.substr(0, cursor));
                text.erase(cursor - bytes, bytes);
                cursor -= bytes;
            }
            return true;
        case Key::Delete:
            if (cursor < text.size())
            {
                size_t end = cursor + 1;
                while (end < text.size() && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80)
                {
                    ++end;
                }
                text.erase(cursor, end - cursor);
            }
            return true;
        case Key::Character:
            text.insert(cursor, press.text);
            cursor += press.text.size();
            return true;
        default:
            return false;
    }
}

} // namespace tui
