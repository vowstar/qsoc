// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

#include "qsoc_test.h"
#include "tui/qtuiscreen.h"
#include "tui/qtuitoolblock.h"

#include <QtTest>

class Test : public QObject
{
    Q_OBJECT

private slots:
    void runningToolHasOnlyHeaderAndBody();
    void finishedSuccessAddsCheckmarkFooter();
    void finishedFailureAddsCrossFooter();
    void recoveryStatesUseDistinctFooters();
    void backgroundDispatchDoesNotClaimCompletion();
    void partialDeliveryHasAWarningFooter();
    void foldingCollapsesToHeaderSummary();
    void longQueryKeepsTailAndExpands();
    void importantResultsStayOpen();
    void tracebackKeepsCauseAndFullCopy();
    void shellErrorSurvivesSuccessfulExit();
    void explicitFailedChecksStayVisible();
    void ordinaryOutputDoesNotWarn();
    void simultaneousFindingsStaySeparate();
    void liveOutputAndNativeFailure();
    void groupOnlyKnownQueries();
    void plainTextLooksLikeShellHistory();
    void markdownWrapsBodyInFencedBlock();
};

void Test::runningToolHasOnlyHeaderAndBody()
{
    QTuiToolBlock block(QStringLiteral("bash"), QStringLiteral("ls -la"));
    block.appendBody(QStringLiteral("alpha\nbravo\n"));
    block.layout(40);
    /* Header + 2 body lines = 3 rows, no footer. */
    QCOMPARE(block.rowCount(), 3);
}

void Test::finishedSuccessAddsCheckmarkFooter()
{
    QTuiToolBlock block(QStringLiteral("bash"), QStringLiteral("ls"));
    block.appendBody(QStringLiteral("alpha\n"));
    block.finish(QTuiToolBlock::Status::Success, QStringLiteral("ok"));
    block.layout(40);
    QCOMPARE(block.rowCount(), 3); /* header + body + footer */
}

void Test::finishedFailureAddsCrossFooter()
{
    QTuiToolBlock block(QStringLiteral("bash"), QStringLiteral("false"));
    block.finish(QTuiToolBlock::Status::Failure, QStringLiteral("exit 1"));
    block.layout(40);
    QCOMPARE(block.rowCount(), 2); /* header + footer */
    block.finish(QTuiToolBlock::Status::Failure, {});
    block.layout(40);
    QTuiScreen screen(40, 1);
    block.paintRow(screen, 0, 1, 0, 40, false, false);
    QString line;
    for (int col = 0; col < 40; ++col)
        line += screen.at(col, 0).character;
    QVERIFY(line.contains(QStringLiteral("failed")));
    QVERIFY(!line.contains(QStringLiteral("done")));
}

void Test::recoveryStatesUseDistinctFooters()
{
    QTuiToolBlock uncertain(QStringLiteral("write_file"), QStringLiteral("a.txt"));
    uncertain.finish(QTuiToolBlock::Status::Uncertain, QString());
    uncertain.layout(40);
    QTuiScreen uncertainScreen(40, 1);
    uncertain.paintRow(uncertainScreen, 0, 1, 0, 40, false, false);
    QCOMPARE(uncertainScreen.at(2, 0).character, QChar(QLatin1Char('?')));
    QCOMPARE(uncertainScreen.at(2, 0).fgColor, QTuiFgColor::Yellow);

    QTuiToolBlock skipped(QStringLiteral("shell"), QStringLiteral("echo b"));
    skipped.finish(QTuiToolBlock::Status::Skipped, QString());
    skipped.layout(40);
    QTuiScreen skippedScreen(40, 1);
    skipped.paintRow(skippedScreen, 0, 1, 0, 40, false, false);
    QCOMPARE(skippedScreen.at(2, 0).character, QChar(0x00B7));
    QVERIFY(skippedScreen.at(2, 0).dim);
}

