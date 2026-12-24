// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

#include "agent/services/qagentcompletion.h"
#include "cli/qsoccommandcompletion.h"
#include "common/qsocchoicesearch.h"
#include "qsoc_test.h"

#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QtCore>
#include <QtTest>

class Test : public QObject
{
    Q_OBJECT

private slots:
    /* Helper: create a file with an empty content at the given relative path */
    static void touchFile(const QString &dirPath, const QString &rel)
    {
        QString   abs = QDir(dirPath).filePath(rel);
        QFileInfo fileInfo(abs);
        QDir().mkpath(fileInfo.absolutePath());
        QFile file(abs);
        if (file.open(QIODevice::WriteOnly)) {
            file.close();
        }
    }

    void rankedChoicesPreserveOriginalIndices()
    {
        const QStringList labels{"Old tool", "toolkit", "tool", "Tools", "Another"};
        const auto        literal = QSocChoiceSearch::match("TOOL", labels);
        QCOMPARE(literal.indices, QList<int>({2, 3, 1, 0}));
        QVERIFY(!literal.suggested);
        QCOMPARE(QSocChoiceSearch::match("", labels).indices, QList<int>({0, 1, 2, 3, 4}));
        QCOMPARE(
            QSocChoiceSearch::match("remote", labels, {"", "a remote host"}).indices,
            QList<int>({1}));
        const auto near = QSocChoiceSearch::match(
            "offical", {"Typical", "office", "Fast (Official)", "official", "offixal"});
        QVERIFY(near.suggested);
        QCOMPARE(near.indices, QList<int>({2, 3, 4, 1}));
        QVERIFY(QSocChoiceSearch::match("xy", labels).indices.isEmpty());
        QVERIFY(QSocChoiceSearch::match(QString(5000, 'x'), labels).indices.isEmpty());
    }

    void commandAndEffortCompletion()
    {
        QSocCommandCompletion completion;
        completion.commands = {"/model", "/help", "/agents", "/agents-history", "/effort"};
        completion.effort   = "high";
        const auto commands = completion.complete("/modle");
        QCOMPARE(commands.replacements, QStringList({"/model "}));
        QVERIFY(!commands.submitOnEnter);
        QVERIFY(completion.complete("/agents").labels.isEmpty());
        QCOMPARE(completion.complete("/HELP").replacements, QStringList({"/help "}));
        QVERIFY(completion.complete("/tmp/model").labels.isEmpty());
        QVERIFY(completion.complete(" /mod").labels.isEmpty());
        QVERIFY(completion.complete("/model\n/exit").labels.isEmpty());
        QVERIFY(completion.complete("/effort high").labels.isEmpty());
        const auto efforts = completion.complete("/effort ");
        QCOMPARE(efforts.prefix, QString("/effort "));
        QCOMPARE(efforts.highlight, 3);
        QCOMPARE(efforts.labels[3], QString("* high"));
        QVERIFY(efforts.submitOnEnter);
        const auto typo = completion.complete("/effort hgh");
        QCOMPARE(typo.replacements, QStringList({"high"}));
        QVERIFY(!typo.submitOnEnter);
        QCOMPARE(completion.complete("/effort hihg").replacements, typo.replacements);
        completion.levels = {"off", "low"};
        QVERIFY(completion.complete("/effort high").labels.isEmpty());
    }

    void weakMatchesNeedTab()
    {
        QSocCommandCompletion completion;
        completion.commands = {"/quit", "/model", "/help"};
        QVERIFY(completion.complete("/u").labels.isEmpty());
        QCOMPARE(completion.complete("/u", true).labels, QStringList({"/quit"}));
        QVERIFY(completion.complete("/tmp").labels.isEmpty());
        QVERIFY(completion.complete("/halt").labels.isEmpty());
        QCOMPARE(completion.complete("/mdoel").labels, QStringList({"/model"}));
        QCOMPARE(completion.complete("/mo").labels, QStringList({"/model"}));
        QVERIFY(completion.complete("/tmp/model", true).labels.isEmpty());

        QVERIFY(!QSocCommandCompletion::suggestFile("al", "alpha.h"));
        QVERIFY(!QSocCommandCompletion::suggestFile("all", "src/recall.cpp"));
        QVERIFY(!QSocCommandCompletion::suggestFile("tom.", "src/custom.h"));
        QVERIFY(!QSocCommandCompletion::suggestFile("team", "src/test_example.cpp"));
        QVERIFY(QSocCommandCompletion::suggestFile("eng", "src/engine.cpp"));
        QVERIFY(QSocCommandCompletion::suggestFile("src/eng", "lib/src/engine.cpp"));
        QVERIFY(QSocCommandCompletion::suggestFile("engien.cpp", "src/engine.cpp"));
    }

