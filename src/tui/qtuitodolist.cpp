// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

#include "tui/qtuitodolist.h"

#include <QSet>

#include <algorithm>

int QTuiTodoList::lineCount() const
{
    if (visible && !plan_.heading.isEmpty())
        return plan_.singleLine || plan_.detail.isEmpty() ? 1 : 2;
    if (!visible || items.isEmpty()) {
        return 0;
    }
    return qMin(static_cast<int>(items.size()), MAX_VISIBLE);
}

void QTuiTodoList::render(QTuiScreen &screen, int startY, int width)
{
    if (!plan_.heading.isEmpty()) {
        QString       heading = plan_.heading.size() <= width ? plan_.heading : plan_.compact;
        const QString hint    = QStringLiteral(" | Ctrl+B");
        if (plan_.singleLine) {
            const int room = width - qMin(22, QTuiText::visualWidth(plan_.detail)) - 3;
            if (heading.size() > room)
                heading = plan_.compact.size() <= room ? plan_.compact
                                                       : QStringLiteral("Plan ") + plan_.progress;
            if (heading.size() + 16 > width)
                heading = plan_.progress;
            heading += QStringLiteral(" | ") + plan_.detail;
            if (!plan_.blocker.isEmpty()
                && QTuiText::visualWidth(heading) + plan_.blocker.size() + 3 <= width)
                heading += QStringLiteral(" | ") + plan_.blocker;
        }
        if (!plan_.singleLine && heading.size() + hint.size() <= width)
            heading += hint;
        const auto color = plan_.error              ? QTuiFgColor::Yellow
                           : plan_.detail.isEmpty() ? QTuiFgColor::Green
                                                    : QTuiFgColor::Default;
        screen.putString(0, startY, QTuiText::truncate(heading, width), false, false, false, color);
        if (plan_.singleLine || plan_.detail.isEmpty())
            return;

        QString detail = plan_.detail;
        if (!plan_.blocker.isEmpty()) {
            const int room = width - QTuiText::visualWidth(plan_.blocker) - 3;
            if (room >= 24)
                detail = QTuiText::truncate(detail, room) + QStringLiteral(" | ") + plan_.blocker;
        }
        screen.putString(
            0,
            startY + 1,
            QTuiText::truncate(detail, width),
            false,
            false,
            false,
            plan_.error ? QTuiFgColor::Red : QTuiFgColor::Default);
        return;
    }
    /* Build display list: active first, then in_progress, then pending, then done.
     * Within each group, most recent (highest index) first. */
    QList<int> displayOrder;

    /* Active item always first */
    for (int idx = items.size() - 1; idx >= 0; idx--) {
        if (items[idx].id == activeTodoId) {
            displayOrder.append(idx);
        }
    }
    /* In-progress items */
    for (int idx = items.size() - 1; idx >= 0; idx--) {
        if (items[idx].status == "in_progress" && items[idx].id != activeTodoId) {
            displayOrder.append(idx);
        }
    }
    /* Pending items */
    for (int idx = items.size() - 1; idx >= 0; idx--) {
        if (items[idx].status == "pending" && items[idx].id != activeTodoId) {
            displayOrder.append(idx);
        }
    }
    /* Done items (most recent first) */
    for (int idx = items.size() - 1; idx >= 0; idx--) {
        if (items[idx].status == "done") {
            displayOrder.append(idx);
        }
    }

    int row   = 0;
    int limit = qMin(static_cast<int>(displayOrder.size()), MAX_VISIBLE);

    for (int orderIdx = 0; orderIdx < limit; orderIdx++) {
        const TodoItem &item = items[displayOrder[orderIdx]];
        QString         checkbox;

        if (item.status == "done") {
            checkbox = "[x]";
        } else if (item.id == activeTodoId) {
            checkbox = (animFrame % 10 < 5) ? "[*]" : "[ ]";
        } else {
            checkbox = "[ ]";
        }

        QString line = QString("%1 %2 (%3)").arg(checkbox, item.title, item.priority);
        screen.putString(0, startY + row, line.left(width));
        row++;
    }
}

