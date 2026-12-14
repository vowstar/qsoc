// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

#ifndef QTUISTATUSBAR_H
#define QTUISTATUSBAR_H

#include "tui/qtuiwidget.h"

#include <QElapsedTimer>
#include <QString>
#include <QStringList>

/**
 * @brief Status bar widget: spinner + status + tokens + time + tools
 */
class QTuiStatusBar : public QTuiWidget
{
public:
    int  lineCount() const override;
    void render(QTuiScreen &screen, int startY, int width) override;

    void setStatus(const QString &status);
    /** A negative tool duration denotes a non-tool phase. */
    static QString formatActivity(
        const QString &phase, qint64 quietSeconds, qint64 toolSeconds, int width);
    void toolCalled(const QString &toolName, const QString &detail = QString());
    void updateTokens(qint64 input, qint64 output);
    /**
     * @brief Update the context-usage chip (used vs effective budget).
     * @param used            Estimated tokens the next request would carry.
     * @param budget          Effective input budget (window minus reply room).
     * @param compactFraction Auto-compact threshold as a fraction of budget;
     *                        drives the "N% to compact" / "over threshold" hint.
     *                        Pass used <= 0 or budget <= 0 to hide the chip.
     * @param approximate     Prefix the percentage with an approximation mark.
     */
    void setContextUsage(int used, int budget, double compactFraction, bool approximate = false);

    /**
     * @brief Pure formatter for the context-usage chip text.
     * @details Static and side-effect free so it can be unit-tested. Returns
     *          an empty string when there is nothing to show (no budget or no
     *          usage). Near the compaction threshold it appends a
     *          "N% to compact" hint; at or above it, "over threshold".
     */
    static QString formatContextChip(
        int used, int budget, double compactFraction, bool approximate = false);
    void setEffortLevel(const QString &level);
    void setModel(const QString &model);
    /** @brief Toggle the read-only plan-mode chip (paused indicator). */
    void setPlanMode(bool active);

    /**
     * @brief Show which remote workspace is bound and whether it still works.
     * @details Its own chip, deliberately not routed through setStatus():
     *          that field is rewritten every turn with "Ready" or the current
     *          tool, which is a statement about the agent, not the workspace.
     *          A dead link used to leave "Ready" on screen with nothing
     *          contradicting it.
     * @param alias Empty clears the chip, which is what local mode shows.
     */
    void setRemoteState(const QString &alias, bool usable);

    /** @brief The remote chip text, empty in local mode. */
    QString remoteChip() const;
    /** @brief Toggle the "away" chip when the terminal loses focus. */
    void setUserWatching(bool watching);
    /**
     * @brief Number of active background tasks (loops + bash + future
     *        sub-agents) for the right-aligned `▶ N tasks` pill.
     *        Hidden when count == 0.
     */
    void setTaskCount(int count);
    void setPlanOpen(bool open) { planOpen_ = open; }
    void setDetailsVisible(bool visible) { detailsVisible_ = visible; }
    /** @brief Whether to draw the pill in attention (blink) mode. */
    void setTaskAlert(bool alert);
    /** @brief Whether the pill currently has keyboard focus (Down-arrow parked). */
    void setTaskPillFocused(bool focused);

    /**
     * @brief Update the project-goal indicator chip drawn alongside
     *        the model/effort tags. Pass an empty @p text to hide the
     *        chip (no active goal).
     * @param text       Short objective excerpt + usage numbers.
     * @param statusTag  Single token: active / paused / budget_limited.
     *                   Hints colour: paused/budget shown dim, others
     *                   normal. Render is colour-agnostic for now and
     *                   relies on the line stream to convey state.
     */
    void setGoalIndicator(const QString &text, const QString &statusTag);
    void resetProgress();
    void startTimers(bool resetStatistics = true);
    void stopTimers(); /* Stop animation + timer (idle state) */
    void tick();

    int     getToolCallCount() const { return toolCallCount; }
    QString getLastToolDetail() const { return lastToolDetail; }

    /**
     * @brief User-scriptable status text drawn as its own row above the
     *        built-in bar. ANSI SGR colors are honored; empty hides the
     *        row.
     */
    void setUserLine(const QString &ansiText);

private:
    QString       currentStatus;
    int           spinnerIndex  = 0;
    int           toolCallCount = 0;
    QString       lastToolDetail;
    QString       toolPreview;
    qint64        inputTokens  = 0;
    qint64        outputTokens = 0;
    QString       effortLevel;
    QString       modelId;
    bool          planMode_ = false;
    QString       remoteAlias_;
    bool          remoteUsable_ = true;
    bool          userWatching_ = true;
    QElapsedTimer stepTimer;
    QElapsedTimer toolTimer;
    QElapsedTimer totalTimer;
    bool          running = false; /* true = agent executing, false = idle */

    bool detailsVisible_  = false;
    bool planOpen_        = false;
    int  taskCount_       = 0;
    bool taskAlert_       = false;
    bool taskPillFocused_ = false;

    QString goalText_;
    QString goalStatusTag_;

    int    ctxUsed_            = 0;
    int    ctxBudget_          = 0;
    double ctxCompactFraction_ = 0.0;
    bool   ctxApproximate_     = false;

    QString userLine_;

    /** @brief Draw the user line's parsed ANSI spans at row startY. */
    void renderUserLine(QTuiScreen &screen, int startY, int width) const;

    /* Build the context-usage chip text (empty when there is nothing to
     * show). Shared by the idle and running render paths. */
    QString contextChip() const;

    static const QStringList spinnerFrames;
};

#endif // QTUISTATUSBAR_H
