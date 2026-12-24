// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

#include "qsoc_test.h"
#include "tui/qtuiassistanttextblock.h"
#include "tui/qtuicodeblock.h"
#include "tui/qtuimenu.h"
#include "tui/qtuimenuinput_p.h"
#include "tui/qtuiscreen.h"
#include "tui/qtuitextlayout.h"
#include "tui/qtuiwidget.h"

#include <QProcess>
#include <QtTest>

namespace {
class Test : public QObject
{
    Q_OBJECT
private slots:
    void menuCellWidth()
    {
        QTuiMenu menu;
        menu.setItems({{QString::fromUcs4(U"中🚀英文ABC"), {}}});
        QTuiScreen screen(16, 3);
        menu.render(screen, 0, 12);
        QVERIFY(screen.toAnsi().contains(QString::fromUcs4(U"中🚀...")));
        QCOMPARE(screen.at(12, 1).text(), QString(" "));
    }

#ifdef Q_OS_WIN
    void menuConsoleKeys()
    {
        WCHAR            high = 0;
        KEY_EVENT_RECORD key{};
        key.uChar.UnicodeChar = u'中';
        QVERIFY(qtuiMenuKey(key, high).empty());
        key.bKeyDown = true;
        QCOMPARE(QString::fromStdString(qtuiMenuKey(key, high)), QStringLiteral("中"));
        key.uChar.UnicodeChar = 0xd83d;
        QVERIFY(qtuiMenuKey(key, high).empty());
        key.uChar.UnicodeChar = 0xde80;
        QCOMPARE(QString::fromStdString(qtuiMenuKey(key, high)), QString::fromUcs4(U"🚀"));
        key.uChar.UnicodeChar = 0;
        key.wVirtualKeyCode   = VK_DOWN;
        QCOMPARE(QString::fromStdString(qtuiMenuKey(key, high)), QStringLiteral("\033[B"));
    }
#endif

    void menuMouseSelection()
    {
#ifdef Q_OS_WIN
        QSKIP("Windows input requires a console handle");
#else
        if (qEnvironmentVariableIsSet("QSOC_TEST_MENU_CHILD")) {
            QTuiMenu menu;
            menu.setItems({{QStringLiteral("第一项"), {}}, {"second", {}}, {"third", {}}});
            menu.setSearchable(true);
            QCOMPARE(menu.exec(), 2);
            QCOMPARE(menu.exec(), 0);
            QCOMPARE(menu.exec(), 1);
            QCOMPARE(menu.exec(), 0);
            QCOMPARE(menu.exec(), 1);
            QCOMPARE(menu.exec(), 1);
            menu.setHighlight(0);
            menu.setItems({{"first", {}}, {"second", {}, true}, {"third", {}}});
            QCOMPARE(menu.exec(), 2);
            QCOMPARE(menu.exec(), 1);
            QCOMPARE(menu.exec(), 2);
            menu.setSearchable(false);
            menu.setHighlight(0);
            QCOMPARE(menu.exec(), 1);
            QList<QTuiMenu::MenuItem> items;
            for (int i = 0; i < 25; ++i) {
                items.append(QTuiMenu::MenuItem{QString::number(i), {}});
            }
            menu.setItems(items);
            menu.setHighlight(0);
            QCOMPARE(menu.exec(), 6);

            menu.setTitle(QStringLiteral("问题").repeated(45) + "\n问题末尾");
            menu.setItems({
                {"执行", QStringLiteral("说明\n").repeated(20) + "风险不可撤销"},
                {"暂停", "保留原状"},
            });
            menu.setHighlight(0);
            QCOMPARE(menu.exec(), -1); /* Enter pages before accepting. */
            QCOMPARE(menu.exec(), -1); /* Click changes the preview. */
            QCOMPARE(menu.exec(), 0);  /* Number, review, confirm. */
            QCOMPARE(menu.exec(), -1); /* Returning to page one blocks acceptance. */
            QCOMPARE(menu.exec(), 1);
            menu.setTitle("Pick");
            menu.setItems({{"one", {}}, {"two", {}}});
            QCOMPARE(menu.exec(), 0);
            return;
        }

        /* Pipes use the 80x24 fallback. The three items occupy rows 18 to 20. */
        QProcess            child;
        QProcessEnvironment env;
        env.insert("QSOC_TEST_MENU_CHILD", "1");
        child.setProcessEnvironment(env);
        child.start(QCoreApplication::applicationFilePath(), {"menuMouseSelection"});
        QVERIFY(child.waitForStarted(5000));
        child.write(
            "\033[<0;1;17M\033[<0;1;21M\033[<0;15;18M"      /* title, footer, outside */
            "\033[<32;1;18M\033[<2;1;18M\033[<0;1;18m"      /* drag, right, release */
            "\033[<0;14;20M\033[<0;1;18M"                   /* last, first */
            "s\033[3~e\033[1;5Dc\033[<0;1;19M\033[<0;1;18M" /* filtered blank, match */
            "第一🚀\177\r"                                  /* delete one Unicode character */
            "secod\r\r"                                     /* first Enter fills the suggestion */
            "zzz\r\025\r"                                   /* no match, clear, restore cursor */
            "\033OB\r\033OA\r"                              /* application cursor keys */
            "th\033[B\r"                                    /* filtered index */
            "\033[B\r"                                      /* keyboard */
            "\033[<64;1;3M\033[<0;1;3M"                     /* wheel up wraps, first after scroll */
            "\rq"
            "\033[<0;1;21Mq" /* second option below 18 detail rows */
            "1\033[6~\r"
            "\033[<65;1;2M\033[6~\033[5~\rq"
            "2\r"
            "1");
        child.closeWriteChannel();
        QVERIFY(child.waitForFinished(5000));
        QCOMPARE(child.exitStatus(), QProcess::NormalExit);
        const QByteArray output = child.readAllStandardOutput();
        QVERIFY2(child.exitCode() == 0, output.constData());
        QVERIFY(output.contains(">* second"));
        QVERIFY(output.contains(">  third"));
        QVERIFY(output.contains("问题末尾"));
        QVERIFY(output.contains("风险不可撤销"));
        QVERIFY(output.contains("保留原状"));
        QVERIFY(output.contains("PgDn"));
#endif
    }

