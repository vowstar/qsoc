// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

#include "qsoc_test.h"
#include "tui/qtuidiffblock.h"
#include "tui/qtuiscreen.h"
#include "tui/qtuiscrollview.h"

#include <QtTest>

namespace {
std::unique_ptr<QTuiDiffBlock> patch(const QString &path, int changes)
{
    auto diff = std::make_unique<QTuiDiffBlock>("--- a/" + path, "+++ b/" + path);
    diff->addRow(QTuiDiffBlock::Kind::Hunk, QStringLiteral("@@ -1,2 +1,%1 @@").arg(changes));
    diff->addRow(QTuiDiffBlock::Kind::Context, QStringLiteral(" unchanged"));
    diff->addRow(QTuiDiffBlock::Kind::Del, QStringLiteral("-old"));
    for (int i = 1; i < changes; ++i)
        diff->addRow(QTuiDiffBlock::Kind::Add, QStringLiteral("+line%1").arg(i));
    return diff;
}

QString screenLine(const QTuiScreen &screen, int row)
{
    QString text;
    for (int col = 0; col < screen.width(); ++col)
        text += screen.at(col, row).character;
    return text.trimmed();
}
} // namespace

class Test : public QObject
{
    Q_OBJECT

private slots:
    void foldsByChangedLineCount();
    void adjacentFilesKeepHistoryAndSelection();
    void expandedDiffKeepsReadingPosition();
    void emptyDiffStillCarriesHeaders();
    void rowsAccumulateAndLayout();
    void plainTextRoundsTripsAsUnifiedDiff();
    void markdownWrapsInDiffFence();
    void foldCollapsesToSummary();
    void wideRowLaysOut();
    void dragCopyYieldsSignStrippedContent();
    void gutterSignsAndNumbersAreDecorative();
    void longRowWrapsAndCopiesAsOneLine();
};

void Test::foldsByChangedLineCount()
{
    for (const int changes : {6, 7, 20, 21, 500}) {
        auto          diff     = patch(QStringLiteral("long/directory/name/x.c"), changes);
        const QString original = diff->toPlainText();
        QVERIFY(
            original.startsWith("--- a/long/directory/name/x.c\n+++ b/long/directory/name/x.c\n"));
        diff->layout(18);
        QCOMPARE(diff->isFolded(), changes > 6);
        QCOMPARE(diff->rowCount(), changes <= 6 ? changes + 4 : changes <= 20 ? 4 : 1);
        if (changes > 6) {
            QTuiScreen screen(18, 4);
            for (int i = 0; i < diff->rowCount(); ++i)
                diff->paintRow(screen, i, i, 0, 18, false, false);
            QVERIFY(screenLine(screen, 0).contains(QStringLiteral("+%1 −1 x.c").arg(changes - 1)));
            if (changes <= 20) {
                QCOMPARE(screenLine(screen, 1), QStringLiteral("-old"));
                QCOMPARE(screenLine(screen, 3), QStringLiteral("+line2"));
            }
        }
        diff->setFolded(false);
        diff->layout(80);
        QCOMPARE(diff->rowCount(), changes + 4);
        QCOMPARE(diff->toPlainText(), original);
        QVERIFY(diff->toMarkdown().contains(original));
    }
}

void Test::adjacentFilesKeepHistoryAndSelection()
{
    QTuiScrollView view;
    view.appendBlock(patch("first.c", 3));
    const QString first = view.lastBlock()->toPlainText();
    view.appendBlock(patch("second.c", 5));
    const QString patches = first + view.lastBlock()->toPlainText();
    view.appendLine("Conclusion");
    view.appendBlock(patch("last.c", 21));
    QTuiScreen screen(60, 24);
    view.render(screen, 0, 24, 60);
    QCOMPARE(view.totalLines(), 4);
    QVERIFY(screenLine(screen, 21).contains("2 files changed +6 −2"));
    QVERIFY(screenLine(screen, 22).contains("Conclusion"));
    QVERIFY(screenLine(screen, 23).contains("last.c"));
    view.setFocusedBlockIdx(0);
    QCOMPARE(view.copyFocusedAsPlainText(), patches);
    QCOMPARE(view.copyFocusedAsMarkdown().count("```diff"), 2);
    view.toggleFocusedFold();
    QTuiScreen opened(60, 24);
    view.render(opened, 0, 24, 60);
    QVERIFY(screenLine(opened, 6).contains("--- a/first.c"));
    QVERIFY(screenLine(opened, 13).contains("--- a/second.c"));
    QCOMPARE(view.blockSelectedLogicalText(0, 5, 0, 5, 50), QStringLiteral("old"));
    view.toggleFocusedFold();
    QTuiScreen narrow(16, 5);
    view.render(narrow, 0, 5, 16);
    QVERIFY(screenLine(narrow, 2).contains("2 files +6 −2"));
    QCOMPARE(view.copyFocusedAsPlainText(), patches);
    QCOMPARE(view.toPlainText().count("--- a/first.c"), 1);
    view.foldAllImagePreviews();
    QVERIFY(view.toAnsi(60).contains("line20"));
}