void QTuiTodoList::setPlanRows(const QList<QSocTask::Row> &rows, bool compact)
{
    plan_ = {};
    QSet<QString> completed;
    int           total = 0;
    for (const auto &row : rows) {
        if (row.kind != QSocTask::Kind::Todo)
            continue;
        if (row.id == "error") {
            plan_.heading = plan_.compact = QStringLiteral("Plan needs attention");
            plan_.detail                  = row.summary;
            plan_.error                   = true;
            return;
        }
        if (row.planId.isEmpty())
            continue;
        ++total;
        if (row.status == QSocTask::Status::Completed)
            completed.insert(row.id);
    }
    if (!total)
        return;

    const QString count = QStringLiteral("%1/%2").arg(completed.size()).arg(total);
    if (completed.size() == total) {
        plan_.heading = QStringLiteral("Plan complete ") + count;
        plan_.compact = QStringLiteral("Plan complete");
        return;
    }

    plan_.singleLine = compact;
    plan_.progress   = count;
    int     ready = 0, blocked = 0, marked = 0;
    QString pending, blockedTitle;
    for (const auto &row : rows) {
        if (row.kind != QSocTask::Kind::Todo || row.planId.isEmpty())
            continue;
        if (row.status == QSocTask::Status::Running) {
            ++marked;
            if (marked == 1)
                plan_.detail = QStringLiteral("#%1 marked in progress | %2").arg(row.id, row.label);
        }
        if (row.status != QSocTask::Status::Pending)
            continue;
        const auto missing
            = std::find_if(row.dependsOn.cbegin(), row.dependsOn.cend(), [&](const QString &id) {
                  return !completed.contains(id);
              });
        if (missing == row.dependsOn.cend()) {
            ++ready;
            if (ready == 1)
                pending = QStringLiteral("Pending #%1 | %2").arg(row.id, row.label);
            continue;
        }
        ++blocked;
        if (blocked == 1) {
            plan_.blocker = QStringLiteral("#%1 needs #%2").arg(row.id, *missing);
            blockedTitle  = row.label;
        }
    }
    if (plan_.detail.isEmpty())
        plan_.detail = pending;
    if (plan_.detail.isEmpty() && blocked) {
        plan_.detail = plan_.blocker + QStringLiteral(" | ") + blockedTitle;
        plan_.blocker.clear();
    }
    QStringList counts;
    if (ready)
        counts.append(QStringLiteral("%1 ready").arg(ready));
    if (blocked)
        counts.append(QStringLiteral("%1 blocked").arg(blocked));
    if (marked)
        counts.append(QStringLiteral("%1 marked").arg(marked));
    plan_.heading = QStringLiteral("Plan %1 done | ").arg(count) + counts.join(" | ");
    plan_.compact = count + QLatin1Char(' ') + counts.join(QLatin1Char(' '));
}

void QTuiTodoList::setItems(const QList<TodoItem> &items)
{
    this->items = items;
}

void QTuiTodoList::addItem(const TodoItem &item)
{
    for (auto &existing : items) {
        if (existing.id == item.id) {
            existing = item;
            return;
        }
    }
    items.append(item);
}

void QTuiTodoList::updateStatus(int todoId, const QString &newStatus)
{
    for (auto &item : items) {
        if (item.id == todoId) {
            item.status = newStatus;
            if (newStatus == "done") {
                QElapsedTimer timer;
                timer.start();
                completionTimers[todoId] = timer;
            } else {
                completionTimers.remove(todoId);
            }
            return;
        }
    }
}

void QTuiTodoList::setActive(int todoId)
{
    activeTodoId = todoId;
}

void QTuiTodoList::clearActive()
{
    activeTodoId = -1;
}

QString QTuiTodoList::getTitle(int todoId) const
{
    for (const auto &item : items) {
        if (item.id == todoId) {
            return item.title;
        }
    }
    return {};
}

void QTuiTodoList::clearDone()
{
    items.erase(
        std::remove_if(
            items.begin(), items.end(), [](const TodoItem &item) { return item.status == "done"; }),
        items.end());
}

void QTuiTodoList::clearAll()
{
    items.clear();
    plan_        = {};
    activeTodoId = -1;
}

void QTuiTodoList::removeItem(int todoId)
{
    for (int idx = 0; idx < items.size(); idx++) {
        if (items[idx].id == todoId) {
            items.removeAt(idx);
            return;
        }
    }
}

void QTuiTodoList::tick()
{
    animFrame++;

    /* Expire done items after TTL */
    QList<int> expired;
    for (auto iter = completionTimers.begin(); iter != completionTimers.end(); ++iter) {
        if (iter.value().elapsed() > DONE_TTL_MS) {
            expired.append(iter.key());
        }
    }
    for (int todoId : expired) {
        completionTimers.remove(todoId);
        removeItem(todoId);
    }
}
