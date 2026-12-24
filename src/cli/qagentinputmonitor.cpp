// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

#include "cli/qagentinputmonitor.h"

#include "common/qsocinterrupt.h"
#include "tui/qtuigraphics.h"

#ifdef Q_OS_WIN
#include <io.h>
#else
#include <sys/ioctl.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cstring>
#include <utility>

#include <QPointer>
#include <QTimer>

QAgentInputMonitor::QAgentInputMonitor(QObject *parent)
    : QObject(parent)
{}

QAgentInputMonitor::~QAgentInputMonitor()
{
    (void) stop();
}

void QAgentInputMonitor::processConsoleCharacter(char16_t character, quint16 repeat)
{
    if (repeat == 0)
        return;
    const QPointer<QAgentInputMonitor> self(this);
    const quint64                      generation = consoleGeneration;
    const auto deliver = [self, generation](const QString &text, quint16 count) {
        const QByteArray bytes = text.toUtf8();
        for (quint16 index = 0; index < count; ++index) {
            if (!self || self->consoleGeneration != generation)
                return false;
            self->processBytes(bytes.constData(), static_cast<int>(bytes.size()));
        }
        return self && self->consoleGeneration == generation;
    };
    if (consoleHighSurrogate != 0) {
        const char16_t high     = std::exchange(consoleHighSurrogate, 0);
        const quint16  previous = std::exchange(consoleHighRepeat, 0);
        if (QChar::isLowSurrogate(character)) {
            const char16_t pair[] = {high, character};
            const quint16  paired = std::min<quint16>(previous, repeat);
            if (!deliver(QString::fromUtf16(pair, 2), paired))
                return;
            deliver(
                QString(QChar::ReplacementCharacter), std::max<quint16>(previous, repeat) - paired);
            return;
        }
        if (!deliver(QString(QChar::ReplacementCharacter), previous))
            return;
    }
    if (QChar::isHighSurrogate(character)) {
        consoleHighSurrogate = character;
        consoleHighRepeat    = repeat;
        return;
    }
    deliver(
        QString(QChar(QChar::isLowSurrogate(character) ? QChar::ReplacementCharacter : character)),
        repeat);
}

#ifdef Q_OS_WIN
void QAgentInputMonitor::processConsoleSequence(const QByteArray &bytes, quint16 repeat)
{
    const QPointer<QAgentInputMonitor> self(this);
    const quint64                      generation = consoleGeneration;
    for (quint16 count = 0; count < repeat; ++count) {
        for (const char byte : bytes) {
            if (!self || self->consoleGeneration != generation)
                return;
            processConsoleCharacter(static_cast<unsigned char>(byte));
        }
    }
}

void QAgentInputMonitor::processConsoleKey(const KEY_EVENT_RECORD &key)
{
    const DWORD state     = key.dwControlKeyState;
    const bool  control   = state & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED);
    const bool  alt       = state & (LEFT_ALT_PRESSED | RIGHT_ALT_PRESSED);
    const bool  shift     = state & SHIFT_PRESSED;
    char16_t    character = key.uChar.UnicodeChar;
    if (!key.bKeyDown) {
        if (key.wVirtualKeyCode == VK_MENU && (state & NUMLOCK_ON) && character != 0)
            processConsoleCharacter(character, key.wRepeatCount);
        return;
    }
    if (character == '\r' && (shift || alt || control))
        character = '\n';
    if (character == '\t' && shift) {
        processConsoleSequence("\033[Z", key.wRepeatCount);
        return;
    }
    if (character != 0) {
        const bool altPrefix = alt && !control && character != '\n' && key.wVirtualKeyCode != 0
                               && key.wVirtualKeyCode != VK_PACKET;
        if (altPrefix) {
            const QPointer<QAgentInputMonitor> self(this);
            const quint64                      generation = consoleGeneration;
            for (quint16 count = 0; count < key.wRepeatCount; ++count) {
                if (!self || self->consoleGeneration != generation)
                    return;
                processConsoleCharacter(u'\033');
                if (!self || self->consoleGeneration != generation)
                    return;
                processConsoleCharacter(character);
            }
        } else {
            processConsoleCharacter(character, key.wRepeatCount);
        }
        return;
    }
    if (alt && !shift && !control
        && (key.wVirtualKeyCode == VK_LEFT || key.wVirtualKeyCode == VK_RIGHT)) {
        processConsoleSequence(
            key.wVirtualKeyCode == VK_LEFT ? "\033[1;3D" : "\033[1;3C", key.wRepeatCount);
        return;
    }
    if (shift || alt || control)
        return;
    const char *sequence = nullptr;
    switch (key.wVirtualKeyCode) {
    case VK_UP:
        sequence = "\033[A";
        break;
    case VK_DOWN:
        sequence = "\033[B";
        break;
    case VK_RIGHT:
        sequence = "\033[C";
        break;
    case VK_LEFT:
        sequence = "\033[D";
        break;
    case VK_HOME:
        sequence = "\033[H";
        break;
    case VK_END:
        sequence = "\033[F";
        break;
    case VK_DELETE:
        sequence = "\033[3~";
        break;
    case VK_PRIOR:
        sequence = "\033[5~";
        break;
    case VK_NEXT:
        sequence = "\033[6~";
        break;
    default:
        break;
    }
    if (sequence)
        processConsoleSequence(sequence, key.wRepeatCount);
}

void QAgentInputMonitor::processConsoleRecord(const INPUT_RECORD &record, int left, int top)
{
    if (record.EventType == KEY_EVENT) {
        processConsoleKey(record.Event.KeyEvent);
        return;
    }
    if (record.EventType == FOCUS_EVENT) {
        const bool focused = record.Event.FocusEvent.bSetFocus != FALSE;
        if (focused != focused_) {
            focused_ = focused;
            emit terminalFocusChanged(focused);
        }
        return;
    }
    if (record.EventType != MOUSE_EVENT)
        return;
    const auto &mouse   = record.Event.MouseEvent;
    const DWORD buttons = mouse.dwButtonState & 0xffff;
    const DWORD changed = buttons ^ consoleMouseButtons;
    consoleMouseButtons = buttons;
    const int col       = mouse.dwMousePosition.X - left + 1;
    const int row       = mouse.dwMousePosition.Y - top + 1;
    if (mouse.dwEventFlags == MOUSE_WHEELED) {
        const auto delta = static_cast<short>(HIWORD(mouse.dwButtonState));
        if (delta != 0)
            emit mouseWheel(delta > 0 ? 0 : 1);
    } else if (mouse.dwEventFlags == MOUSE_MOVED) {
        if (buttons & FROM_LEFT_1ST_BUTTON_PRESSED)
            emit mouseDrag(col, row);
    } else if (changed & FROM_LEFT_1ST_BUTTON_PRESSED) {
        emit mouseClick(0, col, row, buttons & FROM_LEFT_1ST_BUTTON_PRESSED);
    }
}
#endif

