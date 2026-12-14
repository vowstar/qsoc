// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

#include "qsoc_test.h"
#include "tui/qtuiassistanttextblock.h"
#include "tui/qtuicodeblock.h"
#include "tui/qtuiscrollview.h"
#include "tui/qtuitoolblock.h"

#include <QtTest>

#include <memory>

namespace {

using Status = QTuiToolBlock::Status;

QTuiToolBlock *appendTool(
    QTuiScrollView &view,
    const QString  &name,
    const QString  &output,
    Status          status = Status::Success)
{
    auto  block = std::make_unique<QTuiToolBlock>(name, QStringLiteral("inspect"));
    auto *tool  = block.get();
    view.appendBlock(std::move(block));
    tool->appendBody(output);
    if (status != Status::Running)
        tool->finish(status, {});
    return tool;
}

QString renderTools(QTuiScrollView &view)
{
    QTuiScreen screen(100, 40);
    view.render(screen, 0, screen.height(), screen.width());
    QString text;
    for (int row = 0; row < screen.height(); ++row) {
        for (int col = 0; col < screen.width(); ++col)
            text += screen.at(col, row).character;
        text += QLatin1Char('\n');
    }
    return text;
}

} // namespace

class Test : public QObject
{
    Q_OBJECT

private slots:
    void blockAtScreenRowResolvesFocus();
    void mapScreenToBlockResolvesBlockAndRow();
    void blockSelectedLogicalTextRoutesPerBlock();
    void renderTintsFocusedBlockBackground();
    void copyFocusedReturnsBlockMarkdown();
    void copyFocusedReturnsEmptyWhenNoFocus();
    void clearingFocusRestoresDefaultBackground();
    void toolGroupCopiesAndExpands();
    void toolGroupStopsAtImportantResults();
    void toolGroupAcceptsReverseCompletion();
    void longMixedSequence();
    void unchangedPolls();
    void mixedUpdates();
    void repeatedIssuesKeepReason();
    void regroupWhileReading();
};

void Test::blockAtScreenRowResolvesFocus()
{
    QTuiScrollView view;
    view.appendBlock(std::make_unique<QTuiAssistantTextBlock>(QStringLiteral("alpha")));
    view.appendBlock(std::make_unique<QTuiAssistantTextBlock>(QStringLiteral("bravo")));
    view.appendBlock(std::make_unique<QTuiAssistantTextBlock>(QStringLiteral("charlie")));

    QTuiScreen screen(20, 5);
    view.render(screen, 0, 5, 20);

    /* 3 single-line blocks, bottom-aligned at rows 2, 3, 4. */
    QCOMPARE(view.blockAtScreenRow(2), 0);
    QCOMPARE(view.blockAtScreenRow(3), 1);
    QCOMPARE(view.blockAtScreenRow(4), 2);
    /* Empty rows above the content map to no block. */
    QCOMPARE(view.blockAtScreenRow(0), -1);
    QCOMPARE(view.blockAtScreenRow(1), -1);
}

void Test::mapScreenToBlockResolvesBlockAndRow()
{
    /* A multi-row block (fenced code) lets us check that a screen row
     * resolves to both its block and the row index within that block,
     * and that blank area above the content maps to no block. */
    QTuiScrollView view;
    view.appendBlock(
        std::make_unique<QTuiAssistantTextBlock>(QStringLiteral("```\naaa\nbbb\nccc\n```\n")));

    QTuiScreen screen(20, 12);
    view.render(screen, 0, 12, 20);

    int firstRow = -1;
    for (int r = 0; r < 12; ++r) {
        if (view.mapScreenToBlock(r).blockIdx == 0) {
            firstRow = r;
            break;
        }
    }
    QVERIFY(firstRow > 0); /* content is bottom-aligned, blank rows above */

    const auto m0 = view.mapScreenToBlock(firstRow);
    QCOMPARE(m0.blockIdx, 0);
    QCOMPARE(m0.rowInBlock, 0);
    const auto m1 = view.mapScreenToBlock(firstRow + 1);
    QCOMPARE(m1.blockIdx, 0);
    QCOMPARE(m1.rowInBlock, 1);

    /* Blank area above the content maps to no block. */
    QCOMPARE(view.mapScreenToBlock(0).blockIdx, -1);
    QCOMPARE(view.mapScreenToBlock(0).rowInBlock, -1);
    /* Out-of-range rows map to nothing. */
    QCOMPARE(view.mapScreenToBlock(999).blockIdx, -1);
}

