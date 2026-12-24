// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

#include "qsoc_test.h"
#include "tui/qtuicompletionpopup.h"
#include "tui/qtuistatusbar.h"

#include <QtCore>
#include <QtTest>

class Test : public QObject
{
    Q_OBJECT

private slots:
    void completionPreviewFollowsTheSelectedValue()
    {
        QTuiCompletionPopup popup;
        popup.setVisible(true);
        popup.setItems({"* Alpha", "  Alps"}, "Al", {"Alpha", "Alps"});
        QCOMPARE(popup.preview(), QString("pha"));
        popup.moveHighlight(1);
        QCOMPARE(popup.preview(), QString("ps"));
        QTuiScreen screen(40, 4);
        popup.render(screen, 0, 40);
        QVERIFY(screen.at(4, 2).underline);
        QVERIFY(!screen.at(6, 2).underline);
        popup.setItems({"  (second) Same Name"}, "Same Name", {"second"});
        QCOMPARE(popup.preview(), QString(" → second"));
        QCOMPARE(popup.replacement(), QString("second"));
        popup.setVisible(false);
        QVERIFY(popup.preview().isEmpty());
    }

    void narrowFileChoicesKeepDistinctNames()
    {
        QTuiCompletionPopup popup;
        const QString       base = QStringLiteral("long/").repeated(9);
        popup.setItems({base + "first.cpp", base + "second.cpp"}, "cpp");
        popup.setVisible(true);
        QTuiScreen screen(40, 4);
        popup.render(screen, 0, 40);
        const auto frame = screen.toAnsi();
        QVERIFY(frame.contains("first."));
        QVERIFY(frame.contains("second."));
        QCOMPARE(popup.replacement(), base + "first.cpp");
        const auto wide = QTuiText::elideMiddle(base + QString::fromUcs4(U"资料🚀"), 16, 6);
        QVERIFY(wide.endsWith(QString::fromUcs4(U"资料🚀")));
        QCOMPARE(QTuiText::visualWidth(wide), 16);
    }

    void shortCompletionPopupFollowsTheSelection()
    {
        QTuiCompletionPopup popup;
        popup.setItems({"first", "second", "third", "fourth"});
        popup.setVisible(true);
        popup.setHighlight(3);
        popup.setMaxHeight(3);
        QCOMPARE(popup.lineCount(), 3);
        QTuiScreen screen(40, 3);
        popup.render(screen, 0, 40);
        QVERIFY(screen.toAnsi().contains("fourth"));
        QCOMPARE(popup.indexAt(0, 0), -1);
        QCOMPARE(popup.indexAt(1, 1), 3);
        QCOMPARE(popup.indexAt(1, 2), -1);
        QCOMPARE(popup.indexAt(39, 1), -1);
        popup.moveHighlight(1);
        screen.clear();
        popup.render(screen, 0, 40);
        QVERIFY(screen.toAnsi().contains("first"));
        popup.setMaxHeight(10);
        QCOMPARE(popup.lineCount(), 6);
    }

    void completionKeepsTheSelectionBeforeTheTitle()
    {
        QTuiCompletionPopup popup;
        popup.setItems({"alpha", "beta", "gamma"});
        popup.setColorEnabled(false);
        popup.setVisible(true);
        popup.setHighlight(2);
        for (int rows : {2, 1, 0, 1, 2, 3}) {
            popup.setMaxHeight(rows);
            QCOMPARE(popup.lineCount(), rows);
            QTuiScreen screen(32, 4);
            screen.putString(0, 0, QString(32, QLatin1Char('x')), true, false, true);
            popup.render(screen, 0, 32);
            QCOMPARE(screen.at(0, rows).bgColor, BG_DEFAULT);
            if (rows == 0)
                continue;
            QCOMPARE(screen.at(31, 0).character, QChar(' '));
            QVERIFY(!screen.at(31, 0).inverted);
            const int selected = rows == 3 ? 1 : 0;
            QCOMPARE(screen.at(0, selected).character, QChar('>'));
            const auto frame = screen.toAnsi();
            QVERIFY(frame.contains("gamma"));
            if (rows >= 2) {
                QVERIFY(!screen.at(0, rows - 1).dim);
                QVERIFY(frame.contains("Esc back"));
                for (int x = 0; x < screen.width(); ++x)
                    QCOMPARE(screen.at(x, selected).bgColor, screen.at(x, rows - 1).bgColor);
            }
        }
    }

