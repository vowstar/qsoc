// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

#include "qsoc_test.h"
#include "tui/qtuiinputline.h"
#include "tui/qtuiqueuedlist.h"
#include "tui/qtuiscreen.h"
#include "tui/qtuiwidget.h"

#include <QString>
#include <QtTest>

namespace {
QString rowOf(const QTuiScreen &screen, int row, int width)
{
    QString out;
    out.reserve(width);
    for (int col = 0; col < width;) {
        const QTuiCell &cell = screen.at(col, row);
        out.append(cell.character);
        /* Wide chars own two terminal cells; the second cell is a
         * blank placeholder set by paintRow. Mirror the toAnsi skip
         * here so the extracted text reflects what the user sees. */
        col += QTuiText::isWideChar(cell.character.unicode()) ? 2 : 1;
    }
    return out;
}
} // namespace

class TestQTuiInputLineWrap : public QObject
{
    Q_OBJECT

private slots:
    void asciiWrapsAtNarrowWidth()
    {
        QTuiInputLine line;
        const QString text = QStringLiteral(
            "0123456789012345678901234567890123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrst"
            "uvwxyz");
        line.setText(text);
        line.setCursorPos(text.size());
        line.setTerminalWidth(40);

        QCOMPARE(line.lineCount(), 3);

        QTuiScreen screen(40, 5);
        line.render(screen, 0, 40);

        QCOMPARE(rowOf(screen, 0, 40), QStringLiteral("> 01234567890123456789012345678901234567"));
        QCOMPARE(rowOf(screen, 1, 40), QStringLiteral("89ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijkl"));
        QCOMPARE(rowOf(screen, 2, 40).trimmed(), QStringLiteral("mnopqrstuvwxyz"));
    }

    void cursorAtEndOfWrappedBufferLandsOnLastVisualRow()
    {
        QTuiInputLine line;
        const QString text = QStringLiteral(
            "0123456789012345678901234567890123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrst"
            "uvwxyz");
        line.setText(text);
        line.setCursorPos(text.size());
        line.setTerminalWidth(40);

        QCOMPARE(line.cursorLine(), 2);
        QCOMPARE(line.cursorColumn(), 14);
    }

    void cursorAtBufferStartLandsAfterPrompt()
    {
        QTuiInputLine line;
        line.setText(QStringLiteral("hello world this should fit comfortably"));
        line.setCursorPos(0);
        line.setTerminalWidth(40);

        QCOMPARE(line.cursorLine(), 0);
        QCOMPARE(line.cursorColumn(), 2);
    }

    void multipleLogicalLinesGetContinuationPrompt()
    {
        QTuiInputLine line;
        const QString text = QStringLiteral("first\nsecond\nthird");
        line.setText(text);
        line.setCursorPos(text.size());
        line.setTerminalWidth(20);

        QCOMPARE(line.lineCount(), 3);

        QTuiScreen screen(20, 5);
        line.render(screen, 0, 20);

        QCOMPARE(rowOf(screen, 0, 20).trimmed(), QStringLiteral("> first"));
        QCOMPARE(rowOf(screen, 1, 20).trimmed(), QStringLiteral(". second"));
        QCOMPARE(rowOf(screen, 2, 20).trimmed(), QStringLiteral(". third"));
        QCOMPARE(line.cursorLine(), 2);
        QCOMPARE(line.cursorColumn(), 7);
    }

    void wideCharsRespectCellBoundaries()
    {
        QTuiInputLine line;
        /* Each CJK glyph is two cells; with width=10 the prompt "> " takes
         * two cells leaving 8 cells = 4 wide chars on row 0, then 5 wide
         * chars per continuation row at the full width. Ten glyphs → 3
         * visual rows: 4 + 5 + 1. */
        const QString text = QStringLiteral("你好世界中国人民万岁");
        line.setText(text);
        line.setCursorPos(text.size());
        line.setTerminalWidth(10);

        QCOMPARE(line.lineCount(), 3);

        QTuiScreen screen(10, 4);
        line.render(screen, 0, 10);

        /* QTuiScreen stores one QChar per cell, so a wide glyph occupies a
         * single cell in the buffer even though it visually spans two
         * columns; trim trailing spaces before comparing to the source. */
        QCOMPARE(rowOf(screen, 0, 10).trimmed(), QStringLiteral("> 你好世界"));
        QCOMPARE(rowOf(screen, 1, 10).trimmed(), QStringLiteral("中国人民万"));
        QCOMPARE(rowOf(screen, 2, 10).trimmed(), QStringLiteral("岁"));
    }