int QAgentInputMonitor::utf8SeqLen(unsigned char lead)
{
    if ((lead & 0x80) == 0) {
        return 1;
    }
    if ((lead & 0xE0) == 0xC0) {
        return 2;
    }
    if ((lead & 0xF0) == 0xE0) {
        return 3;
    }
    if ((lead & 0xF8) == 0xF0) {
        return 4;
    }
    return 1;
}

bool QAgentInputMonitor::isUtf8Continuation(unsigned char byte)
{
    return (byte & 0xC0) == 0x80;
}

void QAgentInputMonitor::insertAtCursor(const QString &decoded)
{
    cancelDoubleEscArming();
    pushUndoSnapshot(/*fromPrintable=*/true);
    inputBuffer.insert(cursorPos, decoded);
    cursorPos += decoded.size();
    emit inputChanged(inputBuffer);
}

void QAgentInputMonitor::pushUndoSnapshot(bool fromPrintable)
{
    /* Debounce rule: consecutive printable-character insertions within the
     * debounce window coalesce into a single snapshot so a burst of typing
     * undoes in one stroke. Any non-printable action always starts a new
     * snapshot — Ctrl+K, Ctrl+W, atomic chip delete, paste, etc. */
    const bool shouldCoalesce = fromPrintable && !undoStack.isEmpty()
                                && undoStack.last().fromPrintable && undoTimerValid
                                && undoTimer.elapsed() < UNDO_DEBOUNCE_MS;
    if (shouldCoalesce) {
        undoTimer.restart();
        return;
    }

    UndoSnapshot snap;
    snap.text          = inputBuffer;
    snap.cursorPos     = cursorPos;
    snap.fromPrintable = fromPrintable;
    undoStack.append(snap);
    if (undoStack.size() > UNDO_MAX_DEPTH) {
        undoStack.removeFirst();
    }
    undoTimer.restart();
    undoTimerValid = true;
}

void QAgentInputMonitor::clearUndoStack()
{
    undoStack.clear();
    undoTimerValid = false;
}

void QAgentInputMonitor::resetEscState()
{
    resetEscBuffer();
    doubleEscTimerValid = false;
}

void QAgentInputMonitor::emitBareEsc(bool clearInput)
{
    if (externalKeyConsumer_ && externalKeyConsumer_(Qt::Key_Escape)) {
        cancelDoubleEscArming();
        return;
    }
    if (clearInput && !submitBlocked) {
        inputBuffer.clear();
        cursorPos = 0;
        emit inputChanged(inputBuffer);
    }
    /* Double-Esc detection: if the previous bare Esc happened within
     * DOUBLE_ESC_WINDOW_MS and nothing else was typed in between, emit
     * escEscPressed() INSTEAD of escPressed(). Skipping escPressed on the
     * double-Esc case is important: REPL handlers typically quit the
     * surrounding promptLoop on bare Esc (to cancel input), which would
     * unwind the REPL iteration before the rewind picker can finish and
     * clear the input widget on the next cycle. Reset the timer after
     * reporting so three Escs in a row don't cascade into multiple
     * rewinds. */
    if (doubleEscTimerValid && doubleEscTimer.elapsed() < DOUBLE_ESC_WINDOW_MS) {
        doubleEscTimerValid = false;
        emit escEscPressed();
        return;
    }
    emit escPressed();
    doubleEscTimer.start();
    doubleEscTimerValid = true;
}

void QAgentInputMonitor::setInputBuffer(const QString &text)
{
    /* External rewrites (history recall, completion confirm, external editor
     * return, paste chip insert) capture an undo checkpoint so Ctrl+_ can
     * roll back the load. */
    pushUndoSnapshot(/*fromPrintable=*/false);
    inputBuffer = text;
    cursorPos   = inputBuffer.size();
    emit inputChanged(inputBuffer);
}

int QAgentInputMonitor::prevCharStep() const
{
    if (cursorPos >= 2 && inputBuffer[cursorPos - 1].isLowSurrogate()
        && inputBuffer[cursorPos - 2].isHighSurrogate()) {
        return 2;
    }
    return (cursorPos > 0) ? 1 : 0;
}

int QAgentInputMonitor::nextCharStep() const
{
    if (cursorPos + 1 < inputBuffer.size() && inputBuffer[cursorPos].isHighSurrogate()
        && inputBuffer[cursorPos + 1].isLowSurrogate()) {
        return 2;
    }
    return (cursorPos < inputBuffer.size()) ? 1 : 0;
}

void QAgentInputMonitor::moveCursorLeft()
{
    int step = prevCharStep();
    if (step > 0) {
        cursorPos -= step;
        emit inputChanged(inputBuffer);
    }
}

void QAgentInputMonitor::moveCursorRight()
{
    int step = nextCharStep();
    if (step > 0) {
        cursorPos += step;
        emit inputChanged(inputBuffer);
    }
}

void QAgentInputMonitor::insertCompletion(int atPos, const QString &replacement, QChar trailing)
{
    if (atPos < 0 || atPos >= static_cast<int>(inputBuffer.size())) {
        return;
    }
    /* Remove '@query' (from '@' at atPos up to current cursor) and
     * insert '@' + replacement + optional trailing char at atPos. */
    int removeLen = cursorPos - atPos;
    if (removeLen <= 0) {
        return;
    }
    inputBuffer.remove(atPos, removeLen);
    QString inserted = QLatin1Char('@') + replacement;
    if (!trailing.isNull()) {
        inserted.append(trailing);
    }
    inputBuffer.insert(atPos, inserted);
    cursorPos = atPos + static_cast<int>(inserted.size());
    emit inputChanged(inputBuffer);
}

void QAgentInputMonitor::setSubmitBlocked(bool blocked)
{
    submitBlocked = blocked;
}

void QAgentInputMonitor::submitNow()
{
    if (inputBuffer.isEmpty()) {
        return;
    }
    QString text = inputBuffer;
    inputBuffer.clear();
    cursorPos = 0;
    clearUndoStack();
    emit inputChanged(inputBuffer);
    emit inputReady(text);
}