    void completionFitsWideTextAndHidesOverlappingHints()
    {
        QTuiCompletionPopup popup;
        popup.setItems({QStringLiteral("文件名")});
        popup.setHints({"long hint"});
        popup.setVisible(true);
        QTuiScreen screen(40, 3);
        popup.render(screen, 0, 12);
        QVERIFY(!screen.toAnsi().contains("long"));
        for (int row = 0; row < 3; ++row)
            QCOMPARE(screen.at(12, row).bgColor, BG_DEFAULT);
        screen.clear();
        popup.render(screen, 0, 40);
        QVERIFY(screen.toAnsi().contains("long hint"));
    }

    void quietPhaseShowsElapsedTime()
    {
        QCOMPARE(QTuiStatusBar::formatActivity("Reasoning", 59, -1, 50), QString("Reasoning"));
        QCOMPARE(
            QTuiStatusBar::formatActivity("Reasoning", 60, -1, 50),
            QString("Reasoning · waiting 1:00"));
        QCOMPARE(
            QTuiStatusBar::formatActivity("Responding", 121, -1, 50),
            QString("Responding · waiting 2:01"));
        QCOMPARE(
            QTuiStatusBar::formatActivity("Retrying (2/3)", 180, -1, 50),
            QString("Retrying (2/3) · waiting 3:00"));
        QCOMPARE(
            QTuiStatusBar::formatActivity("bash", 61, 125, 50), QString("bash 2:05 · quiet 1:01"));
        QCOMPARE(QTuiStatusBar::formatActivity("bash", 0, 126, 50), QString("bash 2:06"));
    }

    void narrowActivityKeepsPhase()
    {
        QCOMPARE(QTuiStatusBar::formatActivity("Reasoning", 120, -1, 16), QString("Reasoning 2:00"));
        QCOMPARE(QTuiStatusBar::formatActivity("bash", 125, 300, 16), QString("bash quiet 2:05"));
        QTuiStatusBar bar;
        bar.startTimers();
        bar.setTaskCount(3);
        bar.setTaskAlert(true);
        bar.setStatus("Retrying (2/3)");
        QTuiScreen screen(24, 1);
        bar.render(screen, 0, 24);
        QString line;
        for (int x = 0; x < 24; ++x)
            line += screen.at(x, 0).text();
        QVERIFY(line.contains("Retrying (2/3)"));
        QVERIFY(line.contains(">3"));
        QVERIFY(screen.at(20, 0).inverted);
        QTuiScreen tiny(12, 1);
        bar.setStatus("Reasoning");
        bar.render(tiny, 0, 12);
        QString phase;
        for (int x = 0; x < 12; ++x)
            phase += tiny.at(x, 0).text();
        QCOMPARE(phase.trimmed(), QString("Reasoning"));
    }