    void bangPromptReplacesPrimary()
    {
        QTuiInputLine line;
        line.setText(QStringLiteral("!ls -la"));
        line.setCursorPos(7);
        line.setTerminalWidth(20);

        QCOMPARE(line.lineCount(), 1);

        QTuiScreen screen(20, 2);
        line.render(screen, 0, 20);

        QCOMPARE(rowOf(screen, 0, 20).trimmed(), QStringLiteral("! ls -la"));
        QCOMPARE(line.cursorColumn(), 8);
    }

    void emptyBufferShowsPlaceholder()
    {
        QTuiInputLine line;
        line.setPlaceholder(QStringLiteral("type something"));
        line.setTerminalWidth(40);

        QCOMPARE(line.lineCount(), 1);

        QTuiScreen screen(40, 2);
        line.render(screen, 0, 40);

        QCOMPARE(rowOf(screen, 0, 40).trimmed(), QStringLiteral("> type something"));
    }

    void suggestionIsSeparateFromTheDraft()
    {
        QTuiInputLine line;
        line.setPlaceholder(QStringLiteral("type something"));
        line.setGhostText(QStringLiteral("run tests"));
        QTuiScreen screen(64, 3);
        line.render(screen, 0, 64);
        QCOMPARE(
            rowOf(screen, 0, 64).trimmed(),
            QStringLiteral("> [Suggestion] run tests  Tab edit · Enter send"));
        QVERIFY(screen.at(2, 0).bold);
        QVERIFY(screen.at(15, 0).dim);
        QVERIFY(line.getText().isEmpty());
        QCOMPARE(line.cursorColumn(), 2);
        line.setText(QStringLiteral("run tests"));
        line.render(screen, 1, 64);
        QCOMPARE(rowOf(screen, 1, 64).trimmed(), QStringLiteral("> run tests"));
        QVERIFY(!screen.at(2, 1).dim);
        line.setSearchMode(true, QStringLiteral("run"), QStringLiteral("run tests"), false);
        line.render(screen, 2, 64);
        QVERIFY(!rowOf(screen, 2, 64).contains(QStringLiteral("Suggestion")));
    }

    void completionStaysOutsideTheDraft()
    {
        QTuiInputLine line;
        line.setText("/mo");
        line.setCursorPos(3);
        line.setTerminalWidth(40);
        line.setCompletionPreview("del");
        QTuiScreen screen(40, 2);
        line.render(screen, 0, 40);
        QCOMPARE(rowOf(screen, 0, 40).trimmed(), QString("> /model"));
        QCOMPARE(line.getText(), QString("/mo"));
        QCOMPARE(line.cursorColumn(), 5);
        QVERIFY(!screen.at(4, 0).dim);
        QVERIFY(screen.at(5, 0).dim);
        line.setCursorPos(2);
        line.render(screen, 1, 40);
        QCOMPARE(rowOf(screen, 1, 40).trimmed(), QString("> /mo"));
    }

    void narrowSuggestionKeepsTheLabel()
    {
        QTuiInputLine line;
        line.setGhostText(QStringLiteral("继续执行下一步"));
        QTuiScreen screen(22, 1);
        line.render(screen, 0, 22);
        QCOMPARE(rowOf(screen, 0, 22), QStringLiteral("> [Suggestion] 继续..."));
        QCOMPARE(line.lineCount(), 1);
    }