void Test::backgroundDispatchDoesNotClaimCompletion()
{
    QTuiToolBlock block(QStringLiteral("agent"), QStringLiteral("check interfaces"));
    block.finish(QTuiToolBlock::Status::Background, {});
    block.layout(80);
    QTuiScreen screen(80, 1);
    block.paintRow(screen, 0, 1, 0, 80, false, false);
    QString line;
    for (int col = 0; col < 80; ++col) {
        line += screen.at(col, 0).character;
        QVERIFY(screen.at(col, 0).fgColor != QTuiFgColor::Green);
    }
    QVERIFY(line.contains(QStringLiteral("dispatched")));
    QVERIFY(!line.contains(QStringLiteral("done")));
}

void Test::partialDeliveryHasAWarningFooter()
{
    QTuiToolBlock block(QStringLiteral("send_message"), QStringLiteral("workers"));
    block.finish(QTuiToolBlock::Status::Partial, {});
    block.layout(80);
    QTuiScreen screen(80, 1);
    block.paintRow(screen, 0, 1, 0, 80, false, false);
    QString line;
    for (int col = 0; col < 80; ++col)
        line += screen.at(col, 0).character;
    QVERIFY(line.contains(QStringLiteral("partial delivery")));
    QCOMPARE(screen.at(2, 0).fgColor, QTuiFgColor::Yellow);
}

void Test::foldingCollapsesToHeaderSummary()
{
    QTuiToolBlock block(QStringLiteral("bash"), QStringLiteral("ls"));
    block.appendBody(QStringLiteral("a\nb\nc\n"));
    block.finish(QTuiToolBlock::Status::Success, QString());
    block.layout(40);
    const int unfolded = block.rowCount();
    QVERIFY(unfolded > 1);
    block.setFolded(true);
    block.layout(40);
    QCOMPARE(block.rowCount(), 1);
}

void Test::longQueryKeepsTailAndExpands()
{
    for (const auto &name :
         {QStringLiteral("bash"), QStringLiteral("read_file"), QStringLiteral("grep")}) {
        QTuiToolBlock block(name, QString(100, QLatin1Char('x')));
        for (int i = 0; i < 9; ++i)
            block.appendBody(QStringLiteral("row %1\n").arg(i));
        block.layout(48);
        QCOMPARE(block.rowCount(), 10);
        block.finish(QTuiToolBlock::Status::Success, {});
        block.layout(48);
        QVERIFY(block.isFolded());
        QCOMPARE(block.rowCount(), 6);
        QTuiScreen screen(48, 6);
        const auto row = [&](int index) {
            block.paintRow(screen, index, index, 0, 48, false, false);
            QString text;
            for (int col = 0; col < 48; ++col)
                text += screen.at(col, index).character;
            return text;
        };
        QVERIFY(row(1).contains(QStringLiteral("6 earlier lines")));
        QVERIFY(row(2).contains(QStringLiteral("row 6")));
        QVERIFY(row(4).contains(QStringLiteral("row 8")));
        QVERIFY(row(5).contains(QStringLiteral("done, 9 lines")));
        QVERIFY(block.toPlainText().contains(QStringLiteral("row 3")));
        QVERIFY(block.toMarkdown().contains(QStringLiteral("row 3")));
        block.setFolded(false);
        block.layout(48);
        QCOMPARE(block.rowCount(), 11);
        QVERIFY(row(4).contains(QStringLiteral("row 3")));
    }
}

void Test::importantResultsStayOpen()
{
    using Status     = QTuiToolBlock::Status;
    const auto check = [](const QString &name, Status status, int lines) {
        QTuiToolBlock block(name, {});
        block.setBody(QStringLiteral("detail\n").repeated(lines));
        block.finish(status, {});
        block.layout(48);
        QVERIFY(!block.isFolded());
        QCOMPARE(block.rowCount(), lines + 2);
    };
    for (const auto status :
         {Status::Failure, Status::Uncertain, Status::Skipped, Status::Partial, Status::Background})
        check(QStringLiteral("bash"), status, 12);
    check(QStringLiteral("bash"), Status::Success, 8);
    check(QStringLiteral("agent"), Status::Success, 12);
}