void Test::blockSelectedLogicalTextRoutesPerBlock()
{
    /* A selection rectangle resolves to each touched block's logical
     * extractor: assistant prose returns its text, a code block returns
     * raw code without the banner/gutter. */
    QTuiScrollView view;
    view.appendBlock(std::make_unique<QTuiAssistantTextBlock>(QStringLiteral("hello world")));
    view.appendBlock(
        std::make_unique<QTuiCodeBlock>(QStringLiteral("py"), QStringLiteral("x = 1\n"), false, 1));

    QTuiScreen screen(40, 12);
    view.render(screen, 0, 12, 40);

    /* Generous row bounds; each block clamps to its own row count. */
    QCOMPARE(view.blockSelectedLogicalText(0, 0, 0, 100, 1000), QStringLiteral("hello world"));
    QCOMPARE(view.blockSelectedLogicalText(1, 0, 0, 100, 1000), QStringLiteral("x = 1"));
    /* Out-of-range block index yields a null QString (caller falls back). */
    QVERIFY(view.blockSelectedLogicalText(9, 0, 0, 0, 0).isNull());
}

void Test::renderTintsFocusedBlockBackground()
{
    QTuiScrollView view;
    view.appendBlock(std::make_unique<QTuiAssistantTextBlock>(QStringLiteral("first")));
    view.appendBlock(std::make_unique<QTuiAssistantTextBlock>(QStringLiteral("second")));

    view.setFocusedBlockIdx(1);
    QCOMPARE(view.focusedBlockIdx(), 1);

    QTuiScreen screen(20, 4);
    view.render(screen, 0, 4, 20);

    /* Row 2 = first (no tint). Row 3 = second (focused, tinted). */
    QCOMPARE(screen.at(0, 2).bgColor, BG_DEFAULT);
    QVERIFY(screen.at(0, 3).bgColor != BG_DEFAULT);
    QVERIFY(screen.at(1, 3).bgColor != BG_DEFAULT);
    /* Block content remains intact under the tint. */
    QCOMPARE(screen.at(0, 3).character, QChar(QLatin1Char('s')));
}

void Test::copyFocusedReturnsBlockMarkdown()
{
    QTuiScrollView view;
    view.appendBlock(std::make_unique<QTuiAssistantTextBlock>(QStringLiteral("# title")));
    view.appendBlock(std::make_unique<QTuiAssistantTextBlock>(QStringLiteral("paragraph **bold**")));

    view.setFocusedBlockIdx(1);
    QCOMPARE(view.copyFocusedAsMarkdown(), QStringLiteral("paragraph **bold**"));
    QCOMPARE(view.copyFocusedAsPlainText(), QStringLiteral("paragraph **bold**"));
}

void Test::copyFocusedReturnsEmptyWhenNoFocus()
{
    QTuiScrollView view;
    view.appendBlock(std::make_unique<QTuiAssistantTextBlock>(QStringLiteral("only")));
    QCOMPARE(view.focusedBlockIdx(), -1);
    QVERIFY(view.copyFocusedAsMarkdown().isEmpty());
}

void Test::clearingFocusRestoresDefaultBackground()
{
    QTuiScrollView view;
    view.appendBlock(std::make_unique<QTuiAssistantTextBlock>(QStringLiteral("a")));
    view.setFocusedBlockIdx(0);

    QTuiScreen screen(20, 3);
    view.render(screen, 0, 3, 20);
    QVERIFY(screen.at(1, 2).bgColor != BG_DEFAULT);

    view.setFocusedBlockIdx(-1);
    QTuiScreen screen2(20, 3);
    view.render(screen2, 0, 3, 20);
    QCOMPARE(screen2.at(1, 2).bgColor, BG_DEFAULT);
}