void QAgentInputMonitor::handleEnterKey()
{
    /* Submit blocked (completion popup open): REPL owns Enter semantics */
    if (submitBlocked) {
        emit submitBlockedKey('E');
        return;
    }
    /* Backslash line continuation: trailing '\' + Enter → newline inserted, no submit.
     * Mirrors bash behavior: the backslash must be the last character of the buffer. */
    if (inputBuffer.endsWith(QLatin1Char('\\'))) {
        pushUndoSnapshot(/*fromPrintable=*/false);
        inputBuffer.chop(1);
        inputBuffer.append(QLatin1Char('\n'));
        int maxPos = static_cast<int>(inputBuffer.size());
        cursorPos  = qMin(cursorPos, maxPos);
        emit inputChanged(inputBuffer);
        return;
    }
    submitNow();
}

bool QAgentInputMonitor::parseModifiedEnter(const QByteArray &seq, int &mod)
{
    mod = 1;
    /* CSI u: ESC [ 13 [; mod] u */
    if (seq.endsWith('u') && seq.startsWith("\033[13")) {
        QByteArray params = seq.mid(4, seq.size() - 5);
        if (params.isEmpty()) {
            return true;
        }
        if (params.startsWith(';')) {
            bool valid  = false;
            int  parsed = params.mid(1).toInt(&valid);
            if (valid) {
                mod = parsed;
                return true;
            }
        }
        return false;
    }
    /* xterm modifyOtherKeys: ESC [ 27 ; mod ; 13 ~ */
    if (seq.endsWith('~') && seq.startsWith("\033[27;")) {
        QList<QByteArray> parts = seq.mid(5, seq.size() - 6).split(';');
        if (parts.size() == 2 && parts[1] == "13") {
            bool valid  = false;
            int  parsed = parts[0].toInt(&valid);
            if (valid) {
                mod = parsed;
                return true;
            }
        }
        return false;
    }
    return false;
}

void QAgentInputMonitor::insertText(const QString &text)
{
    if (!text.isEmpty()) {
        insertAtCursor(text);
    }
}

void QAgentInputMonitor::setAtomicPattern(const QRegularExpression &pattern)
{
    atomicPattern = pattern;
}

bool QAgentInputMonitor::findAtomicSpanAtCursor(bool forward, int &outStart, int &outLen) const
{
    outStart = -1;
    outLen   = 0;
    if (atomicPattern.pattern().isEmpty() || !atomicPattern.isValid()) {
        return false;
    }
    /* Only scan a reasonable window around the cursor so very long buffers
     * don't pay for a full re-match on every edit. 200 QChars is larger than
     * any realistic chip label. */
    const int scanRadius = 200;
    int       scanFrom   = qMax(0, cursorPos - scanRadius);
    int       scanTo     = qMin(static_cast<int>(inputBuffer.size()), cursorPos + scanRadius);
    QString   slice      = inputBuffer.mid(scanFrom, scanTo - scanFrom);

    auto iter = atomicPattern.globalMatch(slice);
    while (iter.hasNext()) {
        auto match    = iter.next();
        int  absStart = scanFrom + static_cast<int>(match.capturedStart(0));
        int  absEnd   = scanFrom + static_cast<int>(match.capturedEnd(0));

        /* For Backspace: cursor is inside the match OR directly at its end. */
        if (!forward) {
            if (cursorPos > absStart && cursorPos <= absEnd) {
                outStart = absStart;
                outLen   = absEnd - absStart;
                return true;
            }
        } else {
            /* For forward Delete: cursor is inside the match OR directly at its start. */
            if (cursorPos >= absStart && cursorPos < absEnd) {
                outStart = absStart;
                outLen   = absEnd - absStart;
                return true;
            }
        }
    }
    return false;
}

namespace {

/* First body byte of an APC graphics, DCS, or OSC reply after its introducer. */
bool isTerminalReplyStart(unsigned char intro, unsigned char first)
{
    const bool digit = first >= '0' && first <= '9';
    return (intro == '_' && first == 'G')
           || (intro == 'P' && (first == '>' || first == '+' || digit)) || (intro == ']' && digit);
}

} // namespace

void QAgentInputMonitor::consumeTerminalReply(unsigned char byte, bool *reprocess)
{
    constexpr qsizetype maxReplyBytes = 64 * 1024;
    terminalReplyBuffer.append(static_cast<char>(byte));
    if (terminalReplyEsc) {
        terminalReplyEsc = false;
        inTerminalReply  = false;
        if (byte == '\\') {
            QTuiGraphics::handleProbeReply(terminalReplyBuffer);
        } else {
            /* An unterminated reply ended here: this ESC opens a new sequence. */
            inEscSeq = true;
            escBuffer.clear();
            escBuffer.append('\x1b');
            *reprocess = true;
        }
        terminalReplyBuffer.clear();
        return;
    }
    if (byte == 0x1B) {
        terminalReplyEsc = true;
    } else if (byte == 0x07 || ++terminalReplyBytes > maxReplyBytes) {
        if (byte == 0x07)
            QTuiGraphics::handleProbeReply(terminalReplyBuffer);
        terminalReplyBuffer.clear();
        inTerminalReply = false;
    }
}

void QAgentInputMonitor::resetEscBuffer()
{
    escBuffer.clear();
    inEscSeq = false;
}

void QAgentInputMonitor::emitCtrlC(bool acknowledgeSignal)
{
    if (externalKeyConsumer_ && externalKeyConsumer_(int(Qt::CTRL) | Qt::Key_C)) {
        if (acknowledgeSignal)
            QSocInterrupt::acknowledge();
        return;
    }
    const bool hadInput = !inputBuffer.isEmpty();
    if (acknowledgeSignal)
        QSocInterrupt::acknowledge();
    inputBuffer.clear();
    cursorPos = 0;
    utf8Pending.clear();
    clearUndoStack();
    emit inputChanged(inputBuffer);
    emit ctrlCPressed(hadInput);
}

