// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

#ifndef QTUITOOLBLOCK_H
#define QTUITOOLBLOCK_H

#include "tui/qtuiblock.h"

#include <QList>
#include <QObject>
#include <QString>

/**
 * @brief Bordered scrollback block for an agent tool invocation.
 * @details Captures one (tool_name, detail, body, status) record so
 *          the user can see what the agent ran and what it got back
 *          inline with the conversation. The block is foldable.
 *          Long, successful shell commands and file queries show a
 *          tail preview. Expanding restores every output line.
 *
 *          Visual structure:
 *          - Header   `╭ tool_name · detail`
 *          - Body     `│ <output line N>`     (one row per source line)
 *          - Footer   `╰ <status>`            (only when finished)
 *
 *          Copy:
 *          - toPlainText returns `$ tool_name detail\n<body>` so the
 *            content pastes back into a shell-history-shaped form.
 *          - toMarkdown wraps the body in a fenced ```text``` block
 *            so structure round-trips cleanly through markdown.
 */
class QTuiToolBlock : public QObject, public QTuiBlock
{
public:
    enum class Status : std::uint8_t {
        Running,
        Success,
        Failure,
        Uncertain,
        Skipped,
        Background,
        Partial,
    };

    QTuiToolBlock(QString toolName, QString detail);

    /* Append a fresh chunk of body output. Multi-line input is split
     * on `\n` so the layout produces one row per source line. */
    void appendBody(const QString &chunk);
    void setBody(const QString &text);

    /* Mark the call as finished. The footer distinguishes success,
     * failure, uncertain completion, and skipped execution. */
    void finish(Status status, const QString &summary);

    enum class Activity { Other, Shell, Read, Search, Update, Poll };
    QString pollLabel() const { return pollLabel_; }
    bool    samePoll(const QTuiToolBlock &other) const
    {
        return detail == other.detail && poll_ == other.poll_;
    }
    Activity activity() const { return activity_; }
    Status   resultStatus() const { return status; }
    /* A one-line group must not hide a second diagnostic. */
    QString issueSummary() const
    {
        return toolName == "bash" && issues_.size() == 1 ? issues_.first() : QString();
    }
    void setDetailsVisible(bool visible);
    bool groupOpen() const { return groupOpen_; }
    void setGroupOpen(bool open) { groupOpen_ = open; }

    void layout(int width) override;
    int  rowCount() const override;
    void paintRow(
        QTuiScreen &screen,
        int         screenRow,
        int         viewportRow,
        int         xOffset,
        int         width,
        bool        focused,
        bool        selected) const override;

    bool    isFoldable() const override { return true; }
    QString toPlainText() const override;
    QString toMarkdown() const override;

private:
    Activity    activity_  = Activity::Other;
    bool        groupOpen_ = false;
    QStringList issues_;
    QByteArray  poll_;
    QString     pollLabel_;
    void        classifyPoll();
    QStringList shellIssues() const;
    Activity    classifyActivity() const;
    bool        canPreview() const;
    bool        hasSuccessHeader() const;
    bool        compactTodo() const;

    QString                     toolName;
    QString                     detail;
    QStringList                 body;
    bool                        bodyEndsLine = false;
    Status                      status       = Status::Running;
    QString                     summary;
    bool                        finished = false;
    QList<QList<QTuiStyledRun>> rows;
};

#endif // QTUITOOLBLOCK_H