void Test::expandedDiffKeepsReadingPosition()
{
    QTuiScrollView view;
    view.appendBlock(patch("large.c", 30));
    QTuiScreen screen(36, 6);
    view.render(screen, 0, 6, 36);
    view.setFocusedBlockIdx(0);
    view.toggleFocusedFold();
    view.render(screen, 0, 6, 36);
    QVERIFY(screenLine(screen, 0).contains("--- a/large.c"));
    view.scrollDown(8);
    view.render(screen, 0, 6, 36);
    const auto reading = screenLine(screen, 0);
    view.appendLine("Finished");
    view.render(screen, 0, 6, 36);
    QCOMPARE(screenLine(screen, 0), reading);
    view.toggleFocusedFold();
    QTuiScreen folded(36, 6);
    view.render(folded, 0, 6, 36);
    QVERIFY(screenLine(folded, 4).contains("+29 −1"));
    QCOMPARE(screenLine(folded, 5).left(35).trimmed(), QStringLiteral("Finished"));
}

void Test::emptyDiffStillCarriesHeaders()
{
    QTuiDiffBlock block(QStringLiteral("a/foo.txt"), QStringLiteral("b/foo.txt"));
    block.layout(80);
    QCOMPARE(block.rowCount(), 2); /* both --- and +++ headers */
}

void Test::rowsAccumulateAndLayout()
{
    QTuiDiffBlock block(QStringLiteral("a/foo.txt"), QStringLiteral("b/foo.txt"));
    block.addRow(QTuiDiffBlock::Kind::Hunk, QStringLiteral("@@ -1,3 +1,4 @@"));
    block.addRow(QTuiDiffBlock::Kind::Context, QStringLiteral(" alpha"));
    block.addRow(QTuiDiffBlock::Kind::Add, QStringLiteral("+bravo"));
    block.addRow(QTuiDiffBlock::Kind::Del, QStringLiteral("-charlie"));
    block.layout(80);
    QCOMPARE(block.rowCount(), 6);
}

void Test::plainTextRoundsTripsAsUnifiedDiff()
{
    QTuiDiffBlock block(QStringLiteral("a/foo.txt"), QStringLiteral("b/foo.txt"));
    block.addRow(QTuiDiffBlock::Kind::Hunk, QStringLiteral("@@ -1 +1 @@"));
    block.addRow(QTuiDiffBlock::Kind::Del, QStringLiteral("-old"));
    block.addRow(QTuiDiffBlock::Kind::Add, QStringLiteral("+new"));
    const QString out = block.toPlainText();
    QVERIFY(out.startsWith(QStringLiteral("--- a/foo.txt\n")));
    QVERIFY(out.contains(QStringLiteral("+++ b/foo.txt\n")));
    QVERIFY(out.contains(QStringLiteral("@@ -1 +1 @@\n")));
    QVERIFY(out.contains(QStringLiteral("-old\n")));
    QVERIFY(out.contains(QStringLiteral("+new\n")));
}

void Test::markdownWrapsInDiffFence()
{
    QTuiDiffBlock block(QStringLiteral("a/x"), QStringLiteral("b/x"));
    block.addRow(QTuiDiffBlock::Kind::Add, QStringLiteral("+ok"));
    const QString md = block.toMarkdown();
    QVERIFY(md.startsWith(QStringLiteral("```diff\n")));
    QVERIFY(md.endsWith(QStringLiteral("```\n")));
    QVERIFY(md.contains(QStringLiteral("+ok")));
}