void QAgentInputMonitor::processEscSequence()
{
    if (escBuffer.size() < 2) {
        /* Only ESC so far — don't decide yet, wait for more data.
         * A 50ms timer will emit escPressed if nothing follows. */
        return;
    }

    /* Application cursor keys (SS3) share the CSI navigation actions. */
    if (escBuffer[1] == 'O') {
        if (escBuffer.size() < 3)
            return;
        if (!QByteArrayLiteral("ABCDHF").contains(escBuffer[2])) {
            resetEscBuffer();
            return;
        }
        escBuffer[1] = '[';
    }

    const int navigation = escBuffer == "\033[A"                             ? Qt::Key_Up
                           : escBuffer == "\033[B"                           ? Qt::Key_Down
                           : escBuffer == "\033[C"                           ? Qt::Key_Right
                           : escBuffer == "\033[D"                           ? Qt::Key_Left
                           : escBuffer == "\033[H" || escBuffer == "\033[1~" ? Qt::Key_Home
                           : escBuffer == "\033[F" || escBuffer == "\033[4~" ? Qt::Key_End
                           : escBuffer == "\033[Z"                           ? Qt::Key_Backtab
                           : escBuffer == "\033[3~"                          ? Qt::Key_Delete
                           : escBuffer == "\033[5~"                          ? Qt::Key_PageUp
                           : escBuffer == "\033[6~"                          ? Qt::Key_PageDown
                                                                             : 0;
    if (navigation && externalKeyConsumer_ && externalKeyConsumer_(navigation)) {
        cancelDoubleEscArming();
        resetEscBuffer();
        return;
    }
    /* ESC [ ... sequences (CSI) */
    if (escBuffer[1] == '[') {
        /* Need at least 3 bytes to determine CSI type */
        if (escBuffer.size() < 3) {
            return; /* Wait for more */
        }

        /* SGR mouse: ESC [ < btn ; x ; y M/m */
        if (escBuffer[2] == '<') {
            for (int idx = 3; idx < escBuffer.size(); idx++) {
                char chr = escBuffer[idx];
                if (chr == 'M' || chr == 'm') {
                    QByteArray        params = escBuffer.mid(3, idx - 3);
                    QList<QByteArray> parts  = params.split(';');
                    if (parts.size() == 3) {
                        int  btnFlags = parts[0].toInt();
                        int  mouseCol = parts[1].toInt();
                        int  mouseRow = parts[2].toInt();
                        bool pressed  = (chr == 'M');
                        bool isWheel  = (btnFlags & 64) != 0;

                        bool isDrag = (btnFlags & 32) != 0;

                        if (isWheel) {
                            emit mouseWheel(btnFlags & 3);
                        } else if (isDrag) {
                            emit mouseDrag(mouseCol, mouseRow);
                        } else {
                            emit mouseClick(btnFlags & 3, mouseCol, mouseRow, pressed);
                        }
                    }
                    cancelDoubleEscArming();
                    resetEscBuffer();
                    return;
                }
            }
            /* Incomplete SGR — wait for more */
            if (escBuffer.size() > 32) {
                resetEscBuffer(); /* Safety: drop oversized */
            }
            return;
        }

        /* Arrow keys and Home/End: ESC [ A/B/C/D/H/F (exactly 3 bytes).
         * Up/Down ('A'/'B') emit arrowKey for history navigation.
         * Left/Right ('C'/'D') move the cursor within the input buffer.
         * Home/End ('H'/'F') jump to start/end of current line. */
        if (escBuffer.size() == 3) {
            char last = escBuffer[2];
            if (last == 'A' || last == 'B') {
                emit arrowKey(last);
                cancelDoubleEscArming();
                resetEscBuffer();
                return;
            }
            if (last == 'C') {
                moveCursorRight();
                cancelDoubleEscArming();
                resetEscBuffer();
                return;
            }
            if (last == 'D') {
                moveCursorLeft();
                cancelDoubleEscArming();
                resetEscBuffer();
                return;
            }
            if (last == 'H') {
                int oldPos = cursorPos;
                while (cursorPos > 0 && inputBuffer[cursorPos - 1] != QLatin1Char('\n')) {
                    cursorPos--;
                }
                if (cursorPos != oldPos) {
                    emit inputChanged(inputBuffer);
                }
                cancelDoubleEscArming();
                resetEscBuffer();
                return;
            }
            if (last == 'F') {
                int oldPos = cursorPos;
                while (cursorPos < static_cast<int>(inputBuffer.size())
                       && inputBuffer[cursorPos] != QLatin1Char('\n')) {
                    cursorPos++;
                }
                if (cursorPos != oldPos) {
                    emit inputChanged(inputBuffer);
                }
                cancelDoubleEscArming();
                resetEscBuffer();
                return;
            }
            /* Shift+Tab (ESC [ Z): toggle plan mode, like a permission-mode
             * cycle. Independent of Tab, which only confirms popups. */
            if (last == 'Z') {
                emit planModeToggleRequested();
                cancelDoubleEscArming();
                resetEscBuffer();
                return;
            }
            /* Terminal focus reporting (DECSET 1004): ESC [ I = focus in,
             * ESC [ O = focus out. These are CSI finals, distinct from the
             * SS3 "ESC O" arrow prefix. Track state, emit only on change. */
            if (last == 'I' || last == 'O') {
                const bool nowFocused = (last == 'I');
                if (nowFocused != focused_) {
                    focused_ = nowFocused;
                    emit terminalFocusChanged(focused_);
                }
                cancelDoubleEscArming();
                resetEscBuffer();
                return;
            }
        }

        /* Other CSI: check if final byte received (0x40-0x7E) */
        char last = escBuffer[escBuffer.size() - 1];
        if (last >= 0x40 && last <= 0x7E) {
            /* Bracketed paste markers: ESC [ 200 ~ (start), ESC [ 201 ~ (end) */
            if (escBuffer == QByteArray("\033[200~")) {
                inBracketedPaste = true;
                pastedBuffer.clear();
                cancelDoubleEscArming();
                resetEscBuffer();
                return;
            }
            if (escBuffer == QByteArray("\033[201~")) {
                inBracketedPaste = false;
                /* Decode the accumulated paste as UTF-8 and hand it off to
                 * the REPL. The monitor intentionally does NOT insert the
                 * content itself — the REPL decides between literal insert
                 * and a "[Pasted text #N +M lines]" chip based on size. */
                QString decoded = QString::fromUtf8(pastedBuffer);
                pastedBuffer.clear();
                emit pastedReceived(decoded);
                cancelDoubleEscArming();
                resetEscBuffer();
                return;
            }
            /* Alt+Left / Alt+Right (CSI 1;3D / 1;3C) cycle the agent view.
             * ESC then b/f is word motion in line editors and stays text. */
            if (escBuffer == QByteArray("\033[1;3D") || escBuffer == QByteArray("\033[1;3C")) {
                emit agentCycleRequested(escBuffer.endsWith('C') ? 1 : -1);
                cancelDoubleEscArming();
                resetEscBuffer();
                return;
            }
            /* ESC [ 1 ~ = Home */
            if (escBuffer == QByteArray("\033[1~")) {
                int oldPos = cursorPos;
                while (cursorPos > 0 && inputBuffer[cursorPos - 1] != QLatin1Char('\n')) {
                    cursorPos--;
                }
                if (cursorPos != oldPos) {
                    emit inputChanged(inputBuffer);
                }
                cancelDoubleEscArming();
                resetEscBuffer();
                return;
            }
            /* ESC [ 5 ~ = PageUp, ESC [ 6 ~ = PageDown. REPL binds these
             * to the scrollback viewport so long output (/help, diffs,
             * context dumps) is reachable without mouse wheel. */
            if (escBuffer == QByteArray("\033[5~")) {
                emit pageKey(0);
                cancelDoubleEscArming();
                resetEscBuffer();
                return;
            }
            if (escBuffer == QByteArray("\033[6~")) {
                emit pageKey(1);
                cancelDoubleEscArming();
                resetEscBuffer();
                return;
            }
            /* ESC [ 4 ~ = End */
            if (escBuffer == QByteArray("\033[4~")) {
                int oldPos = cursorPos;
                while (cursorPos < static_cast<int>(inputBuffer.size())
                       && inputBuffer[cursorPos] != QLatin1Char('\n')) {
                    cursorPos++;
                }
                if (cursorPos != oldPos) {
                    emit inputChanged(inputBuffer);
                }
                cancelDoubleEscArming();
                resetEscBuffer();
                return;
            }
            /* ESC [ 3 ~ = Delete (delete char at cursor, surrogate + atomic-aware) */
            if (escBuffer == QByteArray("\033[3~")) {
                int atomicStart = -1;
                int atomicLen   = 0;
                if (findAtomicSpanAtCursor(/*forward=*/true, atomicStart, atomicLen)) {
                    pushUndoSnapshot(/*fromPrintable=*/false);
                    inputBuffer.remove(atomicStart, atomicLen);
                    cursorPos = atomicStart;
                    emit inputChanged(inputBuffer);
                    cancelDoubleEscArming();
                    resetEscBuffer();
                    return;
                }
                int step = nextCharStep();
                if (step > 0) {
                    pushUndoSnapshot(/*fromPrintable=*/false);
                    inputBuffer.remove(cursorPos, step);
                    emit inputChanged(inputBuffer);
                }
                cancelDoubleEscArming();
                resetEscBuffer();
                return;
            }
            /* Enter delivered as an escape sequence: kitty-style CSI u
             * (ESC [ 13 ; mod u) or xterm modifyOtherKeys
             * (ESC [ 27 ; mod ; 13 ~). Shift/Alt/Ctrl+Enter insert a
             * newline; an unmodified CSI-u Enter submits like CR. */
            int enterMod = 1;
            if (parseModifiedEnter(escBuffer, enterMod)) {
                cancelDoubleEscArming();
                resetEscBuffer();
                if (externalKeyConsumer_
                    && externalKeyConsumer_(
                        int(Qt::Key_Return) | (enterMod > 1 ? int(Qt::SHIFT) : 0)))
                    return;
                if (enterMod > 1) {
                    insertAtCursor(QStringLiteral("\n"));
                } else {
                    handleEnterKey();
                }
                return;
            }
            cancelDoubleEscArming();
            QTuiGraphics::handleProbeReply(escBuffer);
            resetEscBuffer();
            return;
        }

        /* Still incomplete */
        if (escBuffer.size() > 32) {
            resetEscBuffer();
        }
        return;
    }

    /* Alt+Enter (ESC CR / ESC LF), also what some editor terminals send
     * for a Shift+Enter keybinding: insert a newline. */
    if (escBuffer.size() == 2 && (escBuffer[1] == '\r' || escBuffer[1] == '\n')) {
        cancelDoubleEscArming();
        resetEscBuffer();
        if (externalKeyConsumer_ && externalKeyConsumer_(int(Qt::ALT) | Qt::Key_Return))
            return;
        insertAtCursor(QStringLiteral("\n"));
        return;
    }

    /* ESC + non-[ : unknown sequence — treat as bare ESC */
    emitBareEsc();
    resetEscBuffer();
}