void Test::toolGroupCopiesAndExpands()
{
    QTuiScrollView view;
    view.appendBlock(std::make_unique<QTuiAssistantTextBlock>(QStringLiteral("Before")));
    appendTool(view, "bash", "alpha");
    appendTool(view, "read_file", "bravo");
    appendTool(view, "bash", "charlie");
    const auto folded = renderTools(view);
    QVERIFY(folded.contains("3 tool calls"));
    QVERIFY(folded.contains("2 bash"));
    const int last = view.viewportHeight() - 1;
    QCOMPARE(view.blockAtScreenRow(last - 1), 0);
    QCOMPARE(view.blockAtScreenRow(last), 1);
    view.setFocusedBlockIdx(1);
    const auto plain    = view.copyFocusedAsPlainText();
    const auto markdown = view.copyFocusedAsMarkdown();
    QVERIFY(!plain.contains("Before"));
    QVERIFY(!markdown.contains("Before"));
    QCOMPARE(plain.count("$ bash"), 2);
    QCOMPARE(markdown.count("**bash**"), 2);
    const auto transcript = view.toPlainText();
    for (const auto *output : {"alpha", "bravo", "charlie"}) {
        QCOMPARE(plain.count(output), 1);
        QCOMPARE(markdown.count(output), 1);
        QCOMPARE(transcript.count(output), 1);
    }

    view.toggleFocusedFold();
    const auto expanded = renderTools(view);
    QVERIFY(expanded.contains("alpha"));
    QVERIFY(expanded.contains("bravo"));
    QVERIFY(expanded.contains("charlie"));
    QCOMPARE(view.toPlainText(), transcript);
    appendTool(view, "grep", "delta");
    const auto extended = renderTools(view);
    QVERIFY(extended.contains("alpha"));
    QVERIFY(extended.contains("delta"));
    view.toggleFocusedFold();
    QVERIFY(renderTools(view).contains("4 tool calls"));
    QCOMPARE(view.blockAtScreenRow(last - 1), 0);
    QCOMPARE(view.blockAtScreenRow(last), 1);
    QVERIFY(view.copyFocusedAsPlainText().contains("delta"));
}

void Test::toolGroupStopsAtImportantResults()
{
    QTuiScrollView view;
    appendTool(view, "bash", "left");
    appendTool(view, "bash", "compile rejected", Status::Failure);
    appendTool(view, "grep", "match");
    appendTool(view, "read_file", "still reading", Status::Running);
    appendTool(view, "list_files", "listing");
    appendTool(view, "write_file", "saved");
    appendTool(view, "read_file", "source");
    view.appendBlock(std::make_unique<QTuiAssistantTextBlock>(QStringLiteral("Conclusion")));
    appendTool(view, "bash", "report");
    appendTool(view, "bash", "Traceback (most recent call last):");
    appendTool(view, "grep", "right");
    const auto text = renderTools(view);
    QVERIFY(!text.contains("tool calls"));
    QVERIFY(text.contains("Check output"));
    for (const auto *output :
         {"left",
          "compile rejected",
          "match",
          "still reading",
          "listing",
          "saved",
          "source",
          "Conclusion",
          "report",
          "Traceback",
          "right"})
        QVERIFY2(text.contains(output), output);
}

void Test::toolGroupAcceptsReverseCompletion()
{
    QTuiScrollView view;
    auto          *first  = appendTool(view, "list_files", "earlier", Status::Running);
    auto          *second = appendTool(view, "grep", "later", Status::Running);
    second->finish(Status::Success, {});
    QVERIFY(!renderTools(view).contains("tool calls"));
    first->finish(Status::Success, {});
    QVERIFY(renderTools(view).contains("2 tool calls"));
    QCOMPARE(view.blockAtScreenRow(view.viewportHeight() - 1), 0);
    QCOMPARE(view.blockAtScreenRow(view.viewportHeight() - 2), -1);
    view.setFocusedBlockIdx(0);
    const auto plain = view.copyFocusedAsPlainText();
    QVERIFY(plain.contains("earlier"));
    QVERIFY(plain.indexOf("earlier") < plain.indexOf("later"));
}

void Test::unchangedPolls()
{
    QTuiScrollView view;
    const QString  timeout = R"({"messages":[],"status":"ok","timed_out":true})";
    for (int i = 0; i < 100; ++i)
        appendTool(view, "wait_agent", timeout);
    const auto folded = renderTools(view);
    QVERIFY(folded.contains("no new messages ×100"));
    QVERIFY(!folded.contains("done"));
    view.setFocusedBlockIdx(0);
    QCOMPARE(view.copyFocusedAsPlainText().count(timeout), 100);
    view.setToolDetailsVisible(true);
    const auto expanded = renderTools(view);
    QVERIFY(expanded.contains(timeout));
    QVERIFY(!expanded.contains("done"));
    view.setToolDetailsVisible(false);
    appendTool(view, "wait_agent", R"({"messages":["ready"],"status":"ok","timed_out":false})");
    for (int i = 0; i < 3; ++i)
        appendTool(
            view,
            "agent_status",
            QString(
                R"({"status":"ok","task_id":"worker","run_status":"running","tail":"","elapsed_seconds":%1})")
                .arg(i));
    appendTool(
        view,
        "agent_status",
        R"({"status":"ok","task_id":"worker","run_status":"failed","tail":"broken"})");
    appendTool(view, "wait_agent", timeout, Status::Failure);
    const auto results = renderTools(view);
    QVERIFY(results.contains("ready"));
    QVERIFY(results.contains("running · worker ×3"));
    QVERIFY(results.contains("broken"));
    QVERIFY(results.contains("Task failed · worker"));
    QVERIFY(results.contains("✗"));
}

