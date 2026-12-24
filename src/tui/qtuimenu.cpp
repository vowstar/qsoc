// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

#include "tui/qtuimenu.h"
#include "common/qsocchoicesearch.h"
#include "tui/qtuimenuinput_p.h"
#include "tui/qtuitextlayout.h"

#include <QStringDecoder>

#include <cstdio>

#ifdef Q_OS_WIN
#include <windows.h>
#else
#include <sys/ioctl.h>
#include <unistd.h>
#endif

/* 256-palette colours used for the menu overlay. */
static constexpr int BG_NORMAL    = 237; /* dark warm gray  — menu background */
static constexpr int BG_HIGHLIGHT = 239; /* lighter gray    — selected row */
static constexpr int FG_TITLE     = 214; /* amber           — title text */
static constexpr int FG_NORMAL    = 223; /* warm cream      — item text */
static constexpr int FG_HINT      = 246; /* neutral gray    — hint + footer */
static constexpr int FG_HIGHLIGHT = 214; /* amber           — selected item */

static QStringList wrapMenuText(const QString &text, int width)
{
    QStringList rows;
    for (const QString &line : text.split('\n')) {
        QTuiStyledRun run;
        run.text = line;
        for (const auto &row : qtuiWrapStyledRuns({run}, 0, width)) {
            rows.append(qtuiLogicalText(row.runs));
        }
    }
    return rows;
}

static QString menuText(QString text)
{
    text.replace("\r\n", "\n");
    for (QChar &ch : text) {
        if (ch != '\n' && ch.category() == QChar::Other_Control) {
            ch = QLatin1Char(' ');
        }
    }
    return text;
}

static QString fitMenuLine(const QString &line, int menuW, int width)
{
    if (width < 3 && QTuiText::visualWidth(line) > width) {
        return QString(qMax(0, width), QLatin1Char('.'));
    }
    QString result = QTuiText::truncate(QString(line).replace('\n', ' '), width);
    result += QString(qMax(0, menuW - QTuiText::visualWidth(result)), QLatin1Char(' '));
    return result;
}

int QTuiMenu::lineCount() const
{
    /* title + items + footer */
    return static_cast<int>(items.size()) + 2;
}

void QTuiMenu::render(QTuiScreen &screen, int startY, int width)
{
    int menuW = qMin(computeBoxWidth(), width);

    /* Title row */
    screen.putString(
        0,
        startY,
        fitMenuLine(QStringLiteral("  ") + title, menuW, width),
        true,
        false,
        false,
        QTuiFgColor::Yellow,
        static_cast<QTuiBgColor>(BG_NORMAL));

    /* Items */
    for (int idx = 0; idx < items.size(); idx++) {
        const MenuItem &item = items[idx];
        QString         num  = QString("%1 %2 ")
                                   .arg(item.marked ? QLatin1Char('*') : QLatin1Char(' '))
                                   .arg(idx + 1, 2);
        QString         body = item.label;
        if (!item.hint.isEmpty()) {
            body += QStringLiteral(" ") + item.hint;
        }
        const QString line  = fitMenuLine(num + body, menuW, width);
        bool          isHL  = (idx == highlighted && colorEnabled);
        QTuiFgColor   fgCol = isHL ? static_cast<QTuiFgColor>(FG_HIGHLIGHT)
                                   : static_cast<QTuiFgColor>(FG_NORMAL);
        auto          bgCol = static_cast<QTuiBgColor>(isHL ? BG_HIGHLIGHT : BG_NORMAL);
        screen.putString(0, startY + 1 + idx, line, isHL, false, false, fgCol, bgCol);
    }

    /* Footer */
    QString hint = QString("  1-%1/Up/Down+Enter/Click/ESC").arg(items.size());
    screen.putString(
        0,
        startY + 1 + static_cast<int>(items.size()),
        fitMenuLine(hint, menuW, width),
        false,
        true,
        false,
        QTuiFgColor::Gray,
        static_cast<QTuiBgColor>(BG_NORMAL));
}

void QTuiMenu::setTitle(const QString &title)
{
    this->title = menuText(title);
}
void QTuiMenu::setItems(const QList<MenuItem> &items)
{
    this->items = items;
    for (int i = 0; i < this->items.size(); ++i) {
        auto &item = this->items[i];
        item.label = menuText(item.label);
        item.hint  = menuText(item.hint);
        if (item.marked) {
            highlighted = i;
        }
    }
}
void QTuiMenu::setHighlight(int index)
{
    highlighted = index;
}
void QTuiMenu::setColorEnabled(bool enabled)
{
    colorEnabled = enabled;
}
void QTuiMenu::setSearchable(bool enable)
{
    searchable = enable;
}