    void queuedMessagesShowPositionAndRemainRemovable()
    {
        QTuiQueuedList queue;
        const QString  request = QStringLiteral("run\ntests");
        queue.addRequest(request);
        QTuiScreen screen(40, 4);
        queue.render(screen, 0, 40);
        QCOMPARE(rowOf(screen, 0, 40).trimmed(), QStringLiteral("[Queued] run tests"));
        queue.addRequest(QStringLiteral("review"));
        queue.addRequest(QStringLiteral("check"));
        queue.addRequest(QStringLiteral("report"));
        QCOMPARE(queue.lineCount(), 3);
        queue.render(screen, 1, 40);
        QCOMPARE(rowOf(screen, 1, 40).trimmed(), QStringLiteral("[Queued 2/4] review"));
        QCOMPARE(rowOf(screen, 3, 40).trimmed(), QStringLiteral("[Queued 4/4] report"));
        queue.removeRequest(request);
        QTuiScreen next(40, 3);
        queue.render(next, 0, 40);
        QCOMPARE(rowOf(next, 0, 40).trimmed(), QStringLiteral("[Queued 1/3] review"));
    }

    void shortViewportFollowsCursor()
    {
        QTuiInputLine line;
        const QString text = QStringLiteral("first\nsecond\nthird\nfourth\nlast");
        line.setText(text);
        line.setTerminalWidth(20);
        line.setMaxVisibleLines(2);
        QCOMPARE(line.lineCount(), 2);
        for (const auto &word : text.split(QLatin1Char('\n'))) {
            line.setCursorPos(text.indexOf(word) + 1);
            QTuiScreen screen(20, 4);
            line.render(screen, 1, 20);
            QVERIFY(line.cursorLine() >= 0 && line.cursorLine() < line.lineCount());
            QCOMPARE(line.cursorColumn(), 3);
            QCOMPARE(rowOf(screen, 1 + line.cursorLine(), 20).mid(2).trimmed(), word);
            QVERIFY(rowOf(screen, 3, 20).trimmed().isEmpty());
        }
        line.setMaxVisibleLines(9);
        QCOMPARE(line.lineCount(), 5);
        QCOMPARE(line.cursorLine(), 4);
    }

    void oneRowViewportFollowsSoftWrapAndBlankLine()
    {
        QTuiInputLine line;
        const QString text = QStringLiteral("abcdefghij\n");
        line.setText(text);
        line.setTerminalWidth(8);
        line.setMaxVisibleLines(0);
        QCOMPARE(line.lineCount(), 1);
        line.setCursorPos(6);
        QTuiScreen wrapped(8, 1);
        line.render(wrapped, 0, 8);
        QCOMPARE(rowOf(wrapped, 0, 8).trimmed(), QStringLiteral("ghij"));
        QCOMPARE(line.cursorLine(), 0);
        QCOMPARE(line.cursorColumn(), 0);
        line.setCursorPos(text.size());
        QTuiScreen blank(8, 1);
        line.render(blank, 0, 8);
        QCOMPARE(rowOf(blank, 0, 8).trimmed(), QStringLiteral("."));
        QCOMPARE(line.cursorLine(), 0);
        QCOMPARE(line.cursorColumn(), 2);
    }

    void scrollKeepsLastVisibleLines()
    {
        QTuiInputLine line;
        QString       text;
        for (int i = 0; i < QTuiInputLine::MAX_VISIBLE_LINES + 3; ++i) {
            if (i > 0) {
                text.append(QLatin1Char('\n'));
            }
            text.append(QStringLiteral("line%1").arg(i));
        }
        line.setText(text);
        line.setCursorPos(text.size());
        line.setTerminalWidth(20);

        QCOMPARE(line.lineCount(), QTuiInputLine::MAX_VISIBLE_LINES);

        QTuiScreen screen(20, QTuiInputLine::MAX_VISIBLE_LINES);
        line.render(screen, 0, 20);

        const int last = QTuiInputLine::MAX_VISIBLE_LINES - 1;
        QCOMPARE(
            rowOf(screen, last, 20).trimmed(),
            QStringLiteral(". line%1").arg(QTuiInputLine::MAX_VISIBLE_LINES + 2));
    }
};

QSOC_TEST_MAIN(TestQTuiInputLineWrap)
#include "test_qtuiinputlinewrap.moc"
