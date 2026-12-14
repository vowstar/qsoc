// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

#include "tui/qtuitoolblock.h"

#include "tui/qtuiwidget.h"

#include <utility>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>

namespace {

QTuiStyledRun dimRun(const QString &text)
{
    QTuiStyledRun run;
    run.text       = text;
    run.dim        = true;
    run.decorative = true;
    return run;
}

QTuiStyledRun cyanDimRun(const QString &text)
{
    QTuiStyledRun run = dimRun(text);
    run.fg            = QTuiFgColor::Cyan;
    run.decorative    = true;
    return run;
}

QTuiStyledRun colored(const QString &text, QTuiFgColor color, bool bold = false)
{
    QTuiStyledRun run;
    run.text = text;
    run.bold = bold;
    run.fg   = color;
    return run;
}

QString failedCheck(QStringView text)
{
    if (text == u"BEST None")
        return text.toString();
    static const QRegularExpression verdict(
        QStringLiteral(
            R"(^(?:passed\s*:\s*false|(?:(?:verification|validation) failed|验证失败)(?:[.。!！]|[:：].*)?)$)"),
        QRegularExpression::CaseInsensitiveOption);
    if (text.startsWith(u'{') && text.endsWith(u'}') && text.contains(u"\"passed\"")) {
        const auto object = QJsonDocument::fromJson(text.toUtf8()).object();
        if (object.value(QStringLiteral("passed")) != QJsonValue(false))
            return {};
        if (text.size() <= 72 && !text.contains(u'\n'))
            return text.toString();
        const auto reason = object.value(QStringLiteral("reason"));
        if (!reason.isString())
            return QStringLiteral("passed: false");
        const QJsonDocument brief(QJsonObject{{"passed", false}, {"reason", reason}});
        return QString::fromUtf8(brief.toJson(QJsonDocument::Compact)).left(240);
    }
    if (!text.startsWith(u"passed", Qt::CaseInsensitive)
        && !text.startsWith(u'v', Qt::CaseInsensitive) && !text.startsWith(u"验证失败"))
        return {};
    return verdict.match(text.toString()).hasMatch() ? text.left(240).toString() : QString();
}

} // namespace

QTuiToolBlock::QTuiToolBlock(QString toolName, QString detail)
    : toolName(std::move(toolName))
    , detail(std::move(detail))
{}

void QTuiToolBlock::appendBody(const QString &chunk)
{
    if (chunk.isEmpty()) {
        return;
    }
    const bool wasShort = body.size() <= 12;
    QString    carry    = body.isEmpty() || bodyEndsLine ? QString() : body.takeLast();
    carry.append(chunk);
    bodyEndsLine            = chunk.endsWith(QLatin1Char('\n'));
    const QStringList parts = carry.split(QLatin1Char('\n'));
    for (int idx = 0; idx < parts.size(); ++idx) {
        body.append(parts[idx]);
    }
    if (body.size() > 1 && body.last().isEmpty()) {
        body.removeLast();
    }
    if (wasShort && !finished && !groupOpen_ && toolName == "bash" && body.size() > 12)
        setFolded(true);
    invalidate();
}

void QTuiToolBlock::setBody(const QString &text)
{
    body.clear();
    bodyEndsLine = false;
    appendBody(text);
    invalidate();
}

QStringList QTuiToolBlock::shellIssues() const
{
    if (toolName != QStringLiteral("bash")
        || (status != Status::Failure && status != Status::Success))
        return {};
    static const QRegularExpression exception(
        QStringLiteral(R"(^\s*(?:[a-zA-Z_]\w*\.)*(?:[A-Z]\w*)?(?:Error|Exception)(?::|$))"));
    QStringList issues;
    if (body.size() > 1 && body.last().trimmed() == "}") {
        const int first = body.at(0) == "status: ok" && body.at(1) == "exit_code: 0" ? 2 : 0;
        if (body.value(first).trimmed() == "{") {
            const auto report  = body.mid(first).join('\n').trimmed();
            const auto verdict = failedCheck(report);
            if (!verdict.isEmpty())
                issues.append(verdict);
        }
    }
    QString diagnostic;
    QString cause;
    int     frames = 0;
    bool    fenced = false;
    for (const auto &line : body) {
        const auto text = QStringView(line).trimmed();
        if (text.startsWith(u"```")) {
            fenced = !fenced;
            continue;
        }
        if (fenced)
            continue;
        const QString check = failedCheck(text);
        if (!check.isEmpty())
            issues.append(check);
        if (text.contains(u"Segmentation fault") || text.startsWith(u"Fatal Python error:")
            || text.contains(u"detected a memory leak") || text.contains(u"(core dumped)")
            || exception.match(line).hasMatch())
            cause = text.left(240).toString();
        if (text.startsWith(u"Binary file \"") && text.contains(u", at ") && text.contains(u"[0x"))
            ++frames;
        if (text.startsWith(u"Traceback (most recent call last):")
            || text.startsWith(u"error:", Qt::CaseInsensitive) || text == u"FAILED"
            || text.startsWith(u"FAILED:") || text.startsWith(u"FAILED ")
            || text.startsWith(u"FAIL:") || text.startsWith(u"fatal:", Qt::CaseInsensitive))
            diagnostic = text.left(240).toString();
    }
    if (!cause.isEmpty())
        issues.append(cause);
    else if (!diagnostic.isEmpty())
        issues.append(diagnostic);
    else if (frames >= 2)
        issues.append(QStringLiteral("Native stack trace in output"));
    issues.removeDuplicates();
    return issues;
}