    void modelCompletionHidesUniqueKeys()
    {
        QSocCommandCompletion completion;
        completion.model        = "two";
        completion.models.names = {{"one", "Engine (Official)"}, {"two", "Engine (Local)"}};
        const auto all          = completion.complete("/model ");
        QCOMPARE(all.prefix, QString("/model "));
        QCOMPARE(all.labels, QStringList({"  Engine (Official)", "* Engine (Local)"}));
        QCOMPARE(all.highlight, 1);
        QVERIFY(all.submitOnEnter);
        QCOMPARE(completion.complete("/model on").labels, all.labels.mid(0, 1));
        QCOMPARE(completion.complete("/model loc").replacements, QStringList({"Engine (Local)"}));
        QVERIFY(completion.complete("/model Engine (Local)").labels.isEmpty());
        QVERIFY(completion.complete("/model one").labels.isEmpty());
        const auto typo = completion.complete("/model offical");
        QVERIFY(!typo.submitOnEnter);
        QCOMPARE(typo.replacements, QStringList({"Engine (Official)"}));
        QCOMPARE(completion.complete("/model official").labels, typo.labels);
        QVERIFY(completion.complete("/model officalxyz").labels.isEmpty());

        completion.models.names.insert("three", "Engine (Local)");
        const auto ambiguous = completion.complete("/model Engine (Local)");
        QCOMPARE(
            ambiguous.labels, QStringList({"  (three) Engine (Local)", "* (two) Engine (Local)"}));
        QCOMPARE(ambiguous.replacements, QStringList({"three", "two"}));
        QVERIFY(!ambiguous.submitOnEnter);
        completion.models.names.insert("Engine (Official)", "Studio");
        QCOMPARE(completion.models.resolve("Engine (Official)"), QStringList({"Engine (Official)"}));
        QCOMPARE(completion.models.argument("one"), QString("one"));
        completion.models.names.insert("extra", " Padded ");
        QCOMPARE(completion.models.argument("extra"), QString("extra"));
    }

    void fileCompletionRanksEditsAboveSubsequences()
    {
        const int near = QAgentCompletionEngine::fuzzyScore("src/engine.cpp", "engien.cpp");
        QVERIFY(near > 0);
        QVERIFY(near < QAgentCompletionEngine::fuzzyScore("src/engien.cpp", "engien.cpp"));
        QVERIFY(near > QAgentCompletionEngine::fuzzyScore("src/en___gi___en.cpp", "engien.cpp"));
        QVERIFY(QAgentCompletionEngine::fuzzyScore("src/engine.cpp", "engne") > 0);
        QVERIFY(QAgentCompletionEngine::fuzzyScore("src/engine.cpp", "src/engin.cpp") > 0);
    }

    void testFuzzyScoreExactBasename()
    {
        int score = QAgentCompletionEngine::fuzzyScore(
            QStringLiteral("src/foo.cpp"), QStringLiteral("foo.cpp"));
        QVERIFY(score > 0);
    }

    void testFuzzyScoreBasenameBeatsPath()
    {
        int exact = QAgentCompletionEngine::fuzzyScore(
            QStringLiteral("src/foo.cpp"), QStringLiteral("foo.cpp"));
        int subsequence = QAgentCompletionEngine::fuzzyScore(
            QStringLiteral("src/subdir/deep.cpp"), QStringLiteral("foo.cpp"));
        /* Exact basename match beats subsequence of some other file */
        QVERIFY(exact > subsequence);
    }

    void testFuzzyScoreNoMatchReturnsNegative()
    {
        int score = QAgentCompletionEngine::fuzzyScore(
            QStringLiteral("README.md"), QStringLiteral("xyzzy"));
        QCOMPARE(score, -1);
    }

    void testFuzzyScoreSubstringBeatsSubsequence()
    {
        int substr = QAgentCompletionEngine::fuzzyScore(
            QStringLiteral("src/hello.cpp"), QStringLiteral("hello"));
        int subseq = QAgentCompletionEngine::fuzzyScore(
            QStringLiteral("hpelelo.cpp"), QStringLiteral("hello"));
        QVERIFY(substr > subseq);
    }

    void testFuzzyScoreEmptyQuery()
    {
        int score = QAgentCompletionEngine::fuzzyScore(QStringLiteral("anything"), QString());
        QCOMPARE(score, 0);
    }