void QAgentInputMonitor::processBytes(const char *data, int len)
{
    for (int i = 0; i < len; i++) {
        auto byte = static_cast<unsigned char>(data[i]);

        /* Double-Esc gate: a standalone non-Esc byte (one that is neither
         * starting a new ESC sequence nor continuing an in-progress one)
         * cancels any pending "first Esc armed" state. Continuation bytes
         * of an existing ESC sequence (inEscSeq == true) are part of the
         * SAME keystroke as the leading 0x1B and must be handled by the
         * action branches inside processEscSequence, which call
         * cancelDoubleEscArming() themselves. */
        if (byte != 0x1B && !inEscSeq) {
            cancelDoubleEscArming();
        }

        /* Ctrl+X chord: waiting for second key of the two-key sequence.
         * Ctrl+X Ctrl+E → external editor. Any other byte cancels the
         * chord and falls through to normal processing (reprocess via i--). */
        if (inCtrlXChord) {
            inCtrlXChord = false;
            if (byte == 0x05) { /* Ctrl+E */
                emit externalEditorRequested();
                continue;
            }
            /* Not a recognized chord — reprocess this byte normally */
            i--;
            continue;
        }

        if (inTerminalReply) {
            bool reprocess = false;
            consumeTerminalReply(byte, &reprocess);
            if (reprocess)
                i--;
            continue;
        }

        /* Continue accumulating ESC sequence */
        if (inEscSeq) {
            /* Edge case: two ESC bytes back-to-back in one read() burst. The
             * pending escBuffer only has a lone 0x1B and the new byte is
             * also 0x1B — that means the first Esc's 50ms timer never got
             * a chance to fire. Finalise the pending one as a bare Esc
             * (which may fire double-Esc if the previous one was armed),
             * then start a fresh ESC sequence for this new byte. */
            if (byte == 0x1B && escBuffer.size() == 1) {
                emitBareEsc(true);
                escBuffer.clear();
                escBuffer.append(static_cast<char>(byte));
                continue;
            }
            /* A terminal reply arrives as one burst: Alt+P, Alt+], and Alt+_
             * end the burst after their second byte, so they stay keys. */
            if (escBuffer.size() == 1 && !inBracketedPaste && i + 1 < len
                && isTerminalReplyStart(byte, static_cast<unsigned char>(data[i + 1]))) {
                resetEscBuffer();
                inTerminalReply     = true;
                terminalReplyEsc    = false;
                terminalReplyBytes  = 0;
                terminalReplyBuffer = QByteArray(1, '\x1b') + static_cast<char>(byte);
                continue;
            }
            escBuffer.append(static_cast<char>(byte));
            processEscSequence();
            continue;
        }

        /* Inside a bracketed paste: redirect every byte to the paste buffer
         * (including newlines and UTF-8 continuation bytes) so the REPL
         * receives the full payload as a single signal. ESC starts the
         * escape parser so the '[201~' end marker is still recognized. */
        if (inBracketedPaste) {
            if (byte == 0x1B) {
                inEscSeq = true;
                escBuffer.clear();
                escBuffer.append(static_cast<char>(byte));
                continue;
            }
            pastedBuffer.append(static_cast<char>(byte));
            continue;
        }

        /* UTF-8 multibyte assembly */
        if (!utf8Pending.isEmpty()) {
            if (isUtf8Continuation(byte)) {
                utf8Pending.append(static_cast<char>(byte));
                int expected = utf8SeqLen(static_cast<unsigned char>(utf8Pending[0]));
                if (static_cast<int>(utf8Pending.size()) >= expected) {
                    QString decoded = QString::fromUtf8(utf8Pending);
                    utf8Pending.clear();
                    if (!decoded.isEmpty()) {
                        insertAtCursor(decoded);
                    }
                }
            } else {
                utf8Pending.clear();
                i--;
            }
            continue;
        }

        if (byte > 0 && byte < 0x20 && byte != 0x1B && byte != 0x03 && externalKeyConsumer_
            && externalKeyConsumer_(
                byte == '\r' ? Qt::Key_Return : int(Qt::CTRL) | ('A' + byte - 1))) {
            continue;
        }

        /* Ctrl+C: interrupt. Use continue, NOT return, so multiple 0x03 in one
         * read() can all be processed (critical for double Ctrl+C detection).
         * With the POSIX signal bridge on, Ctrl-C arrives as SIGINT and never
         * as this byte; the branch stays for Windows and the bridge-off
         * fallback, feeding the same flow. */
        if (byte == 0x03) {
            emitCtrlC();
            continue;
        }

        /* Ctrl+X: start two-key chord (Ctrl+X Ctrl+E → external editor).
         * The next byte is interpreted by the chord branch at the top. */
        if (byte == 0x18) {
            inCtrlXChord = true;
            continue;
        }

        /* Ctrl+G: direct external editor trigger (readline-compatible alias) */
        if (byte == 0x07) {
            emit externalEditorRequested();
            continue;
        }

        /* Ctrl+R: reverse-i-search of input history */
        if (byte == 0x12) {
            emit historySearchRequested();
            continue;
        }

        /* Ctrl+T: toggle TODO list visibility */
        if (byte == 0x14) {
            emit toggleTodosRequested();
            continue;
        }

        /* Ctrl+L: force compositor repaint (readline-compatible redraw key) */
        if (byte == 0x0C) {
            emit redrawRequested();
            continue;
        }

        /* Ctrl+B: open the background-task overlay. Distinct from Ctrl+T
         * (todo visibility) so users can keep both bindings. */
        if (byte == 0x02) {
            emit taskOverlayRequested();
            continue;
        }

        /* Ctrl+Y: copy the currently-focused scrollback block. */
        if (byte == 0x19) {
            emit copyFocusedBlockRequested();
            continue;
        }

        /* External key consumer (modal overlays) sees printable bytes and
         * Return before they touch the buffer. ESC, Ctrl-keys, and arrow
         * escapes are still routed through their own signal paths above
         * so the overlay can react via its own handlers. */
        if (externalKeyConsumer_ && (byte == 0x0D || byte == 0x0A || byte >= 0x20)) {
            if (externalKeyConsumer_(byte))
                continue;
        }

        /* Ctrl+_: undo the last edit (readline-compatible undo key, 0x1F).
         * The stack holds PRE-mutation snapshots so we just pop and restore. */
        if (byte == 0x1F) {
            if (!undoStack.isEmpty()) {
                UndoSnapshot snap = undoStack.takeLast();
                inputBuffer       = snap.text;
                int maxPos        = static_cast<int>(inputBuffer.size());
                cursorPos         = qBound(0, snap.cursorPos, maxPos);
                emit inputChanged(inputBuffer);
            }
            continue;
        }

        /* ESC: start sequence buffering */
        if (byte == 0x1B) {
            inEscSeq = true;
            escBuffer.clear();
            escBuffer.append(static_cast<char>(byte));
            continue;
        }

        /* Ctrl+J (LF): insert a newline. The Enter key itself always
         * arrives as CR here (raw mode clears ICRNL/INLCR), so a lone LF
         * can only be Ctrl+J or a terminal keybinding sending a literal
         * newline. Works on every terminal, unlike Shift+Enter which
         * needs CSI u / modifyOtherKeys support. */
        if (byte == '\n') {
            insertAtCursor(QStringLiteral("\n"));
            continue;
        }

        /* Enter (CR): submit */
        if (byte == '\r') {
            handleEnterKey();
            continue;
        }

        /* Backspace: delete char at cursorPos-1 (surrogate-aware, atomic-aware) */
        if (byte == 0x7F || byte == '\b') {
            int atomicStart = -1;
            int atomicLen   = 0;
            if (findAtomicSpanAtCursor(/*forward=*/false, atomicStart, atomicLen)) {
                pushUndoSnapshot(/*fromPrintable=*/false);
                inputBuffer.remove(atomicStart, atomicLen);
                cursorPos = atomicStart;
                emit inputChanged(inputBuffer);
                continue;
            }
            int step = prevCharStep();
            if (step > 0) {
                pushUndoSnapshot(/*fromPrintable=*/false);
                inputBuffer.remove(cursorPos - step, step);
                cursorPos -= step;
                emit inputChanged(inputBuffer);
            }
            continue;
        }

        /* Ctrl-A: move to start of current line */
        if (byte == 0x01) {
            int oldPos = cursorPos;
            while (cursorPos > 0 && inputBuffer[cursorPos - 1] != QLatin1Char('\n')) {
                cursorPos--;
            }
            if (cursorPos != oldPos) {
                emit inputChanged(inputBuffer);
            }
            continue;
        }

        /* Ctrl-E: move to end of current line */
        if (byte == 0x05) {
            int oldPos = cursorPos;
            while (cursorPos < static_cast<int>(inputBuffer.size())
                   && inputBuffer[cursorPos] != QLatin1Char('\n')) {
                cursorPos++;
            }
            if (cursorPos != oldPos) {
                emit inputChanged(inputBuffer);
            }
            continue;
        }

        /* Ctrl-K: kill from cursor to end of current line */
        if (byte == 0x0B) {
            int end = cursorPos;
            while (end < static_cast<int>(inputBuffer.size())
                   && inputBuffer[end] != QLatin1Char('\n')) {
                end++;
            }
            if (end > cursorPos) {
                pushUndoSnapshot(/*fromPrintable=*/false);
                inputBuffer.remove(cursorPos, end - cursorPos);
                emit inputChanged(inputBuffer);
            }
            continue;
        }

        /* Ctrl-U: kill from start of current line to cursor.
         * When the cursor is already at the start of a line (i.e. there
         * is nothing to kill on this row), eat the preceding newline
         * instead so repeated Ctrl-U presses peel off one line at a
         * time and eventually empty a multi-line buffer. */
        if (byte == 0x15) {
            int start = cursorPos;
            while (start > 0 && inputBuffer[start - 1] != QLatin1Char('\n')) {
                start--;
            }
            if (start < cursorPos) {
                pushUndoSnapshot(/*fromPrintable=*/false);
                inputBuffer.remove(start, cursorPos - start);
                cursorPos = start;
                emit inputChanged(inputBuffer);
            } else if (cursorPos > 0 && inputBuffer[cursorPos - 1] == QLatin1Char('\n')) {
                pushUndoSnapshot(/*fromPrintable=*/false);
                inputBuffer.remove(cursorPos - 1, 1);
                cursorPos--;
                emit inputChanged(inputBuffer);
            }
            continue;
        }

        /* Ctrl-W: delete word back from cursor */
        if (byte == 0x17) {
            int end = cursorPos;
            /* Skip trailing spaces */
            while (end > 0 && inputBuffer[end - 1].isSpace()
                   && inputBuffer[end - 1] != QLatin1Char('\n')) {
                end--;
            }
            /* Skip non-space word chars */
            while (end > 0 && !inputBuffer[end - 1].isSpace()) {
                end--;
            }
            if (end < cursorPos) {
                pushUndoSnapshot(/*fromPrintable=*/false);
                inputBuffer.remove(end, cursorPos - end);
                cursorPos = end;
                emit inputChanged(inputBuffer);
            }
            continue;
        }

        /* Tab: when submit is blocked (completion popup open), Tab confirms.
         * On an empty buffer it offers to materialize predicted ghost text
         * (the REPL listens). Otherwise ignored: @file completion is
         * triggered live by the REPL on inputChanged, not by Tab. */
        if (byte == '\t') {
            if (submitBlocked) {
                emit submitBlockedKey('T');
            } else if (inputBuffer.isEmpty()) {
                emit tabOnEmptyBuffer();
            }
            continue;
        }

        /* UTF-8 multibyte leading byte */
        if (byte >= 0xC0) {
            utf8Pending.append(static_cast<char>(byte));
            continue;
        }

        /* Printable ASCII */
        if (byte >= 0x20 && byte <= 0x7E) {
            insertAtCursor(QString(QChar(byte)));
            continue;
        }
    }

    /* A reply that never reaches its terminator must not swallow the keyboard. */
    if (inTerminalReply) {
        const quint64 serial = ++terminalReplySerial;
        QTimer::singleShot(200, this, [this, serial]() {
            if (serial == terminalReplySerial)
                inTerminalReply = false;
        });
    }

    /* After processing all bytes: if we're in an ESC sequence with only the
     * ESC byte, schedule a delayed check. If no more bytes arrive within 50ms,
     * this was a bare ESC keypress. */
    if (inEscSeq && escBuffer.size() == 1) {
        /* Use guarded connection: if 'this' is destroyed before timer fires,
         * the connection is broken and lambda won't execute. */
        auto *guard = this;
        QTimer::singleShot(50, guard, [this]() {
            if (active && inEscSeq && escBuffer.size() == 1) {
                /* When submit is blocked (completion popup open), Esc only
                 * dismisses the popup — keep the input buffer intact. */
                emitBareEsc(true);
                resetEscBuffer();
            }
        });
    }
}