void QTuiToolBlock::classifyPoll()
{
    poll_.clear();
    pollLabel_.clear();
    if (status != Status::Success || !summary.isEmpty()
        || (toolName != "wait_agent" && toolName != "agent_status"))
        return;
    auto result = QJsonDocument::fromJson(body.join(QLatin1Char('\n')).toUtf8()).object();
    if (result.value("status") != "ok")
        return;
    if (toolName == "wait_agent") {
        if (result.size() != 3 || !result.value("timed_out").toBool()
            || result.value("messages") != QJsonValue(QJsonArray{}))
            return;
        pollLabel_ = QStringLiteral("Wait timed out · no new messages");
    } else {
        const auto id    = result.value("task_id").toString();
        const auto state = result.value("run_status").toString();
        if (state == "failed" || state == "aborted" || state == "stuck") {
            issues_.append(QStringLiteral("Task %1 · %2").arg(state, id));
            return;
        }
        if (id.isEmpty() || (state != "running" && state != "pending")
            || !result.value("tail").isString() || !result.value("tail").toString().isEmpty()
            || result.contains("error") || result.contains("warning"))
            return;
        result.remove("elapsed_seconds");
        pollLabel_ = QStringLiteral("%1 · %2").arg(state, id);
    }
    poll_ = QJsonDocument(result).toJson(QJsonDocument::Compact);
}

QTuiToolBlock::Activity QTuiToolBlock::classifyActivity() const
{
    if (status != Status::Success || !summary.isEmpty() || !issues_.isEmpty())
        return Activity::Other;
    if (!pollLabel_.isEmpty())
        return Activity::Poll;
    if (compactTodo()
        || (body.size() == 1
            && ((toolName == "memory_write" && body.first().startsWith("Saved memory '"))
                || (toolName == "edit_file" && body.first().startsWith("Successfully edited file: "))
                || (toolName == "write_file" && body.first().startsWith("Successfully wrote ")))))
        return Activity::Update;
    if (toolName == QStringLiteral("bash"))
        return Activity::Shell;
    if (toolName == QStringLiteral("bash_manage"))
        return detail == QStringLiteral("status") || detail == QStringLiteral("output")
                   ? Activity::Read
                   : Activity::Other;
    static const QStringList reads{
        QStringLiteral("read_file"),
        QStringLiteral("list_files"),
        QStringLiteral("tool_output_read"),
        QStringLiteral("read_document"),
        QStringLiteral("read_waveform"),
        QStringLiteral("web_fetch"),
        QStringLiteral("memory_read"),
        QStringLiteral("path_context"),
        QStringLiteral("project_list"),
        QStringLiteral("project_show"),
        QStringLiteral("bus_list"),
        QStringLiteral("bus_show"),
        QStringLiteral("module_list"),
        QStringLiteral("module_show")};
    static const QStringList searches{
        QStringLiteral("grep"),
        QStringLiteral("web_search"),
        QStringLiteral("query_docs"),
        QStringLiteral("skill_find")};
    if (reads.contains(toolName))
        return Activity::Read;
    return searches.contains(toolName) ? Activity::Search : Activity::Other;
}

bool QTuiToolBlock::canPreview() const
{
    return (activity_ != Activity::Other && body.size() > 8)
           || (!finished && toolName == "bash" && body.size() > 12);
}

bool QTuiToolBlock::compactTodo() const
{
    if (status != Status::Success || !summary.isEmpty() || body.size() != 1)
        return false;
    return (toolName == QStringLiteral("todo_add")
            && body.first().startsWith(QStringLiteral("Added todo #")))
           || (toolName == QStringLiteral("todo_update")
               && body.first().startsWith(QStringLiteral("Updated todo #")))
           || (toolName == QStringLiteral("todo_delete")
               && body.first().startsWith(QStringLiteral("Deleted todo #")));
}