void Test::tracebackKeepsCauseAndFullCopy()
{
    using Status = QTuiToolBlock::Status;
    for (const auto status : {Status::Failure, Status::Success}) {
        QTuiToolBlock block(QStringLiteral("bash"), QStringLiteral("run"));
        block.setBody(QStringLiteral(
            "Traceback (most recent call last):\n"
            "  File \"script.py\", line 2\n"
            "    read_input()\n"
            "ValueError: bad input\n"
            "FAILED\n"));
        block.finish(status, {});
        QCOMPARE(block.activity(), QTuiToolBlock::Activity::Other);
        QCOMPARE(block.resultStatus(), status);
        QCOMPARE(block.issueSummary(), QStringLiteral("ValueError: bad input"));
        block.layout(72);
        QCOMPARE(block.rowCount(), 3);
        const auto compact = block.toAnsi(72);
        QVERIFY(compact.contains("ValueError: bad input"));
        QVERIFY(compact.contains(status == Status::Failure ? "failed" : "Check output"));
        QVERIFY(!compact.contains("read_input()"));
        QVERIFY(block.toPlainText().contains("read_input()"));
        QVERIFY(block.toMarkdown().contains("read_input()"));
        block.setDetailsVisible(true);
        QVERIFY(block.toAnsi(72).contains("read_input()"));
        QCOMPARE(block.rowCount(), 7);
        block.setDetailsVisible(false);
        QCOMPARE(block.toAnsi(72), compact);
    }
}

void Test::shellErrorSurvivesSuccessfulExit()
{
    QTuiToolBlock block(QStringLiteral("bash"), {});
    block.setBody(QStringLiteral("status: ok\nexit_code: 0\npkg.ParseError: bad data\n"));
    QVERIFY(block.issueSummary().isEmpty());
    block.finish(QTuiToolBlock::Status::Success, {});
    QCOMPARE(block.issueSummary(), QStringLiteral("pkg.ParseError: bad data"));
    QVERIFY(block.toAnsi(72).contains("Check output"));
    QCOMPARE(block.activity(), QTuiToolBlock::Activity::Other);
}

void Test::explicitFailedChecksStayVisible()
{
    for (const QString &check : QStringList{
             "BEST None",
             "passed:false",
             R"({"test":"sample","passed":false})",
             "Verification failed",
             "Validation failed: no candidate",
             "验证失败"}) {
        QTuiToolBlock block("bash", "check");
        block.setBody(
            "status: ok\nexit_code: 0\n" + check + "\n" + QStringLiteral("log\n").repeated(10));
        block.finish(QTuiToolBlock::Status::Success, {});
        QCOMPARE(block.resultStatus(), QTuiToolBlock::Status::Success);
        QCOMPARE(block.activity(), QTuiToolBlock::Activity::Other);
        QCOMPARE(block.issueSummary(), check);
        const auto text = block.toAnsi(96);
        QVERIFY(text.contains(check));
        QVERIFY(text.contains("Check output"));
        QVERIFY(!text.contains("log"));
        QVERIFY(block.toPlainText().contains("log"));
        QVERIFY(block.toMarkdown().contains(check));
    }
}

void Test::ordinaryOutputDoesNotWarn()
{
    QTuiToolBlock block("bash", "inspect");
    block.setBody(QStringLiteral(
        "print('BEST None')\nBEST None found in docs\n"
        "We say verification failed when a result is missing.\n"
        "if passed: false\npassed: true\nFAILED_COUNT = 0\n"
        "{\"passed\":\"false\"}\n{\"previous\":{\"passed\":false},\"passed\":true}\n"
        "example = {\"passed\": false}\n"
        "```text\nBEST None\npassed: false\n验证失败\n```\n"));
    block.finish(QTuiToolBlock::Status::Success, {});
    QCOMPARE(block.activity(), QTuiToolBlock::Activity::Shell);
    QVERIFY(block.issueSummary().isEmpty());
}