void QAgentInputMonitor::start(bool monitorInterrupt)
{
    if (active) {
        return;
    }
    ++consoleGeneration;
    consoleHighSurrogate = 0;
    consoleHighRepeat    = 0;
    if (!QSocInterrupt::finishForegroundHandoff()) {
        return;
    }

#ifdef Q_OS_WIN
    consoleMouseButtons = 0;
    origStdinHandle     = GetStdHandle(STD_INPUT_HANDLE);
    /* A real console gets raw mode; a redirected or headless stdin (pipes,
     * the test harness) has no console to configure, so skip it and still
     * activate, mirroring the POSIX non-tty path below. */
    const bool stdinIsConsole = origStdinHandle != INVALID_HANDLE_VALUE
                                && GetConsoleMode(origStdinHandle, &origConsoleMode);
    if (stdinIsConsole) {
        DWORD mode = origConsoleMode;
        mode &= ~(
            ENABLE_ECHO_INPUT | ENABLE_LINE_INPUT | ENABLE_PROCESSED_INPUT
            | ENABLE_VIRTUAL_TERMINAL_INPUT | ENABLE_QUICK_EDIT_MODE);
        mode |= ENABLE_WINDOW_INPUT | ENABLE_MOUSE_INPUT | ENABLE_EXTENDED_FLAGS;
        if (!SetConsoleMode(origStdinHandle, mode)) {
            return;
        }
        termiosSaved = true;
        /* Enable VT processing on stdout for ANSI escape output */
        HANDLE hOut    = GetStdHandle(STD_OUTPUT_HANDLE);
        DWORD  outMode = 0;
        GetConsoleMode(hOut, &outMode);
        SetConsoleMode(
            hOut, outMode | ENABLE_VIRTUAL_TERMINAL_PROCESSING | DISABLE_NEWLINE_AUTO_RETURN);
    }

    /* Poll console input with a 20ms timer */
    pollTimer = new QTimer(this);
    pollTimer->setInterval(20);
    connect(pollTimer, &QTimer::timeout, this, [this, monitorInterrupt]() {
        if (monitorInterrupt) {
            const int edges = QSocInterrupt::drainSignalPipe();
            for (int i = 0; i < edges; ++i)
                emitCtrlC(false);
        }
        DWORD numEvents = 0;
        if (!GetNumberOfConsoleInputEvents(origStdinHandle, &numEvents) || numEvents == 0) {
            return;
        }
        std::vector<INPUT_RECORD> records(std::min<DWORD>(numEvents, 128));
        DWORD                     numRead = 0;
        if (!ReadConsoleInputW(
                origStdinHandle, records.data(), static_cast<DWORD>(records.size()), &numRead)) {
            return;
        }
        const QPointer<QAgentInputMonitor> self(this);
        const quint64                      generation = consoleGeneration;
        for (DWORD i = 0; i < numRead; ++i) {
            if (!self || self->consoleGeneration != generation)
                return;
            CONSOLE_SCREEN_BUFFER_INFO output = {};
            if (records[i].EventType == MOUSE_EVENT)
                GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &output);
            processConsoleRecord(records[i], output.srWindow.Left, output.srWindow.Top);
        }
    });
    pollTimer->start();

    /* Enable bracketed paste + focus reporting (DECSET 1004), and request
     * xterm modifyOtherKeys level 1 so Shift+Enter gets its own encoding
     * (ESC [ 27 ; 2 ; 13 ~). Level 1 leaves well-known keys untouched;
     * terminals without the feature ignore the request. */
    fputs("\033[?2004h\033[?1004h\033[>4;1m", stdout);
    fflush(stdout);

    active = true;