void Test::foldCollapsesToSummary()
{
    QTuiDiffBlock block(QStringLiteral("a/foo"), QStringLiteral("b/foo"));
    block.addRow(QTuiDiffBlock::Kind::Add, QStringLiteral("+1"));
    block.addRow(QTuiDiffBlock::Kind::Add, QStringLiteral("+2"));
    block.addRow(QTuiDiffBlock::Kind::Add, QStringLiteral("+3"));
    block.layout(80);
    QVERIFY(block.rowCount() > 1);
    block.setFolded(true);
    block.layout(80);
    QCOMPARE(block.rowCount(), 1);
}

void Test::wideRowLaysOut()
{
    /* A row far wider than the viewport still lays out without error.
     * Horizontal scroll has been removed; Stage 4 makes diffs wrap. */
    QTuiDiffBlock block(QStringLiteral("a/x"), QStringLiteral("b/x"));
    block.addRow(QTuiDiffBlock::Kind::Add, QString(120, QLatin1Char('A')));
    block.layout(40);
    QVERIFY(block.rowCount() >= 1);
}

void Test::dragCopyYieldsSignStrippedContent()
{
    /* Mouse-drag copy returns the code content without +/- signs, line
     * numbers, or the file/hunk headers. */
    QTuiDiffBlock block(QStringLiteral("a/f"), QStringLiteral("b/f"));
    block.addRow(QTuiDiffBlock::Kind::Hunk, QStringLiteral("@@ -1,2 +1,2 @@"));
    block.addRow(QTuiDiffBlock::Kind::Context, QStringLiteral(" ctx"));
    block.addRow(QTuiDiffBlock::Kind::Del, QStringLiteral("-old"));
    block.addRow(QTuiDiffBlock::Kind::Add, QStringLiteral("+new"));
    block.layout(80);

    const QString copied = block.selectedLogicalText(0, 0, block.rowCount() - 1, 1000);
    QCOMPARE(copied, QStringLiteral("ctx\nold\nnew"));
}

void Test::gutterSignsAndNumbersAreDecorative()
{
    /* The line number + sign gutter must be decorative so selection /
     * copy skip it; the payload text must be selectable. */
    QTuiDiffBlock block(QStringLiteral("a/f"), QStringLiteral("b/f"));
    block.addRow(QTuiDiffBlock::Kind::Hunk, QStringLiteral("@@ -1,1 +1,1 @@"));
    block.addRow(QTuiDiffBlock::Kind::Add, QStringLiteral("+hello"));
    block.layout(80);

    QTuiScreen screen(80, 8);
    for (int r = 0; r < block.rowCount(); ++r) {
        block.paintRow(screen, r, r, 0, 80, false, false);
    }
    /* Locate the Add row: the one whose non-decorative text is "hello".
     * (The hunk header row also contains '+', but as its own content.) */
    int addRow = -1;
    for (int row = 0; row < 8 && addRow < 0; ++row) {
        QString nonDeco;
        for (int col = 0; col < 80; ++col) {
            const QTuiCell &cell = screen.at(col, row);
            if (!cell.decorative) {
                nonDeco += cell.character;
            }
        }
        if (nonDeco.trimmed() == QStringLiteral("hello")) {
            addRow = row;
        }
    }
    QVERIFY(addRow >= 0); /* content is non-decorative and intact */

    bool gutterSignDecorative = false;
    for (int col = 0; col < 80; ++col) {
        const QTuiCell &cell = screen.at(col, addRow);
        if (cell.character == QLatin1Char('+')) {
            QVERIFY(cell.decorative); /* the sign sits in the gutter */
            gutterSignDecorative = true;
        }
    }
    QVERIFY(gutterSignDecorative);
}

void Test::longRowWrapsAndCopiesAsOneLine()
{
    /* A long add line wraps onto several rows but copies back as one
     * logical line without the sign. */
    const QString content = QStringLiteral(
        "abcdefghijklmnopqrstuvwxyz0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ");
    QTuiDiffBlock block(QStringLiteral("a/f"), QStringLiteral("b/f"));
    block.addRow(QTuiDiffBlock::Kind::Hunk, QStringLiteral("@@ -1,1 +1,1 @@"));
    block.addRow(QTuiDiffBlock::Kind::Add, QLatin1Char('+') + content);
    block.layout(20);

    /* 2 headers + hunk + multiple wrapped add rows. */
    QVERIFY(block.rowCount() > 4);
    const QString copied = block.selectedLogicalText(0, 0, block.rowCount() - 1, 1000);
    QCOMPARE(copied, content);
}

QSOC_TEST_MAIN(Test)
#include "test_qtuidiffblock.moc"