void Test::simultaneousFindingsStaySeparate()
{
    QTuiToolBlock report("bash", "report");
    report.setBody("status: ok\nexit_code: 0\n{\n  \"passed\": false\n}\n");
    report.finish(QTuiToolBlock::Status::Success, {});
    QVERIFY(report.toAnsi(80).contains("Check output"));

    QTuiToolBlock block("bash", "check");
    block.setBody(
        "status: ok\nexit_code: 0\nBEST None\nBEST None\n"
        "ValueError: missing input\npassed: false\ncleanup finished\n"
        "{\"extra\":\"some verbose details from a failed check\","
        "\"passed\":false,\"reason\":\"missing file\"}\n");
    block.finish(QTuiToolBlock::Status::Success, {});
    QCOMPARE(block.activity(), QTuiToolBlock::Activity::Other);
    QVERIFY(block.issueSummary().isEmpty());
    const auto compact = block.toAnsi(80);
    QCOMPARE(compact.count("BEST None"), 1);
    QVERIFY(compact.contains("ValueError: missing input"));
    QVERIFY(compact.contains("passed: false"));
    QVERIFY(compact.contains("missing file"));
    QVERIFY(compact.contains("Check output"));
    QCOMPARE(block.toPlainText().count("BEST None"), 2);
    block.setDetailsVisible(true);
    QCOMPARE(block.toAnsi(80).count("BEST None"), 2);
}

void Test::liveOutputAndNativeFailure()
{
    QTuiToolBlock block("bash", "run");
    block.appendBody(QStringLiteral("progress\n").repeated(20));
    QVERIFY(block.toAnsi(100).contains("17 earlier lines"));
    block.setFolded(false);
    block.appendBody("more\n");
    QCOMPARE(block.toAnsi(100).count("progress"), 20);
    block.setBody(
        QStringLiteral("status: ok\nexit_code: 0\n")
        + QStringLiteral("Binary file \"lib.so\", at +0x1 [0x1]\n").repeated(3));
    block.finish(QTuiToolBlock::Status::Success, {});
    QVERIFY(block.toAnsi(100).contains("Native stack trace"));
    QVERIFY(block.toAnsi(100).contains("Check output"));
    QVERIFY(!block.toAnsi(100).contains("done,"));
    QTuiToolBlock normal("bash", "report");
    normal.setBody("status: ok\nexit_code: 0\nresult\n");
    normal.finish(QTuiToolBlock::Status::Success, {});
    QVERIFY(!normal.toAnsi(100).contains("exit_code"));
    QVERIFY(normal.toPlainText().contains("exit_code"));
    normal.setDetailsVisible(true);
    QVERIFY(normal.toAnsi(100).contains("exit_code"));
}

void Test::groupOnlyKnownQueries()
{
    using Activity   = QTuiToolBlock::Activity;
    const auto check = [](const QString &name, const QString &detail, Activity expected) {
        QTuiToolBlock block(name, detail);
        block.setBody(QStringLiteral("ValueError: example\n"));
        QCOMPARE(block.activity(), Activity::Other);
        block.finish(QTuiToolBlock::Status::Success, {});
        QCOMPARE(block.activity(), expected);
        QVERIFY(block.issueSummary().isEmpty());
    };
    check("read_document", {}, Activity::Read);
    check("read_waveform", {}, Activity::Read);
    check("query_docs", {}, Activity::Search);
    check("web_search", {}, Activity::Search);
    check("bash_manage", "output", Activity::Read);
    check("bash_manage", "status", Activity::Read);
    for (const auto *action : {"kill", "terminate", "wait", ""})
        check("bash_manage", action, Activity::Other);
    for (const auto *name : {"memory_write", "edit_file", "write_file", "unknown"})
        check(name, {}, Activity::Other);
}

void Test::plainTextLooksLikeShellHistory()
{
    QTuiToolBlock block(QStringLiteral("bash"), QStringLiteral("ls -la"));
    block.appendBody(QStringLiteral("alpha\nbravo\n"));
    const QString out = block.toPlainText();
    QVERIFY(out.contains(QStringLiteral("$ bash ls -la")));
    QVERIFY(out.contains(QStringLiteral("alpha")));
    QVERIFY(out.contains(QStringLiteral("bravo")));
}

void Test::markdownWrapsBodyInFencedBlock()
{
    QTuiToolBlock block(QStringLiteral("read_file"), QStringLiteral("/etc/hostname"));
    block.appendBody(QStringLiteral("hostname-value\n"));
    const QString out = block.toMarkdown();
    QVERIFY(out.contains(QStringLiteral("**read_file**")));
    QVERIFY(out.contains(QStringLiteral("```text")));
    QVERIFY(out.contains(QStringLiteral("hostname-value")));
}

QSOC_TEST_MAIN(Test)
#include "test_qtuitoolblock.moc"