#else
    /* The bridge keeps Ctrl-C observable while an SSH wait holds the event
     * loop. Without it, Ctrl-C stays on the byte path. */
    const bool sigBridge  = QSocInterrupt::bridgeReady();
    const bool stdinIsTty = ::isatty(STDIN_FILENO) == 1;
    if (stdinIsTty && !sigBridge && !QSocInterrupt::byteFallbackReady()) {
        return;
    }
    if (stdinIsTty) {
        if (tcgetattr(STDIN_FILENO, &origTermios) != 0) {
            return;
        }
        termiosSaved = true;

        struct termios raw = origTermios;
        raw.c_iflag &= ~static_cast<tcflag_t>(ICRNL | INLCR | IXON);
        raw.c_oflag &= ~static_cast<tcflag_t>(OPOST);
        if (sigBridge) {
            /* Raw mode owns these settings until stop() restores the exact
             * terminal state captured above. */
            raw.c_lflag &= ~static_cast<tcflag_t>(ICANON | ECHO);
            raw.c_lflag |= static_cast<tcflag_t>(ISIG | NOFLSH);
            raw.c_cc[VINTR] = 0x03;
            raw.c_cc[VSUSP] = _POSIX_VDISABLE;
            raw.c_cc[VQUIT] = _POSIX_VDISABLE;
#ifdef VDSUSP
            raw.c_cc[VDSUSP] = _POSIX_VDISABLE;
#endif
        } else {
            raw.c_lflag &= ~static_cast<tcflag_t>(ICANON | ECHO | ISIG);
        }
        raw.c_cc[VMIN]  = 0;
        raw.c_cc[VTIME] = 0;
        if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) != 0) {
            termiosSaved = false;
            return;
        }
        /* ICRNL already turned an Enter typed before raw mode into LF. */
        int queued = 0;
        if ((origTermios.c_iflag & ICRNL) != 0 && ioctl(STDIN_FILENO, FIONREAD, &queued) == 0)
            cookedBacklog = queued;
    }

    notifier = new QSocketNotifier(STDIN_FILENO, QSocketNotifier::Read, this);
    connect(notifier, &QSocketNotifier::activated, this, [this]() {
        char buf[4096];
        auto bytesRead = read(STDIN_FILENO, buf, sizeof(buf));
        if (bytesRead > 0) {
            restoreCookedEnter(buf, static_cast<int>(bytesRead));
            processBytes(buf, static_cast<int>(bytesRead));
        }
    });

    if (sigBridge && monitorInterrupt) {
        sigintNotifier
            = new QSocketNotifier(QSocInterrupt::signalReadFd(), QSocketNotifier::Read, this);
        connect(sigintNotifier, &QSocketNotifier::activated, this, [this]() {
            /* One byte per press preserves rapid double-press detection. */
            const int edges = QSocInterrupt::drainSignalPipe();
            for (int i = 0; i < edges; ++i) {
                emitCtrlC(false);
            }
        });
    }

    /* Enable bracketed paste + focus reporting (DECSET 1004), and request
     * xterm modifyOtherKeys level 1 so Shift+Enter gets its own encoding
     * (ESC [ 27 ; 2 ; 13 ~). Level 1 leaves well-known keys untouched;
     * terminals without the feature ignore the request. */
    {
        const char *seq     = "\033[?2004h\033[?1004h\033[>4;1m";
        ssize_t     written = write(STDOUT_FILENO, seq, strlen(seq));
        (void) written;
    }

    active = true;