void QTuiToolBlock::finish(Status status, const QString &summary)
{
    this->status   = status;
    this->summary  = summary;
    this->finished = true;
    issues_        = shellIssues();
    classifyPoll();
    activity_ = classifyActivity();
    setDetailsVisible(groupOpen_);
    invalidate();
}

bool QTuiToolBlock::hasSuccessHeader() const
{
    return activity_ == Activity::Shell && body.size() >= 2 && body.at(0) == "status: ok"
           && body.at(1) == "exit_code: 0";
}

void QTuiToolBlock::setDetailsVisible(bool visible)
{
    setFolded(
        !visible
        && (hasSuccessHeader() || canPreview() || activity_ == Activity::Update
            || activity_ == Activity::Poll
            || (toolName == "todo_list" && status == Status::Success && !summary.isEmpty())
            || (toolName == "bash" && !issues_.isEmpty() && body.size() > 2)));
}

void QTuiToolBlock::layout(int width)
{
    Q_UNUSED(width);
    if (!layoutDirty) {
        return;
    }
    layoutDirty = false;
    rows.clear();

    if (folded && activity_ == Activity::Poll) {
        rows.append(QList<QTuiStyledRun>{cyanDimRun(QStringLiteral("▸ ")), dimRun(pollLabel_)});
        return;
    }
    if (folded && toolName == "todo_list" && !summary.isEmpty()) {
        rows.append(QList<QTuiStyledRun>{cyanDimRun(QStringLiteral("▸ ")), dimRun(summary)});
        return;
    }
    const bool showList = !folded && status == Status::Success
                          && toolName == QStringLiteral("todo_list") && !body.isEmpty();
    if (showList || (folded && activity_ == Activity::Update)) {
        rows.append(
            QList<QTuiStyledRun>{
                cyanDimRun(folded ? QStringLiteral("▸ ") : QStringLiteral("▾ ")),
                colored(QStringLiteral("✓ "), QTuiFgColor::Green, true),
                colored(body.first(), QTuiFgColor::Default)});
        for (qsizetype i = 1; i < body.size(); ++i)
            rows.append(QList<QTuiStyledRun>{colored(body.at(i), QTuiFgColor::Default)});
        return;
    }

    /* Header row: ╭ + tool name in cyan-bold + dim center dot + detail. */
    {
        QList<QTuiStyledRun> header;
        header.append(cyanDimRun(QStringLiteral("╭ ")));
        header.append(colored(toolName, QTuiFgColor::Cyan, /*bold=*/true));
        if (!detail.isEmpty()) {
            header.append(dimRun(QStringLiteral(" · ")));
            QTuiStyledRun detailRun;
            detailRun.text = detail;
            header.append(detailRun);
        }
        rows.append(header);
    }

    qsizetype firstLine = 0;
    if (folded && !issues_.isEmpty()) {
        firstLine        = body.size();
        const auto color = status == Status::Failure ? QTuiFgColor::Red : QTuiFgColor::Yellow;
        for (const auto &issue : std::as_const(issues_))
            rows.append(
                QList<QTuiStyledRun>{cyanDimRun(QStringLiteral("▸ ")), colored(issue, color, true)});
    } else if (folded && canPreview()) {
        firstLine = body.size() - 3;
        rows.append(
            QList<QTuiStyledRun>{
                cyanDimRun(QStringLiteral("│ ")),
                dimRun(QStringLiteral("▸ %1 earlier lines").arg(firstLine))});
    } else if (folded && hasSuccessHeader()) {
        firstLine = 2;
    } else if (folded) {
        QList<QTuiStyledRun> hdr = rows.takeLast();
        QTuiStyledRun        suffix;
        suffix.text   = QStringLiteral("  ▸ %1 lines").arg(body.size());
        suffix.dim    = true;
        suffix.italic = true;
        hdr.append(suffix);
        rows.append(hdr);
        return;
    }

    /* Body rows: │ + raw line. Empty body yields zero body rows so a
     * tool with no output reads as just header + footer. */
    for (qsizetype i = firstLine; i < body.size(); ++i) {
        QList<QTuiStyledRun> row;
        row.append(cyanDimRun(QStringLiteral("│ ")));
        QTuiStyledRun text;
        text.text = body.at(i);
        text.dim  = true;
        row.append(text);
        rows.append(row);
    }

    /* Footer row appears only after finish() has been called so a
     * still-running tool reads as a live, open box. */
    if (finished) {
        QList<QTuiStyledRun> footer;
        footer.append(cyanDimRun(QStringLiteral("╰ ")));
        switch (status) {
        case Status::Success:
            if (activity_ == Activity::Poll)
                break;
            if (!issues_.isEmpty())
                footer.append(
                    colored(QStringLiteral("! Check output · "), QTuiFgColor::Yellow, true));
            else
                footer.append(colored(QStringLiteral("✓ "), QTuiFgColor::Green, true));
            break;
        case Status::Failure:
            footer.append(colored(QStringLiteral("✗ "), QTuiFgColor::Red, /*bold=*/true));
            break;
        case Status::Uncertain:
            footer.append(colored(QStringLiteral("? "), QTuiFgColor::Yellow, /*bold=*/true));
            break;
        case Status::Skipped:
            footer.append(dimRun(QStringLiteral("· ")));
            break;
        case Status::Partial:
            footer.append(colored(QStringLiteral("[!] "), QTuiFgColor::Yellow, true));
            break;
        case Status::Background:
            footer.append(dimRun(QStringLiteral("[.] ")));
            break;
        case Status::Running:
        default:
            footer.append(dimRun(QStringLiteral("· ")));
            break;
        }
        QTuiStyledRun summaryRun;
        if (activity_ == Activity::Poll) {
            summaryRun.text = pollLabel_;
        } else if (!summary.isEmpty()) {
            summaryRun.text = summary;
        } else if (status == Status::Failure) {
            summaryRun.text = QStringLiteral("failed");
        } else if (status == Status::Uncertain) {
            summaryRun.text = QStringLiteral("completion uncertain");
        } else if (status == Status::Skipped) {
            summaryRun.text = QStringLiteral("not executed");
        } else if (status == Status::Partial) {
            summaryRun.text = QStringLiteral("partial delivery, inspect recipient results");
        } else if (status == Status::Background) {
            summaryRun.text = QStringLiteral("dispatched, check task status");
        } else if (!issues_.isEmpty()) {
            summaryRun.text = toolName == "agent_status"
                                  ? issues_.first()
                                  : QStringLiteral("shell exited successfully");
        } else if (toolName == "bash_manage" && (detail == "kill" || detail == "terminate")) {
            summaryRun.text = QStringLiteral("stop request handled");
        } else {
            summaryRun.text = QStringLiteral("done, %1 line%2")
                                  .arg(body.size())
                                  .arg(body.size() == 1 ? QString() : QStringLiteral("s"));
        }
        if (folded && !issues_.isEmpty())
            summaryRun.text += QStringLiteral(" · double-click for full output");
        summaryRun.dim = true;
        footer.append(summaryRun);
        rows.append(footer);
    }
}

