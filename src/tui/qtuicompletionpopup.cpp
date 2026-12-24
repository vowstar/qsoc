// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

#include "tui/qtuicompletionpopup.h"

/* Shared menu palette — matches QTuiMenu's exec() overlay colours. */
static constexpr QTuiBgColor MENU_BG_NORMAL    = 237;
static constexpr QTuiBgColor MENU_BG_HIGHLIGHT = 239;

QString QTuiCompletionPopup::replacement() const
{
    return (values.isEmpty() ? items : values).value(highlight);
}

QString QTuiCompletionPopup::preview() const
{
    if (!lineCount() || typed.isEmpty() || typed == "/")
        return {};
    const QString value = replacement().trimmed();
    if (value.startsWith(typed))
        return value.mid(typed.size());
    return QStringLiteral(" → ") + value;
}

int QTuiCompletionPopup::lineCount() const
{
    if (!visible || items.isEmpty()) {
        return 0;
    }
    int visibleItems = qMin(static_cast<int>(items.size()), itemLimit);
    return qMin(maxRows, visibleItems + 2);
}

void QTuiCompletionPopup::render(QTuiScreen &screen, int startY, int width)
{
    const int rows = lineCount();
    if (!rows || width <= 0)
        return;

    const int     count    = qMin(static_cast<int>(items.size()), itemLimit);
    const QString footer   = submitOnEnter && width >= 35
                                 ? QStringLiteral("  Up/Down  Tab fill  Enter select  Esc")
                             : width >= 28 ? QStringLiteral("  Tab/Enter fill  Esc back")
                             : width >= 18 ? QStringLiteral("Tab pick  Esc back")
                                           : QStringLiteral("Tab  Esc");
    int           boxWidth = QTuiText::visualWidth(title) + 4;
    if (rows >= 2)
        boxWidth = qMax(boxWidth, QTuiText::visualWidth(footer) + 2);
    for (int i = viewStart; i < viewStart + count; ++i) {
        const int hintWidth = QTuiText::visualWidth(hints.value(i));
        boxWidth
            = qMax(boxWidth, QTuiText::visualWidth(items[i]) + 4 + (hintWidth ? hintWidth + 1 : 0));
    }
    boxWidth = qMin(width, boxWidth);
    /* On short screens these rows can overlap the title and transcript. */
    if (boxWidth < width) {
        const QString tail(width - boxWidth, QLatin1Char(' '));
        for (int row = 0; row < rows; ++row)
            screen.putString(boxWidth, startY + row, tail);
    }
    const auto padded = [boxWidth](const QString &text) {
        QString line = QTuiText::truncate(text, boxWidth).left(boxWidth);
        line += QString(qMax(0, boxWidth - QTuiText::visualWidth(line)), QLatin1Char(' '));
        return line;
    };
    int y = startY;
    if (rows >= 3)
        screen.putString(
            0, y++, padded("  " + title), true, false, false, QTuiFgColor::Yellow, MENU_BG_NORMAL);

    itemBounds = QRect(0, y, boxWidth, count);
    for (int i = viewStart; i < viewStart + count; ++i) {
        const bool    selected = i == highlight;
        const bool    colored  = selected && colorEnabled;
        const auto    bg       = colored ? MENU_BG_HIGHLIGHT : MENU_BG_NORMAL;
        const auto    fg       = colored ? QTuiFgColor::Yellow : QTuiFgColor::Default;
        const int     room     = boxWidth - 2;
        const int     tail     = values.isEmpty() ? room * 2 / 3 : room / 3;
        const QString choice   = QTuiText::elideMiddle(items[i], room, tail);
        const QString line     = (selected ? QStringLiteral("> ") : QStringLiteral("  ")) + choice;
        screen.putString(0, y, padded(line), selected, false, false, fg, bg);
        const auto match = choice.indexOf(typed, 0, Qt::CaseInsensitive);
        if (match >= 0 && !typed.isEmpty()) {
            const int first = 2 + QTuiText::visualWidth(choice.left(match));
            const int end   = qMin(boxWidth, first + QTuiText::visualWidth(typed));
            for (int col = first; col < end; ++col)
                screen.at(col, y).underline = true;
        }
        const QString hint = hints.value(i);
        const int     x    = boxWidth - QTuiText::visualWidth(hint) - 1;
        if (!hint.isEmpty() && x > QTuiText::visualWidth(line))
            screen.putString(x, y, hint, false, false, false, QTuiFgColor::Gray, bg);
        ++y;
    }
    if (rows >= 2)
        screen.putString(
            0, y, padded(footer), false, false, false, QTuiFgColor::Default, MENU_BG_NORMAL);
}

int QTuiCompletionPopup::indexAt(int column, int row) const
{
    return lineCount() && itemBounds.contains(column, row) ? viewStart + row - itemBounds.top()
                                                           : -1;
}

void QTuiCompletionPopup::setMaxHeight(int rows)
{
    maxRows         = qMax(0, rows);
    const int limit = qBound(1, maxRows - 2, MAX_VISIBLE_ITEMS);
    if (limit == itemLimit)
        return;
    itemLimit = limit;
    adjustViewport();
}

void QTuiCompletionPopup::setVisible(bool visible)
{
    this->visible = visible;
    if (!visible) {
        viewStart = 0;
        highlight = 0;
    }
}

void QTuiCompletionPopup::setItems(
    const QStringList &items, const QString &typed, const QStringList &values)
{
    this->items   = items;
    this->typed   = typed;
    this->values  = values;
    itemBounds    = {};
    submitOnEnter = false;
    /* Hints are item-aligned; reset whenever the item list changes so a
     * stale hint cannot leak across two unrelated popup invocations. */
    hints.clear();
    if (highlight >= items.size()) {
        highlight = items.isEmpty() ? 0 : static_cast<int>(items.size()) - 1;
    }
    adjustViewport();
}

void QTuiCompletionPopup::setHints(const QStringList &hints)
{
    this->hints = hints;
}

void QTuiCompletionPopup::setHighlight(int index)
{
    if (items.isEmpty()) {
        highlight = 0;
        return;
    }
    highlight = qBound(0, index, static_cast<int>(items.size()) - 1);
    adjustViewport();
}

void QTuiCompletionPopup::moveHighlight(int delta)
{
    if (items.isEmpty()) {
        return;
    }
    int total = static_cast<int>(items.size());
    highlight = (highlight + delta + total) % total;
    adjustViewport();
}

void QTuiCompletionPopup::adjustViewport()
{
    int total = static_cast<int>(items.size());
    if (total <= itemLimit) {
        viewStart = 0;
        return;
    }
    if (highlight < viewStart) {
        viewStart = highlight;
    } else if (highlight >= viewStart + itemLimit) {
        viewStart = highlight - itemLimit + 1;
    }
    viewStart = qBound(0, viewStart, total - itemLimit);
}