void Test::mixedUpdates()
{
    QTuiScrollView view;
    for (int i = 0; i < 100; ++i)
        appendTool(view, "bash", QString::number(i));
    appendTool(view, "read_file", "source");
    appendTool(view, "memory_write", "Saved memory 'note' to project scope");
    appendTool(view, "edit_file", "Successfully edited file: example.txt");
    appendTool(view, "todo_update", "Updated todo #1");
    const auto folded = renderTools(view);
    QVERIFY(folded.contains("104 tool calls · 100 bash · 1 read · 3 updates"));
    QVERIFY(!folded.contains("double-click"));
    view.setFocusedBlockIdx(0);
    QVERIFY(view.copyFocusedAsPlainText().contains("example.txt"));
}

void Test::longMixedSequence()
{
    QTuiScrollView    view;
    const QStringList tools{"bash", "read_file", "list_files", "grep", "web_search"};
    for (int i = 0; i < 500; ++i) {
        const auto arg   = QStringLiteral("call-%1").arg(i);
        auto       block = std::make_unique<QTuiToolBlock>(tools.at(i % tools.size()), arg);
        block->appendBody(arg);
        block->finish(Status::Success, {});
        view.appendBlock(std::move(block));
    }
    const auto original = view.toPlainText();
    QVERIFY(renderTools(view).contains("500 tool calls · 100 bash · 200 reads · 200 searches"));
    view.toggleToolDetails();
    QVERIFY(renderTools(view).contains("call-0"));
    view.toggleToolDetails();
    QVERIFY(renderTools(view).contains("500 tool calls"));
    QCOMPARE(view.copyFocusedAsPlainText().count("$ "), 500);
    view.setToolDetailsVisible(true);
    view.scrollToBottom();
    QVERIFY(renderTools(view).contains("call-499"));
    view.setToolDetailsVisible(false);
    QVERIFY(!renderTools(view).contains("call-499"));
    QCOMPARE(view.toPlainText(), original);
}

void Test::repeatedIssuesKeepReason()
{
    QTuiScrollView view;
    const QString  failure = QStringLiteral(
        "Traceback (most recent call last):\nframe\nValueError: range");
    for (int i = 0; i < 50; ++i)
        appendTool(view, "bash", failure, Status::Failure);
    appendTool(view, "bash", failure);
    appendTool(view, "bash", "ok");
    const auto text = renderTools(view);
    QVERIFY(text.contains("failed ×50"));
    QCOMPARE(text.count("ValueError: range"), 2);
    QVERIFY(text.contains("Check output"));
    QVERIFY(!text.contains("frame"));
    view.setFocusedBlockIdx(0);
    QCOMPARE(view.copyFocusedAsPlainText().count("frame"), 50);
    view.toggleFocusedFold();
    QVERIFY(renderTools(view).contains("ValueError: range"));
    view.toggleFocusedFold(false);
    QVERIFY(renderTools(view).contains("frame"));
}

void Test::regroupWhileReading()
{
    QTuiScrollView view;
    for (int i = 0; i < 80; ++i)
        view.appendLine(QStringLiteral("line-%1").arg(i));
    appendTool(view, "bash", "ready");
    auto *pending = appendTool(view, "bash", "running", Status::Running);
    renderTools(view);
    view.scrollUp(20);
    const auto before = renderTools(view).split('\n');
    pending->finish(Status::Success, {});
    const auto after = renderTools(view).split('\n');
    QCOMPARE(after.size(), before.size());
    // The scrollbar tracks the new transcript height.
    for (int row = 0; row < view.viewportHeight(); ++row)
        QCOMPARE(after.at(row).chopped(1), before.at(row).chopped(1));
}

QSOC_TEST_MAIN(Test)
#include "test_qtuiscrollviewfocuscopy.moc"