    void testScanFindsFiles()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());

        touchFile(tempDir.path(), QStringLiteral("foo.cpp"));
        touchFile(tempDir.path(), QStringLiteral("src/bar.cpp"));
        touchFile(tempDir.path(), QStringLiteral("src/baz.h"));

        QAgentCompletionEngine engine;
        engine.scan(tempDir.path());
        QStringList files = engine.allFiles();

        QVERIFY(files.contains(QStringLiteral("foo.cpp")));
        QVERIFY(files.contains(QStringLiteral("src/bar.cpp")));
        QVERIFY(files.contains(QStringLiteral("src/baz.h")));
    }

    void testScanIgnoresBuildAndGit()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());

        touchFile(tempDir.path(), QStringLiteral("src/foo.cpp"));
        touchFile(tempDir.path(), QStringLiteral("build/stale.o"));
        touchFile(tempDir.path(), QStringLiteral(".git/index"));
        touchFile(tempDir.path(), QStringLiteral(".qsoc/history"));

        QAgentCompletionEngine engine;
        engine.scan(tempDir.path());
        QStringList files = engine.allFiles();

        QVERIFY(files.contains(QStringLiteral("src/foo.cpp")));
        /* Ignored dirs should not appear */
        for (const QString &file : files) {
            QVERIFY(!file.startsWith(QStringLiteral("build/")));
            QVERIFY(!file.startsWith(QStringLiteral(".git/")));
            QVERIFY(!file.startsWith(QStringLiteral(".qsoc/")));
        }
    }

    void testScanIgnoresHiddenDirs()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());

        touchFile(tempDir.path(), QStringLiteral("src/foo.cpp"));
        touchFile(tempDir.path(), QStringLiteral(".hidden/leak.cpp"));

        QAgentCompletionEngine engine;
        engine.scan(tempDir.path());
        QStringList files = engine.allFiles();

        QVERIFY(files.contains(QStringLiteral("src/foo.cpp")));
        for (const QString &file : files) {
            QVERIFY(!file.startsWith(QStringLiteral(".hidden/")));
        }
    }

    void testCompleteReturnsSortedMatches()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());

        touchFile(tempDir.path(), QStringLiteral("README.md"));
        touchFile(tempDir.path(), QStringLiteral("src/foo.cpp"));
        touchFile(tempDir.path(), QStringLiteral("src/bar.cpp"));
        touchFile(tempDir.path(), QStringLiteral("docs/guide.md"));

        QAgentCompletionEngine engine;
        QStringList            results = engine.complete(tempDir.path(), QStringLiteral("foo"), 10);
        QVERIFY(!results.isEmpty());
        QCOMPARE(results.first(), QStringLiteral("src/foo.cpp"));
    }

    void testCompleteEmptyQueryReturnsAll()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());

        touchFile(tempDir.path(), QStringLiteral("a.cpp"));
        touchFile(tempDir.path(), QStringLiteral("b.cpp"));
        touchFile(tempDir.path(), QStringLiteral("c.cpp"));

        QAgentCompletionEngine engine;
        QStringList            results = engine.complete(tempDir.path(), QString(), 10);
        QCOMPARE(static_cast<int>(results.size()), 3);
    }

    void testCompleteRespectsMaxResults()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());

        for (int i = 0; i < 20; i++) {
            touchFile(tempDir.path(), QStringLiteral("file%1.cpp").arg(i));
        }

        QAgentCompletionEngine engine;
        QStringList            results = engine.complete(tempDir.path(), QStringLiteral("file"), 5);
        QCOMPARE(static_cast<int>(results.size()), 5);
    }

    void testCustomIgnoreDirs()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());

        touchFile(tempDir.path(), QStringLiteral("src/foo.cpp"));
        touchFile(tempDir.path(), QStringLiteral("vendor/third.cpp"));

        QAgentCompletionEngine engine;
        engine.setIgnoreDirs({QStringLiteral("vendor")});
        engine.scan(tempDir.path());
        QStringList files = engine.allFiles();

        QVERIFY(files.contains(QStringLiteral("src/foo.cpp")));
        for (const QString &file : files) {
            QVERIFY(!file.startsWith(QStringLiteral("vendor/")));
        }
    }

    void testCacheInvalidation()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());

        touchFile(tempDir.path(), QStringLiteral("first.cpp"));

        QAgentCompletionEngine engine;
        engine.scan(tempDir.path());
        QVERIFY(engine.allFiles().contains(QStringLiteral("first.cpp")));

        touchFile(tempDir.path(), QStringLiteral("second.cpp"));
        /* Without invalidation and within TTL, the new file won't show up */
        QStringList stale = engine.complete(tempDir.path(), QString(), 10);
        QVERIFY(!stale.contains(QStringLiteral("second.cpp")));

        engine.invalidateCache();
        QStringList fresh = engine.complete(tempDir.path(), QString(), 10);
        QVERIFY(fresh.contains(QStringLiteral("second.cpp")));
    }

    void testMissingProjectPathReturnsEmpty()
    {
        QAgentCompletionEngine engine;
        QStringList            results = engine.complete(
            QStringLiteral("/nonexistent/does/not/exist"), QStringLiteral("foo"), 10);
        QVERIFY(results.isEmpty());
    }
};

QSOC_TEST_MAIN(Test)
#include "test_qsocagentcompletion.moc"