    void screenRoundTrip()
    {
        const QString text = QString::fromUcs4(U"A🚀𝔸中Z");
        QCOMPARE(QTuiText::visualWidth(text), 7);
        QTuiScreen screen(7, 1);
        screen.putString(0, 0, text);
        QCOMPARE(screen.at(1, 0).codePoint(), char32_t(0x1f680));
        QCOMPARE(screen.at(3, 0).text(), QString::fromUcs4(U"𝔸"));
        QCOMPARE(screen.at(6, 0).character, QChar('Z'));
        QVERIFY(screen.toAnsi().contains(text));
        screen.putString(1, 0, "xy");
        QCOMPARE(screen.at(1, 0).text(), QString("x"));
        QVERIFY(!screen.toAnsi().contains(QString::fromUcs4(U"🚀")));
        screen.putString(6, 0, QString::fromUcs4(U"🚀"));
        QCOMPARE(screen.at(6, 0).character, QChar('Z'));
        screen.hline(0, '-');
        QVERIFY(!screen.toAnsi().contains(QString::fromUcs4(U"𝔸")));
    }
    void overwriteWideCells()
    {
        for (const QString &wide : {QString::fromUcs4(U"🚀"), QStringLiteral("中")}) {
            QTuiScreen screen(4, 1);
            screen.putString(0, 0, wide);
            screen.putChar(1, 0, 'x');
            QCOMPARE(screen.at(0, 0).text(), QString(" "));
            QCOMPARE(screen.at(1, 0).text(), QString("x"));
            QVERIFY(!screen.toAnsi().contains(wide));
            screen.putString(0, 0, "abcd");
            screen.putString(0, 0, wide);
            screen.putChar(0, 0, 'y');
            QCOMPARE(screen.at(1, 0).text(), QString(" "));
            QVERIFY(screen.toAnsi().contains("y cd"));
            screen.putString(1, 0, wide);
            screen.putString(0, 0, wide);
            QCOMPARE(screen.at(2, 0).text(), QString(" "));
        }
    }
    void blockRoundTrip()
    {
        const QString          source = QString::fromUcs4(U"a🚀𝔸中文z");
        QTuiAssistantTextBlock assistant(source);
        QTuiCodeBlock          code("text", source, false, -1);
        for (QTuiBlock *block :
             {static_cast<QTuiBlock *>(&assistant), static_cast<QTuiBlock *>(&code)}) {
            for (int width : {4, 8, 40}) {
                block->layout(width);
                QCOMPARE(block->toPlainText(), source);
                const QString ansi = block->toAnsi(width);
                QVERIFY(ansi.contains(QString::fromUcs4(U"🚀")));
                QVERIFY(ansi.contains(QString::fromUcs4(U"𝔸")));
                QVERIFY(!ansi.contains(QChar::ReplacementCharacter));
            }
        }
    }
    void selectionAndWrapping()
    {
        QTuiStyledRun run;
        run.text        = QString::fromUcs4(U"A🚀𝔸Z");
        const auto rows = qtuiWrapStyledRuns({run}, 0, 3);
        QCOMPARE(rows.size(), 2);
        QCOMPARE(rows[0].runs.first().text, QString::fromUcs4(U"A🚀"));
        QCOMPARE(rows[1].startColInLogical, 3);
        QCOMPARE(qtuiSelectedLogicalText(rows, {run.text}, 0, 2, 0, 2), QString::fromUcs4(U"🚀"));
        QCOMPARE(qtuiSelectedLogicalText(rows, {run.text}, 1, 0, 1, 0), QString::fromUcs4(U"𝔸"));
        QCOMPARE(qtuiSelectedLogicalText(rows, {run.text}, 0, 0, 1, 1), run.text);
    }
};
} // namespace

QSOC_TEST_MAIN(Test)
#include "test_qtuiscalar.moc"