int QTuiToolBlock::rowCount() const
{
    return static_cast<int>(rows.size());
}

void QTuiToolBlock::paintRow(
    QTuiScreen &screen,
    int         screenRow,
    int         viewportRow,
    int         xOffset,
    int         width,
    bool        focused,
    bool        selected) const
{
    Q_UNUSED(xOffset);
    Q_UNUSED(focused);
    Q_UNUSED(selected);
    if (viewportRow < 0 || viewportRow >= rows.size()) {
        return;
    }
    int painted = 0;
    for (const QTuiStyledRun &run : rows[viewportRow]) {
        for (const char32_t character : run.text.toUcs4()) {
            const int chW = QTuiText::isWideChar(character) ? 2 : 1;
            if (painted + chW > width) {
                return;
            }
            QTuiCell &cell = screen.at(painted, screenRow);
            cell.setScalar(character);
            cell.bold       = run.bold;
            cell.italic     = run.italic;
            cell.dim        = run.dim;
            cell.underline  = run.underline;
            cell.inverted   = false;
            cell.fgColor    = run.fg;
            cell.bgColor    = run.bg;
            cell.hyperlink  = run.hyperlink;
            cell.decorative = run.decorative;
            painted += chW;
        }
    }
}

QString QTuiToolBlock::toPlainText() const
{
    /* Shell-history shape: `$ tool detail` then the body lines. A
     * follow-up paste reads as a short reproduction script, which
     * matches what users want when copying a tool block. */
    QString out = QStringLiteral("$ %1").arg(toolName);
    if (!detail.isEmpty()) {
        out.append(QLatin1Char(' '));
        out.append(detail);
    }
    out.append(QLatin1Char('\n'));
    for (const QString &line : body) {
        out.append(line);
        out.append(QLatin1Char('\n'));
    }
    return out;
}

QString QTuiToolBlock::toMarkdown() const
{
    /* Wrap the body in a fenced code block tagged `text` so the
     * structure survives a round-trip through another markdown
     * renderer. The header line lives outside the fence as a normal
     * sentence. */
    QString out = QStringLiteral("**%1**").arg(toolName);
    if (!detail.isEmpty()) {
        out.append(QStringLiteral(" — `"));
        out.append(detail);
        out.append(QLatin1Char('`'));
    }
    out.append(QStringLiteral("\n\n```text\n"));
    for (const QString &line : body) {
        out.append(line);
        out.append(QLatin1Char('\n'));
    }
    out.append(QStringLiteral("```\n"));
    return out;
}