    void idleStatusTracksOpenWorkWithoutMaskingFailures()
    {
        QTuiStatusBar bar;
        const auto    line = [&] {
            QTuiScreen screen(80, 1);
            bar.render(screen, 0, 80);
            QString text;
            for (int x = 0; x < 80; ++x)
                text += screen.at(x, 0).text();
            return text.trimmed();
        };
        bar.setStatus("Turn finished");
        bar.setTaskCount(1);
        QVERIFY(line().startsWith("Main idle · background"));
        bar.setPlanOpen(true);
        QVERIFY(line().contains("plan open"));
        bar.setTaskCount(0);
        QCOMPARE(line(), QString("Main idle · plan open"));
        bar.setStatus("Ready");
        QCOMPARE(line(), QString("Main idle · plan open"));
        bar.setTaskCount(2);
        for (const QString &status : QStringList{
                 "Turn failed",
                 "Turn stopped",
                 "Turn ended · not saved",
                 "Waiting for input",
                 "Retrying (2/3)"}) {
            bar.setStatus(status);
            QVERIFY(line().startsWith(status));
        }
        bar.setTaskCount(0);
        bar.setStatus("Turn finished");
        bar.setPlanOpen(false);
        QCOMPARE(line(), QString("Turn finished"));
    }

    void detailsPreserveStatisticsThroughMaintenance()
    {
        QTuiStatusBar bar;
        bar.startTimers();
        bar.toolCalled("bash", "make check");
        bar.updateTokens(123, 45);
        bar.setModel("example-model");
        bar.setContextUsage(55, 100, 0.6);
        QTuiScreen screen(100, 3);
        const auto row = [&](int y) {
            screen.clear();
            bar.render(screen, 0, 100);
            QString text;
            for (int x = 0; x < 100; ++x)
                text += screen.at(x, y).text();
            return text.trimmed();
        };
        QCOMPARE(bar.lineCount(), 1);
        QVERIFY(row(0).contains("make check"));
        QVERIFY(row(0).contains("5% to compact"));
        QVERIFY(!row(0).contains("↑123"));
        bar.stopTimers();
        bar.startTimers(false);
        bar.setStatus("Saving memory");
        bar.setDetailsVisible(true);
        bar.setUserLine("custom");
        QCOMPARE(bar.lineCount(), 3);
        QCOMPARE(row(0), QString("custom"));
        QVERIFY(row(1).contains("↑123 ↓45"));
        QVERIFY(row(1).contains("1 tool"));
        QVERIFY(row(1).contains("example-model"));
        QVERIFY(row(2).contains("Saving memory"));
        bar.stopTimers();
        bar.startTimers();
        QVERIFY(!row(1).contains("↑123"));
        bar.setDetailsVisible(false);
        QCOMPARE(bar.lineCount(), 2);
    }

    void runningCommandPreview_data()
    {
        QTest::addColumn<QString>("command");
        QTest::addColumn<QString>("preview");
        QTest::newRow("wrapper and pipeline") << QStringLiteral(
            "cd output && bash ../scripts/run.sh timeout 400 python check.py | tail")
                                              << QStringLiteral("python check.py | tail");
        QTest::newRow("quoted directory")
            << QStringLiteral("cd 'build directory' && timeout 1.5m make check")
            << QStringLiteral("make check");
        QTest::newRow("literal text")
            << QStringLiteral("echo 'timeout 30 make'") << QStringLiteral("echo 'timeout 30 make'");
        QTest::newRow("ordinary script") << QStringLiteral("bash scripts/setup.sh test")
                                         << QStringLiteral("bash scripts/setup.sh test");
    }

    void runningCommandPreview()
    {
        QFETCH(QString, command);
        QFETCH(QString, preview);
        QTuiStatusBar bar;
        bar.startTimers();
        bar.toolCalled("bash", command);
        bar.resetProgress();
        QCOMPARE(bar.getLastToolDetail(), command);
        const auto render = [&] {
            QTuiScreen screen(80, 1);
            bar.render(screen, 0, 80);
            QString text;
            for (int x = 0; x < 80; ++x)
                text += screen.at(x, 0).text();
            return text;
        };
        const QString            status = render();
        const QRegularExpression expected(
            QStringLiteral("bash [0-9]+s ") + QRegularExpression::escape(preview));
        QVERIFY2(expected.match(status).hasMatch(), qPrintable(status));
        bar.setStatus("Reasoning");
        QVERIFY(!render().contains(preview));
        QVERIFY(bar.getLastToolDetail().isEmpty());
    }