#endif
}

bool QAgentInputMonitor::stop()
{
    ++consoleGeneration;
    consoleHighSurrogate = 0;
    consoleHighRepeat    = 0;
    if (!active) {
        return true;
    }

#ifdef Q_OS_WIN
    consoleMouseButtons = 0;
    if (termiosSaved && !SetConsoleMode(origStdinHandle, origConsoleMode)) {
        return false;
    }
    termiosSaved = false;

    if (pollTimer) {
        pollTimer->stop();
        delete pollTimer;
        pollTimer = nullptr;
    }

    /* Reset modifyOtherKeys, disable bracketed paste + focus reporting */
    fputs("\033[>4m\033[?2004l\033[?1004l", stdout);
    fflush(stdout);

#else
    if (termiosSaved && tcsetattr(STDIN_FILENO, TCSANOW, &origTermios) != 0) {
        return false;
    }
    termiosSaved  = false;
    cookedBacklog = 0;

    if (notifier) {
        delete notifier;
        notifier = nullptr;
    }
    if (sigintNotifier) {
        delete sigintNotifier;
        sigintNotifier = nullptr;
    }

    /* Reset modifyOtherKeys, disable bracketed paste + focus reporting. */
    {
        const char *seq     = "\033[>4m\033[?2004l\033[?1004l";
        ssize_t     written = write(STDOUT_FILENO, seq, strlen(seq));
        (void) written;
    }

#endif

    inputBuffer.clear();
    cursorPos = 0;
    utf8Pending.clear();
    consoleHighSurrogate = 0;
    consoleHighRepeat    = 0;
    resetEscBuffer();
    pastedBuffer.clear();
    clearUndoStack();
    inBracketedPaste = false;
    inCtrlXChord     = false;
    emit inputChanged(QString());

    active = false;
    return true;
}

#ifndef Q_OS_WIN
void QAgentInputMonitor::restoreCookedEnter(char *bytes, int size)
{
    const int count = qMin(size, cookedBacklog);
    std::replace(bytes, bytes + count, '\n', '\r');
    cookedBacklog -= count;
}
#endif

bool QAgentInputMonitor::isActive() const
{
    return active;
}

void QAgentInputMonitor::setExternalKeyConsumer(ExternalKeyConsumer consumer)
{
    externalKeyConsumer_ = std::move(consumer);
}

#include "moc_qagentinputmonitor.cpp"
