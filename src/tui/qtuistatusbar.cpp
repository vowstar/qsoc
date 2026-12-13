// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

#include "tui/qtuistatusbar.h"

#include "tui/qtuiansi.h"

#include <QRegularExpression>

namespace {

QString commandPreview(QString command)
{
    static const QRegularExpression changeDir(
        QStringLiteral(R"re(^cd (?:-- )?(?:'[^']+'|"[^"]+"|[^ '";&|]+) *&& *)re"));
    static const QRegularExpression timed(
        QStringLiteral(R"re(^(?:(?:ba)?sh [^ '";&|]+\.sh )?timeout \d+(?:\.\d+)?[smhd]? )re"));
    command.remove(changeDir);
    command.remove(timed);
    return command;
}

} // namespace

const QStringList QTuiStatusBar::spinnerFrames = {"-", "\\", "|", "/"};
const QStringList QTuiStatusBar::dotFrames     = {"   ", ".  ", ".. ", "..."};

int QTuiStatusBar::lineCount() const
{
    return userLine_.isEmpty() ? 1 : 2;
}

void QTuiStatusBar::setUserLine(const QString &ansiText)
{
    userLine_ = ansiText;
}

void QTuiStatusBar::renderUserLine(QTuiScreen &screen, int startY, int width) const
{
    /* 2-column right margin, same reasoning as the task pill below. */
    const int limit = qMax(0, width - 2);
    int       col   = 0;
    for (const QTuiAnsi::Span &span : QTuiAnsi::parse(userLine_)) {
        if (col >= limit) {
            break;
        }
        const QString text = QTuiText::truncate(span.text, limit - col);
        screen.putString(col, startY, text, span.bold, span.dim, span.inverted, span.fg, span.bg);
        col += QTuiText::visualWidth(text);
    }
}

QString QTuiStatusBar::formatActivity(
    const QString &phase, qint64 quietSeconds, qint64 toolSeconds, int width)
{
    const bool tool  = toolSeconds >= 0;
    QString    label = phase;
    if (tool)
        label += QLatin1Char(' ') + QTuiText::formatDuration(toolSeconds);
    if (quietSeconds < 60)
        return label;

    const QString elapsed = QTuiText::formatDuration(quietSeconds);
    const QString full    = label
                            + (tool ? QStringLiteral(" · quiet ") : QStringLiteral(" · waiting "))
                            + elapsed;
    if (QTuiText::visualWidth(full) <= width)
        return full;
    const QString brief = phase + (tool ? QStringLiteral(" quiet ") : QStringLiteral(" "))
                          + elapsed;
    return QTuiText::visualWidth(brief) <= width ? brief : label;
}

void QTuiStatusBar::render(QTuiScreen &screen, int startY, int width)
{
    if (!userLine_.isEmpty()) {
        renderUserLine(screen, startY, width);
        ++startY;
    }

    QString line;

    /* Right-aligned task pill (▶ N tasks). Drawn first so the main line
     * truncation can leave room. Empty when count == 0. */
    QString taskPill;
    if (taskCount_ > 0 && width >= 20) {
        /* Plain ASCII to avoid wide-character ambiguity at the right
         * margin (the BLACK RIGHT-POINTING TRIANGLE is Narrow per
         * Unicode but East Asian Ambiguous in some terminals, which
         * clips the trailing 's'). */
        taskPill = width < 44 ? QStringLiteral(">%1").arg(taskCount_)
                              : QStringLiteral("> %1 task%2")
                                    .arg(taskCount_)
                                    .arg(taskCount_ == 1 ? QString() : QStringLiteral("s"));
    }
    const int pillWidth = QTuiText::visualWidth(taskPill);
    /* Leave a 2-column right margin: terminal emulators commonly treat
     * the very last column as an auto-scroll sentinel and the
     * second-to-last as a pre-wrap reservation. Without the margin the
     * trailing glyph gets eaten on both VT and tmux passthrough. */
    const int pillStart = pillWidth > 0 ? qMax(0, width - pillWidth - 2) : width;
    const int mainWidth = pillWidth > 0 ? qMax(0, pillStart - 1) : width;
    if (!taskPill.isEmpty()) {
        screen.putString(
            pillStart,
            startY,
            taskPill,
            taskPillFocused_,
            !taskAlert_ && !taskPillFocused_,
            taskAlert_ || taskPillFocused_);
    }

    if (!running) {
        /* Idle state: static, no spinner/timer */
        line = currentStatus;
        line += remoteChip();
        if (planMode_) {
            line += QStringLiteral(" [⏸ PLAN]");
        }
        if (!userWatching_) {
            line += QStringLiteral(" [away]");
        }
        if (!effortLevel.isEmpty()) {
            line += " [E:" + effortLevel + "]";
        }
        if (!modelId.isEmpty()) {
            line += " [" + modelId + "]";
        }
        line += contextChip();
        if (!goalText_.isEmpty()) {
            QString tag = goalStatusTag_.isEmpty() ? QString()
                                                   : QStringLiteral("|%1").arg(goalStatusTag_);
            line += QString(" [Goal: %1%2]").arg(goalText_, tag);
        }
        screen.putString(0, startY, QTuiText::truncate(line, mainWidth), false, true); /* dim */
        return;
    }

    /* Running state: spinner + status + dots + (tokens time) + tools */
    QString spinner = spinnerFrames[spinnerIndex % spinnerFrames.size()];
    QString dots    = dotFrames[dotIndex % dotFrames.size()];

    qint64  totalSeconds = totalTimer.isValid() ? totalTimer.elapsed() / 1000 : 0;
    qint64  stepSeconds  = stepTimer.isValid() ? stepTimer.elapsed() / 1000 : 0;
    QString timeStr      = QTuiText::formatDuration(totalSeconds);

    QString tokenStr;
    if (inputTokens > 0 || outputTokens > 0) {
        tokenStr
            = QString("Σ ↑%1 ↓%2")
                  .arg(QTuiText::formatNumber(inputTokens), QTuiText::formatNumber(outputTokens));
    }

    QString toolInfo;
    if (toolCallCount > 0) {
        toolInfo = QString("[%1 tools]").arg(toolCallCount);
    }

    const qint64  toolSeconds = toolTimer.isValid() ? toolTimer.elapsed() / 1000 : -1;
    const QString activity    = formatActivity(currentStatus, stepSeconds, toolSeconds, mainWidth);
    QString       status      = activity;
    if (!toolPreview.isEmpty())
        status += QStringLiteral(" ") + toolPreview;
    if (tokenStr.isEmpty()) {
        line = QString("%1 %2%3 (%4)").arg(spinner, status, dots, timeStr);
    } else {
        line = QString("%1 %2%3 (%4 %5)").arg(spinner, status, dots, tokenStr, timeStr);
    }
    if (!toolInfo.isEmpty()) {
        line += " " + toolInfo;
    }
    line += remoteChip();
    if (planMode_) {
        line += QStringLiteral(" [⏸ PLAN]");
    }
    if (!userWatching_) {
        line += QStringLiteral(" [away]");
    }
    if (!effortLevel.isEmpty()) {
        line += QString(" [E:%1]").arg(effortLevel);
    }
    if (!modelId.isEmpty()) {
        line += QString(" [%1]").arg(modelId);
    }
    line += contextChip();
    if (!goalText_.isEmpty()) {
        QString tag = goalStatusTag_.isEmpty() ? QString()
                                               : QStringLiteral("|%1").arg(goalStatusTag_);
        line += QString(" [Goal: %1%2]").arg(goalText_, tag);
    }

    /* Keep the phase ahead of the spinner and truncation dots on narrow screens. */
    if (QTuiText::visualWidth(activity) + 5 > mainWidth)
        line = activity;
    screen.putString(0, startY, QTuiText::truncate(line, mainWidth));
}

void QTuiStatusBar::setStatus(const QString &status)
{
    currentStatus = status;
    /* Drop the per-tool detail when the caller swaps to a generic
     * status (e.g. "Reasoning", "Compacting", "Ready"). Keeping the
     * stale tool argument visible after the tool has finished is
     * confusing — the user just saw the command they ran linger
     * across the next phase of the loop. */
    lastToolDetail.clear();
    toolPreview.clear();
    toolTimer.invalidate();
}

void QTuiStatusBar::setTaskCount(int count)
{
    taskCount_ = count;
}

void QTuiStatusBar::setTaskAlert(bool alert)
{
    taskAlert_ = alert;
}

void QTuiStatusBar::setTaskPillFocused(bool focused)
{
    taskPillFocused_ = focused;
}

void QTuiStatusBar::setGoalIndicator(const QString &text, const QString &statusTag)
{
    goalText_      = text;
    goalStatusTag_ = statusTag;
}

void QTuiStatusBar::setContextUsage(int used, int budget, double compactFraction, bool approximate)
{
    ctxUsed_            = used;
    ctxBudget_          = budget;
    ctxCompactFraction_ = compactFraction;
    ctxApproximate_     = approximate;
}

QString QTuiStatusBar::formatContextChip(
    int used, int budget, double compactFraction, bool approximate)
{
    if (budget <= 0 || used <= 0) {
        return {};
    }
    const int     pct        = qBound(0, qRound(100.0 * used / budget), 999);
    const int     compactPct = compactFraction > 0.0 ? qRound(100.0 * compactFraction) : 0;
    const QString shown      = (approximate ? QStringLiteral("\u2248") : QString())
                               + QString::number(pct);
    if (compactPct > 0 && pct >= compactPct) {
        return QStringLiteral(" [ctx %1%, over threshold]").arg(shown);
    }
    /* Show the countdown only in the home stretch: the last 15 points, but
     * never below half the threshold, so a low threshold does not make a
     * near-empty context read as "about to compact". */
    const int warnFloor = qMax(compactPct - 15, compactPct / 2);
    if (compactPct > 0 && pct >= warnFloor) {
        return QStringLiteral(" [ctx %1%, %2% to compact]").arg(shown).arg(compactPct - pct);
    }
    return QStringLiteral(" [ctx %1%]").arg(shown);
}

QString QTuiStatusBar::contextChip() const
{
    return formatContextChip(ctxUsed_, ctxBudget_, ctxCompactFraction_, ctxApproximate_);
}

void QTuiStatusBar::toolCalled(const QString &toolName, const QString &detail)
{
    toolCallCount++;
    lastToolDetail = detail;
    toolPreview    = detail.simplified();
    if (toolName == QStringLiteral("bash"))
        toolPreview = commandPreview(toolPreview);
    toolPreview   = QTuiText::truncate(toolPreview, 40);
    currentStatus = toolName;
    toolTimer.start();
    stepTimer.restart();
}

void QTuiStatusBar::updateTokens(qint64 input, qint64 output)
{
    inputTokens  = input;
    outputTokens = output;
}

void QTuiStatusBar::setEffortLevel(const QString &level)
{
    effortLevel = level;
}

void QTuiStatusBar::setPlanMode(bool active)
{
    planMode_ = active;
}

QString QTuiStatusBar::remoteChip() const
{
    if (remoteAlias_.isEmpty()) {
        return {};
    }
    return remoteUsable_ ? QStringLiteral(" [SSH:%1]").arg(remoteAlias_)
                         : QStringLiteral(" [SSH:%1 ✗]").arg(remoteAlias_);
}

void QTuiStatusBar::setRemoteState(const QString &alias, bool usable)
{
    remoteAlias_  = alias;
    remoteUsable_ = usable;
}

void QTuiStatusBar::setUserWatching(bool watching)
{
    userWatching_ = watching;
}

void QTuiStatusBar::setModel(const QString &model)
{
    modelId = model;
}

void QTuiStatusBar::resetProgress()
{
    stepTimer.restart();
}

void QTuiStatusBar::startTimers()
{
    if (running) {
        resetProgress();
        return;
    }
    running       = true;
    toolCallCount = 0;
    inputTokens   = 0;
    outputTokens  = 0;
    stepTimer.start();
    totalTimer.start();
}

void QTuiStatusBar::stopTimers()
{
    running = false;
    toolTimer.invalidate();
    stepTimer.invalidate();
    totalTimer.invalidate();
}

void QTuiStatusBar::tick()
{
    if (!running) {
        return; /* Don't animate when idle */
    }
    spinnerIndex = (spinnerIndex + 1) % spinnerFrames.size();
    dotIndex     = (dotIndex + 1) % dotFrames.size();
}