    void testHiddenWhenNoData()
    {
        /* No usage or no budget hides the chip entirely. */
        QVERIFY(QTuiStatusBar::formatContextChip(0, 100000, 0.6).isEmpty());
        QVERIFY(QTuiStatusBar::formatContextChip(5000, 0, 0.6).isEmpty());
    }

    void testFarFromThreshold()
    {
        /* Well below the compaction threshold: plain percentage only. */
        const QString chip = QTuiStatusBar::formatContextChip(10000, 100000, 0.6);
        QCOMPARE(chip, QStringLiteral(" [ctx 10%]"));
        QVERIFY(!chip.contains("to compact"));
    }

    void testApproachingThreshold()
    {
        /* Within 15% of the 60% threshold: show the countdown hint. */
        const QString chip = QTuiStatusBar::formatContextChip(50000, 100000, 0.6);
        QCOMPARE(chip, QStringLiteral(" [ctx 50%, 10% to compact]"));
    }

    void testAtOrOverThreshold()
    {
        /* At or above the threshold: the chip states the fact, since an idle
         * chip this full means the last compaction did not shrink it. */
        const QString chip = QTuiStatusBar::formatContextChip(65000, 100000, 0.6);
        QCOMPARE(chip, QStringLiteral(" [ctx 65%, over threshold]"));
    }

    void testLowThresholdNoPrematureWarning()
    {
        /* With a low threshold (10%), a near-empty 3% context must not read
         * as "about to compact" — countdown stays off below half-threshold. */
        QCOMPARE(QTuiStatusBar::formatContextChip(3000, 100000, 0.10), QStringLiteral(" [ctx 3%]"));
        /* But at 8% (past half of the 10% threshold) the countdown shows. */
        QCOMPARE(
            QTuiStatusBar::formatContextChip(8000, 100000, 0.10),
            QStringLiteral(" [ctx 8%, 2% to compact]"));
    }

    void testApproximateUsageIsMarked()
    {
        QCOMPARE(
            QTuiStatusBar::formatContextChip(10000, 100000, 0.6, true),
            QString::fromUtf8(" [ctx \u224810%]"));
        QCOMPARE(
            QTuiStatusBar::formatContextChip(65000, 100000, 0.6, true),
            QString::fromUtf8(" [ctx \u224865%, over threshold]"));
    }

    void testNoThresholdGivesPlainPercent()
    {
        /* A zero compaction fraction yields a plain percentage, no hint. */
        const QString chip = QTuiStatusBar::formatContextChip(90000, 100000, 0.0);
        QCOMPARE(chip, QStringLiteral(" [ctx 90%]"));
    }

    /* The remote chip must be independent of the status text. Everything the
     * agent writes there ("Ready", the running tool) is a statement about the
     * agent, so a dead workspace used to sit behind an unchallenged "Ready". */
    void remoteChipIsIndependentOfStatusText()
    {
        QTuiStatusBar bar;
        QVERIFY(bar.remoteChip().isEmpty());

        bar.setStatus(QStringLiteral("Ready"));
        bar.setRemoteState(QStringLiteral("build01"), true);
        QCOMPARE(bar.remoteChip(), QStringLiteral(" [SSH:build01]"));

        /* A later status write must not clear it. */
        bar.setStatus(QStringLiteral("bash done, reasoning"));
        QCOMPARE(bar.remoteChip(), QStringLiteral(" [SSH:build01]"));

        bar.setRemoteState(QStringLiteral("build01"), false);
        QCOMPARE(bar.remoteChip(), QStringLiteral(" [SSH:build01 \u2717]"));

        /* Local mode has no link to report on. */
        bar.setRemoteState(QString(), true);
        QVERIFY(bar.remoteChip().isEmpty());
    }
};

QSOC_TEST_MAIN(Test)

#include "test_qtuistatusbarcontext.moc"
