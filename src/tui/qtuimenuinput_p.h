// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

#ifndef QTUIMENUINPUT_P_H
#define QTUIMENUINPUT_P_H

#include <string>

#ifdef Q_OS_WIN
#include <utility>
#include <windows.h>

inline const char *qtuiConsoleSequence(WORD key)
{
    switch (key) {
    case VK_UP:
        return "\033[A";
    case VK_DOWN:
        return "\033[B";
    case VK_RIGHT:
        return "\033[C";
    case VK_LEFT:
        return "\033[D";
    case VK_HOME:
        return "\033[H";
    case VK_END:
        return "\033[F";
    case VK_DELETE:
        return "\033[3~";
    case VK_PRIOR:
        return "\033[5~";
    case VK_NEXT:
        return "\033[6~";
    default:
        return nullptr;
    }
}

inline std::string qtuiMenuKey(const KEY_EVENT_RECORD &key, WCHAR &high)
{
    if (!key.bKeyDown)
        return {};
    const WCHAR unit = key.uChar.UnicodeChar;
    if (!unit) {
        const char *sequence = qtuiConsoleSequence(key.wVirtualKeyCode);
        return sequence ? sequence : "";
    }
    if (IS_HIGH_SURROGATE(unit)) {
        high = unit;
        return {};
    }

    const WCHAR units[] = {std::exchange(high, WCHAR{}), unit};
    const int   start   = units[0] && IS_LOW_SURROGATE(unit) ? 0 : 1;
    char        utf8[4];
    const int   size = WideCharToMultiByte(
        CP_UTF8, 0, units + start, 2 - start, utf8, sizeof utf8, nullptr, nullptr);
    return {utf8, static_cast<size_t>(size)};
}
#else
#include <poll.h>
#include <termios.h>
#include <unistd.h>
#endif

class QTuiMenuInput
{
public:
    QTuiMenuInput()
    {
#ifdef Q_OS_WIN
        restore = GetConsoleMode(input, &saved)
                  && SetConsoleMode(input, ENABLE_WINDOW_INPUT | ENABLE_EXTENDED_FLAGS);
#else
        if (tcgetattr(STDIN_FILENO, &saved) != 0)
            return;
        auto mode = saved;
        mode.c_lflag &= ~static_cast<tcflag_t>(ICANON | ECHO);
        mode.c_cc[VMIN]  = 1;
        mode.c_cc[VTIME] = 0;
        restore          = tcsetattr(STDIN_FILENO, TCSANOW, &mode) == 0;
#endif
    }

    QTuiMenuInput(const QTuiMenuInput &)            = delete;
    QTuiMenuInput &operator=(const QTuiMenuInput &) = delete;

    ~QTuiMenuInput()
    {
        if (!restore)
            return;
#ifdef Q_OS_WIN
        SetConsoleMode(input, saved);
#else
        tcsetattr(STDIN_FILENO, TCSANOW, &saved);
#endif
    }

    bool readByte(char *out, int timeoutMs)
    {
#ifdef Q_OS_WIN
        const auto start = GetTickCount64();
        while (!remaining) {
            const auto elapsed = GetTickCount64() - start;
            if (timeoutMs >= 0 && elapsed >= static_cast<ULONGLONG>(timeoutMs))
                return false;
            const DWORD  wait = timeoutMs < 0 ? INFINITE : static_cast<DWORD>(timeoutMs - elapsed);
            INPUT_RECORD event;
            DWORD        count = 0;
            if (WaitForSingleObject(input, wait) != WAIT_OBJECT_0
                || !ReadConsoleInputW(input, &event, 1, &count) || !count)
                return false;
            if (event.EventType != KEY_EVENT)
                continue;
            bytes = qtuiMenuKey(event.Event.KeyEvent, high);
            if (!bytes.empty())
                remaining = event.Event.KeyEvent.wRepeatCount;
        }
        *out = bytes[position++];
        if (position == bytes.size()) {
            position = 0;
            --remaining;
        }
        return true;
#else
        if (timeoutMs >= 0) {
            pollfd fd{STDIN_FILENO, POLLIN, 0};
            if (poll(&fd, 1, timeoutMs) <= 0)
                return false;
        }
        return read(STDIN_FILENO, out, 1) == 1;
#endif
    }

    /* Consume a complete cursor or control sequence after Escape. */
    std::string readEscape()
    {
        char byte = 0;
        if (!readByte(&byte, 50) || (byte != '[' && byte != 'O'))
            return {};
        std::string key;
        while (readByte(&byte, 50)) {
            key.push_back(byte);
            if (byte >= '@' && byte <= '~')
                break;
        }
        return key;
    }

private:
    bool restore = false;
#ifdef Q_OS_WIN
    HANDLE      input     = GetStdHandle(STD_INPUT_HANDLE);
    DWORD       saved     = 0;
    WCHAR       high      = 0;
    WORD        remaining = 0;
    std::string bytes;
    size_t      position = 0;
#else
    termios saved{};
#endif
};

#endif // QTUIMENUINPUT_P_H
