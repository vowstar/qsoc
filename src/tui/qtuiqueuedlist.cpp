// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

#include "tui/qtuiqueuedlist.h"

int QTuiQueuedList::lineCount() const
{
    return qMin(static_cast<int>(requests.size()), MAX_VISIBLE);
}

void QTuiQueuedList::render(QTuiScreen &screen, int startY, int width)
{
    int startIdx = qMax(0, static_cast<int>(requests.size()) - MAX_VISIBLE);
    int row      = 0;

    for (int idx = startIdx; idx < requests.size(); idx++) {
        const QString label
            = requests.size() == 1
                  ? QStringLiteral("[Queued] ")
                  : QStringLiteral("[Queued %1/%2] ").arg(idx + 1).arg(requests.size());
        screen.putString(0, startY + row, label, true, false, false, QTuiFgColor::Yellow);
        const int column = static_cast<int>(label.size());
        if (width > column) {
            const auto preview = requests.at(idx).left(2 * width).simplified();
            screen.putString(
                column, startY + row, QTuiText::truncate(preview, width - column), false, true);
        }
        row++;
    }
}

void QTuiQueuedList::addRequest(const QString &text)
{
    requests.append(text);
}

void QTuiQueuedList::removeRequest(const QString &text)
{
    requests.removeOne(text);
}

void QTuiQueuedList::clearAll()
{
    requests.clear();
}