int QTuiMenu::computeBoxWidth() const
{
    int maxWidth = QTuiText::visualWidth(title) + 4;
    for (const auto &item : items) {
        int itemW = QTuiText::visualWidth(item.label) + QTuiText::visualWidth(item.hint) + 8;
        maxWidth  = qMax(maxWidth, itemW);
    }
    return maxWidth;
}

int QTuiMenu::exec()
{
    if (items.isEmpty()) {
        return -1;
    }

    int termW = 80;
    int termH = 24;
    {
#ifdef Q_OS_WIN
        CONSOLE_SCREEN_BUFFER_INFO csbi;
        if (GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &csbi)) {
            termW = csbi.srWindow.Right - csbi.srWindow.Left + 1;
            termH = csbi.srWindow.Bottom - csbi.srWindow.Top + 1;
        }
#else
        struct winsize winsz = {};
        if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &winsz) == 0) {
            if (winsz.ws_col > 0) {
                termW = winsz.ws_col;
            }
            if (winsz.ws_row > 0) {
                termH = winsz.ws_row;
            }
        }
#endif
    }

    const int itemsTotal = static_cast<int>(items.size());
    highlighted          = qBound(0, highlighted, itemsTotal - 1);
    const auto needsWrap = [termW](const QString &text, int prefix) {
        return text.contains('\n') || QTuiText::visualWidth(text) + prefix > termW;
    };
    bool review = !searchable && needsWrap(title, 2);
    if (!searchable) {
        for (const auto &item : items) {
            if (needsWrap(item.label + "  " + item.hint, 5)) {
                review = true;
                break;
            }
        }
    }
    if (review && (termH < 3 || termW < 6)) {
        return -1;
    }

    QStringList        question;
    QList<QStringList> descriptions;
    int                maxDetails = 1;
    if (review) {
        if (!title.isEmpty()) {
            question = wrapMenuText(title, termW);
        }
        for (const auto &item : items) {
            QStringList lines = wrapMenuText(item.label, termW);
            if (!item.hint.isEmpty()) {
                lines += wrapMenuText(item.hint, termW);
            }
            maxDetails = qMax(maxDetails, int(question.size() + lines.size()));
            descriptions.append(lines);
        }
    }

    /* Keep the item rows fixed while the selected description changes. */
    const int bodyRows         = qMax(2, termH - 4);
    const int headerRows       = qMin(maxDetails, bodyRows - qMin(itemsTotal, bodyRows / 2));
    const int visibleCount     = qMin(itemsTotal, bodyRows - headerRows);
    const int menuH            = visibleCount + headerRows + 1;
    const int menuW            = review ? termW : qMin(computeBoxWidth(), termW);
    const int startY           = qMin(qMax(0, termH - menuH), qMax(1, termH - 3 - menuH));
    int       detailOffset     = 0;
    int       detailIndex      = highlighted;
    auto      lastDetailOffset = [&]() {
        return review
                   ? qMax(0, int(question.size() + descriptions[highlighted].size()) - headerRows)
                   : 0;
    };

    const int   originalHighlight = highlighted;
    int         scrollOffset      = 0;
    QString     searchQuery;
    QStringList labels, hints;
    for (const auto &item : std::as_const(items)) {
        labels.append(item.label);
        hints.append(item.hint);
    }
    QSocChoiceSearch::Matches matches;
    const auto               &filteredIndices = matches.indices;
    auto                      rebuildFilter   = [&]() {
        matches      = QSocChoiceSearch::match(searchQuery, labels, hints);
        highlighted  = searchQuery.isEmpty() ? originalHighlight : 0;
        scrollOffset = 0;
    };
    rebuildFilter();

    auto ensureHighlightVisible = [&]() {
        const int visRows = qMin(filteredIndices.size(), static_cast<qsizetype>(visibleCount));
        if (visRows <= 0) {
            scrollOffset = 0;
            return;
        }
        if (highlighted < scrollOffset) {
            scrollOffset = highlighted;
        } else if (highlighted >= scrollOffset + visRows) {
            scrollOffset = highlighted - visRows + 1;
        }
        if (scrollOffset < 0) {
            scrollOffset = 0;
        }
        const int maxOffset = static_cast<int>(filteredIndices.size()) - visRows;
        if (scrollOffset > maxOffset) {
            scrollOffset = qMax(0, maxOffset);
        }
    };

    /* Render overlay using 256-palette background colours directly. */
    auto renderOverlay = [&]() {
        ensureHighlightVisible();
        if (detailIndex != highlighted) {
            detailIndex  = highlighted;
            detailOffset = 0;
        }

        for (int row = 0; row < menuH && (startY + row) < termH; row++) {
            fprintf(stdout, "\033[%d;1H\033[2K", startY + row + 1);
        }

        const int  filteredCount = static_cast<int>(filteredIndices.size());
        const bool scrollable    = filteredCount > visibleCount;
        const bool searching     = searchable && !searchQuery.isEmpty();

        for (int row = 0; row < menuH; row++) {
            fprintf(stdout, "\033[%d;1H", startY + row + 1);

            int bgColor = BG_NORMAL;
            int fgColor = FG_NORMAL;

            if (row < headerRows) {
                fgColor = FG_TITLE;
            } else if (row == menuH - 1) {
                fgColor = FG_HINT;
            } else {
                const int visIdx = scrollOffset + row - headerRows;
                if (visIdx == highlighted && visIdx < filteredCount) {
                    bgColor = BG_HIGHLIGHT;
                    fgColor = FG_HIGHLIGHT;
                }
            }

            fprintf(stdout, "\033[38;5;%d;48;5;%dm", fgColor, bgColor);

            /* Build the line content. */
            QString line;
            if (review && row < headerRows) {
                const auto &description = descriptions[highlighted];
                const int padding = qMax(0, headerRows - int(question.size() + description.size()));
                const int idx     = detailOffset + row - padding;
                line = idx < question.size() ? question.value(idx)
                                             : description.value(idx - question.size());
            } else if (row == 0) {
                line = QStringLiteral("  ") + title;
                if (searching) {
                    line += QString(" [%1/%2 of %3]")
                                .arg(filteredCount == 0 ? 0 : highlighted + 1)
                                .arg(filteredCount)
                                .arg(itemsTotal);
                } else if (scrollable) {
                    line += QString(" [%1/%2]").arg(highlighted + 1).arg(itemsTotal);
                }
            } else if (row == menuH - 1) {
                if (review) {
                    const bool more = detailOffset < lastDetailOffset();
                    line            = more ? QStringLiteral("PgDn: read more")
                                           : QStringLiteral("Enter: confirm");
                    line += QString("  [%1/%2]  PgUp/PgDn  Up/Down  Esc")
                                .arg(highlighted + 1)
                                .arg(itemsTotal);
                } else if (searchable) {
                    line            = (matches.suggested ? QStringLiteral("  Tab: ")
                                                         : QStringLiteral("  Search: "))
                                      + searchQuery + QStringLiteral("_");
                    const auto keys = QStringLiteral("  Up/Down  Enter  Esc");
                    if (searchQuery.isEmpty() && line.size() + keys.size() <= menuW) {
                        line += keys;
                    }
                } else if (scrollable) {
                    line = QStringLiteral("  Up/Down/Wheel+Enter/ESC");
                } else {
                    line = QString("  1-%1/Up/Down+Enter/Click/ESC").arg(items.size());
                }
            } else {
                const int visIdx = scrollOffset + row - headerRows;
                if (visIdx < 0 || visIdx >= filteredCount) {
                    line = QString();
                } else {
                    const int       rawIdx = filteredIndices[visIdx];
                    const MenuItem &item   = items[rawIdx];
                    const QChar     mark   = item.marked ? QLatin1Char('*') : QLatin1Char(' ');
                    if (searchable) {
                        const QChar cursor = visIdx == highlighted ? QLatin1Char('>')
                                                                   : QLatin1Char(' ');
                        line = QString("%1%2 %3").arg(cursor).arg(mark).arg(item.label);
                    } else {
                        line = QString("%1 %2 %3").arg(mark).arg(rawIdx + 1, 2).arg(item.label);
                    }
                    if (!review && !item.hint.isEmpty()) {
                        line += QStringLiteral("  ") + item.hint;
                    }
                }
            }

            /* Pad to menu width and print. */
            fputs(fitMenuLine(line, menuW, termW).toUtf8().constData(), stdout);
            fputs("\033[0m", stdout);
        }
        fputs("\033[?25l", stdout);
        fflush(stdout);
    };

    renderOverlay();

    QTuiMenuInput input;
    int           result = -1;
    bool          done   = false;

    auto moveUp = [&]() {
        const int count = static_cast<int>(filteredIndices.size());
        if (count <= 0) {
            return;
        }
        highlighted = (highlighted <= 0) ? count - 1 : highlighted - 1;
    };
    auto moveDown = [&]() {
        const int count = static_cast<int>(filteredIndices.size());
        if (count <= 0) {
            return;
        }
        highlighted = (highlighted + 1) % count;
    };
    auto scrollDetails = [&](int rows) {
        detailOffset = qBound(0, detailOffset + rows, lastDetailOffset());
        renderOverlay();
    };
    auto choose = [&](int index) {
        if (index < 0 || index >= filteredIndices.size()) {
            return;
        }
        if (review && index != highlighted) {
            highlighted = index;
            renderOverlay();
            return;
        }
        if (detailOffset < lastDetailOffset()) {
            scrollDetails(headerRows);
            return;
        }
        highlighted = index;
        result      = filteredIndices[index];
        done        = true;
    };

    auto handleMouse = [&](const std::string &sequence) {
        const auto params = QByteArray::fromStdString(sequence).sliced(1, sequence.size() - 2);
        const auto parts  = params.split(';');
        if (parts.size() != 3)
            return;
        bool      valid = false;
        const int flags = parts[0].toInt(&valid);
        if (!valid || flags < 0)
            return;
        /* Ignore modifiers, but keep motion and button bits. */
        const int  button   = flags & ~(4 | 8 | 16);
        const int  col      = parts[1].toInt();
        const int  row      = parts[2].toInt();
        const int  firstRow = startY + headerRows + 1;
        const bool inside   = col >= 1 && col <= menuW;
        if (button == 0 && inside && row >= firstRow && row < firstRow + visibleCount)
            choose(scrollOffset + (row - firstRow));
        if (button != 64 && button != 65)
            return;
        if (review && inside && row > startY && row < firstRow) {
            scrollDetails(button == 64 ? -1 : 1);
            return;
        }
        if (button == 64)
            moveUp();
        else
            moveDown();
        renderOverlay();
    };

    QStringDecoder utf8(QStringDecoder::Utf8);
    char           byte = 0;
    while (!done && input.readByte(&byte, -1)) {
        if (byte == 0x1B) {
            const auto key = input.readEscape();
            if (key.empty()) {
                if (searchQuery.isEmpty())
                    break;
                searchQuery.clear();
                rebuildFilter();
                renderOverlay();
            } else if (key == "A" || key == "B") {
                if (key == "A")
                    moveUp();
                else
                    moveDown();
                renderOverlay();
            } else if (review && (key == "5~" || key == "6~")) {
                scrollDetails(key == "5~" ? -headerRows : headerRows);
            } else if (key.front() == '<' && key.back() == 'M') {
                handleMouse(key);
            }
        } else if (
            searchable && (byte == '\t' || (matches.suggested && (byte == '\r' || byte == '\n')))) {
            if (!filteredIndices.isEmpty()) {
                const int selected = filteredIndices[highlighted];
                searchQuery        = labels[selected];
                rebuildFilter();
                highlighted = filteredIndices.indexOf(selected);
                renderOverlay();
            }
        } else if (byte == '\r' || byte == '\n') {
            choose(highlighted);
        } else if (searchable && (byte == 0x7F || byte == 0x08 || byte == 0x15)) {
            if (!searchQuery.isEmpty()) {
                if (byte == 0x15)
                    searchQuery.clear();
                else
                    searchQuery.chop(searchQuery.back().isLowSurrogate() ? 2 : 1);
                rebuildFilter();
                renderOverlay();
            }
        } else if (searchable && static_cast<unsigned char>(byte) >= 0x20) {
            const QString text = utf8(QByteArrayView(&byte, 1));
            if (text.isEmpty())
                continue;
            searchQuery += text;
            rebuildFilter();
            renderOverlay();
        } else if (!searchable && byte >= '1' && byte <= '9') {
            choose(byte - '1');
        } else if (byte == 0x03) {
            done = true;
        } else if (!searchable && byte == 'q') {
            done = true;
        }
    }

    fputs("\033[?25h", stdout);
    fflush(stdout);

    highlighted = result >= 0 ? result : originalHighlight;
    return result;
}
