// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

#include "agent/qsocbashtasksource.h"
#include "agent/qsocshellcommand.h"
#include "agent/tool/qsoctoolshell.h"
#include "common/qsocboundedcapture.h"
#include "qsoc_test.h"

#include <QElapsedTimer>
#include <QtCore>
#include <QtTest>

#include <algorithm>
#include <limits>

#include <optional>

#ifdef Q_OS_LINUX
#include <sys/syscall.h>
#endif

#ifdef Q_OS_UNIX
#include <cerrno>
#include <signal.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace {

/** Pull the tracked id out of a "Started in background." reply. */
int backgroundProcessId(const QString &reply)
{
    const QRegularExpressionMatch match
        = QRegularExpression(QStringLiteral("Process ID: (\\d+)")).match(reply);
    return match.hasMatch() ? match.captured(1).toInt() : -1;
}

/** Tracked ids currently in the registry, in ascending order. */
QList<int> backgroundIds()
{
    QList<int> ids;
    for (const auto &snapshot : QSocToolShellBash::snapshotActive()) {
        ids.append(snapshot.id);
    }
    std::sort(ids.begin(), ids.end());
    return ids;
}

#ifdef Q_OS_UNIX
bool processExists(const qint64 processId)
{
    if (processId <= 0) {
        return false;
    }
    errno = 0;
    return ::kill(static_cast<pid_t>(processId), 0) == 0 || errno == EPERM;
}
#endif

class IsolatedTestProcess final : public QProcess
{
#if defined(Q_OS_UNIX) && QT_VERSION < 0x060000
protected:
    void setupChildProcess() override
    {
        if (::setpgid(0, 0) != 0) {
            ::_exit(127);
        }
    }
#endif
};

void prepareIsolatedTestProcess(QProcess *process)
{
#if defined(Q_OS_UNIX) && QT_VERSION >= 0x060000
    process->setChildProcessModifier([]() {
        if (::setpgid(0, 0) != 0) {
            ::_exit(127);
        }
    });
#else
    Q_UNUSED(process);
#endif
}

class Test : public QObject
{
    Q_OBJECT

private slots:
    void cleanup() { QSocToolShellBash::killAllActive(); }

    void stopSeparateSession_data()
    {
        QTest::addColumn<QString>("operation");
        for (const auto *op : {"abort", "kill", "terminate"})
            QTest::newRow(op) << QString::fromLatin1(op);
    }

    void stopSeparateSession()
    {
#if defined(Q_OS_LINUX) && defined(SYS_pidfd_open) && defined(SYS_pidfd_send_signal)
        QFETCH(QString, operation);
        if (QStandardPaths::findExecutable("setsid").isEmpty()
            || !QFileInfo::exists("/proc/thread-self/children"))
            QSKIP("Requires setsid and procfs children");
        const int probe = static_cast<int>(::syscall(SYS_pidfd_open, ::getpid(), 0));
        if (probe < 0)
            QSKIP("Kernel does not support process descriptors");
        ::close(probe);
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        QSocToolShellBash  bash;
        QSocToolBashManage manage;
        QProcess           sibling;
        sibling.start("sleep", {"30"});
        QVERIFY(sibling.waitForStarted());
        const auto stopSibling = qScopeGuard([&]() {
            sibling.kill();
            sibling.waitForFinished();
        });
        QFile      marker(directory.filePath("ready"));
        const auto ready = [&]() { return marker.size() > 0; };
        QTimer     cancel;
        connect(&cancel, &QTimer::timeout, &bash, [&]() {
            if (ready())
                bash.abort();
        });
        const bool foreground = operation == "abort";
        if (foreground)
            cancel.start(10);
        const auto reply = bash.execute(
            {{"command", "setsid sh -c 'trap \"\" TERM; echo $$ > ready; exec sleep 20' & wait"},
             {"working_directory", directory.path().toStdString()},
             {"background", !foreground},
             {"timeout", 3000}});
        cancel.stop();
        QTRY_VERIFY_WITH_TIMEOUT(ready(), 1000);
        QVERIFY(marker.open(QIODevice::ReadOnly));
        const auto pid = marker.readAll().trimmed().toLongLong();
        QVERIFY(pid > 1);
        const auto cleanupChild = qScopeGuard([pid]() {
            if (processExists(pid))
                ::kill(static_cast<pid_t>(pid), SIGKILL);
        });
        if (foreground) {
            QCOMPARE(reply, QStringLiteral("Command aborted."));
        } else {
            const int id = backgroundProcessId(reply);
            QVERIFY(id > 0);
            const auto stopped = manage.execute(
                {{"action", operation.toStdString()},
                 { "process_id",
                   id }});
            QVERIFY2(stopped.contains("killed"), qPrintable(stopped));
        }
        QTRY_VERIFY_WITH_TIMEOUT(!processExists(pid), 1000);
        QCOMPARE(sibling.state(), QProcess::Running);
#else
        QSKIP("Requires Linux process descriptors");
#endif
    }

    void foregroundOutputArrivesBeforeTheCommandCanFinish()
    {
        QTemporaryDir directory(QDir::tempPath() + "/test_qsoc_live_XXXXXX");
        QVERIFY(directory.isValid());
        QSocToolRegistry registry;
        registry.registerTool(new QSocToolShellBash);
        QObject       owner;
        QString       output;
        const QString result = registry.executeTool(
            "bash",
            {{"command",
              "printf 'first\\n'; i=0; while [ ! -f release ] && [ \"$i\" -lt 100 ]; "
              "do i=$((i+1)); sleep 0.02; done; test -f release || exit 9; printf 'second\\n'"},
             {"working_directory", directory.path().toStdString()},
             {"timeout", 5000}},
            &owner,
            [&](const QString &chunk) {
                output += chunk;
                if (output.contains("first")) {
                    QFile release(directory.filePath("release"));
                    QVERIFY(release.open(QIODevice::WriteOnly));
                }
            });
        QVERIFY2(result.contains("second"), qPrintable(result));
        QVERIFY(output.contains("first\n"));
        QVERIFY(output.contains("second\n"));
    }

    void foregroundLongOutputKeepsHeadAndTail()
    {
#ifdef Q_OS_WIN
        QSKIP("The bash tool is unavailable on Windows");
#else
        QSocToolShellBash bash;
        const QString     result = bash.execute(
            {{"command", "seq 1 1000000; echo ERROR_TAIL; exit 3"}, {"timeout", 30000}});
        QVERIFY2(
            result.startsWith("status: failed\nexit_code: 3\n1\n2\n3\n"),
            qPrintable(result.left(80)));
        QVERIFY(result.endsWith("ERROR_TAIL\n"));
        QVERIFY(QSocBoundedCapture::isElided(result));
        QVERIFY(result.toUtf8().size() <= QSocBoundedCapture::kDefaultLimit + 64);
#endif
    }

    /* Counterexample: stdin was an open pipe, so a command reading it waited
     * for the whole timeout and was left running. */
    void aCommandReadingStdinSeesEndOfFile()
    {
#ifdef Q_OS_WIN
        QSKIP("The bash tool is unavailable on Windows");
#else
        QSocToolShellBash bash;
        QElapsedTimer     clock;
        clock.start();
        const QString result = bash.execute({{"command", "cat; echo after-cat"}, {"timeout", 2000}});
        QVERIFY2(clock.elapsed() < 1500, qPrintable(QString::number(clock.elapsed())));
        QVERIFY2(result.contains(QStringLiteral("after-cat")), qPrintable(result));
        QVERIFY2(!result.contains(QStringLiteral("STILL RUNNING")), qPrintable(result));
        QCOMPARE(QSocToolShellBash::activeProcessCount(), 0);
#endif
    }

    void foregroundOutputPastTheCapStaysAliveWithBoundedDisk()
    {
#ifndef Q_OS_LINUX
        QSKIP("Releasing consumed capture blocks needs Linux");
#else
        QSocToolShellBash bash;
        const QString     result = bash.execute(
            {{"command",
              "yes | head -c 20000000; sleep 1; printf 'BLOCKS=%s\\n' \"$(stat -L -c %b "
              "/proc/$$/fd/1)\""},
             {"max_output", 1000000},
             {"timeout", 30000}});
        QVERIFY2(result.startsWith("status: ok\nexit_code: 0\ny\ny\n"), qPrintable(result.left(80)));
        const QRegularExpressionMatch blocks
            = QRegularExpression(QStringLiteral("BLOCKS=(\\d+)\n$")).match(result);
        QVERIFY2(blocks.hasMatch(), qPrintable(result.right(200)));
        QVERIFY2(
            blocks.captured(1).toLongLong() * 512 < 4 * 1024 * 1024, qPrintable(blocks.captured(1)));
        QVERIFY(QSocBoundedCapture::isElided(result));
        QVERIFY(QSocToolShellBash::snapshotActive().isEmpty());
#endif
    }

    void backgroundCollectedOutputKeepsTheTail()
    {
#ifdef Q_OS_WIN
        QSKIP("The bash tool is unavailable on Windows");
#else
        QSocToolShellBash  bash;
        QSocToolBashManage manage;
        const QString      reply = bash.execute(
            {{"command", "seq 1 1000000; echo BG_TAIL"},
             {"background", true},
             {"max_output", 50000000}});
        const int processId = backgroundProcessId(reply);
        QVERIFY2(processId >= 0, qPrintable(reply));
        const QString result = manage.execute(
            {{"process_id", processId}, {"action", "wait"}, {"timeout", 30000}});
        QVERIFY2(
            result.startsWith("Process completed (exit code 0):\n1\n2\n"),
            qPrintable(result.left(80)));
        QVERIFY(result.endsWith("BG_TAIL\n"));
#endif
    }

    void processOutcomeIsIndependentOfOutputText()
    {
        QSocToolRegistry registry;
        registry.registerTool(new QSocToolShellBash);
        QObject    owner;
        auto       outcome = QSocToolResultStatus::Uncertain;
        const auto record  = [&](QSocToolResultStatus value) { outcome = value; };
        const auto text    = registry.executeTool(
            "bash",
            {{"command", "printf 'Error: ordinary output\\nCommand exited with code 7:\\n'"}},
            &owner,
            {},
            record);
        QVERIFY(text.startsWith("status: ok\nexit_code: 0\nError:"));
        QCOMPARE(outcome, QSocToolResultStatus::Ok);
        registry.executeTool("bash", {{"command", "exit 7"}}, &owner, {}, record);
        QCOMPARE(outcome, QSocToolResultStatus::Failed);
        registry
            .executeTool("bash", {{"command", "sleep 5"}, {"background", true}}, &owner, {}, record);
        QCOMPARE(outcome, QSocToolResultStatus::Dispatched);
    }

    void backgroundFailureIsNotCompleted()
    {
        QSocToolShellBash  bash;
        QSocBashTaskSource source(&bash);
        const QString      reply = bash.execute({{"command", "exit 7"}, {"background", true}});
        QVERIFY2(backgroundProcessId(reply) >= 0, qPrintable(reply));
        QTRY_VERIFY_WITH_TIMEOUT(
            !source.listTasks().isEmpty() && QSocTask::isTerminal(source.listTasks().first().status),
            5000);
        QCOMPARE(source.listTasks().first().status, QSocTask::Status::Failed);
        const auto snapshot = QSocToolShellBash::snapshotActive().first();
        QCOMPARE(snapshot.exitCode, 7);
        QVERIFY(!snapshot.crashed);
        QVERIFY(!snapshot.stopRequested);
    }

    void prompt_ynVariants()
    {
        /* Detector returns the last match in the trailing slice; the
         * "(y/n)" parenthesized form should win over a vaguer "are you
         * sure" earlier in the same line. */
        QCOMPARE(QSocToolShellBash::detectInteractivePrompt("Continue (y/n)?"), QString("(y/n)"));
        QCOMPARE(QSocToolShellBash::detectInteractivePrompt("Are you sure (Y/N)? "), QString("(Y/N)"));
        /* Bracket variant is intentionally NOT supported: "[n/Y]" gets
         * past the parens-only matcher. */
        QVERIFY(QSocToolShellBash::detectInteractivePrompt("Proceed [n/Y] ").isEmpty());
    }

    void prompt_pressEnter()
    {
        QVERIFY(!QSocToolShellBash::detectInteractivePrompt("Press Enter to continue").isEmpty());
        QVERIFY(!QSocToolShellBash::detectInteractivePrompt("press any key to continue").isEmpty());
    }

    void prompt_password()
    {
        QCOMPARE(
            QSocToolShellBash::detectInteractivePrompt("[sudo] password: "), QString("password:"));
        QCOMPARE(
            QSocToolShellBash::detectInteractivePrompt("Enter passphrase: "),
            QString("passphrase:"));
    }

    void prompt_negativeCases()
    {
        /* Real progress output that mentions yes/no in passing must NOT
         * trigger; the regex is anchored to the trailing fragment. */
        QVERIFY(QSocToolShellBash::detectInteractivePrompt("yes I will do it later").isEmpty());
        QVERIFY(QSocToolShellBash::detectInteractivePrompt("hello world").isEmpty());
        /* "every PR" style trailing words that vaguely look like prompts. */
        QVERIFY(
            QSocToolShellBash::detectInteractivePrompt("printed continue successfully").isEmpty());
    }

    void prompt_promptMidStreamDecaysAsTailGrows()
    {
        QVERIFY(QSocToolShellBash::detectInteractivePrompt("Continue (y/n)?\nworking").isEmpty());
        QVERIFY(QSocToolShellBash::detectInteractivePrompt("Continue (y/n)? yes").isEmpty());
        QCOMPARE(
            QSocToolShellBash::detectInteractivePrompt("ready\nContinue (y/n)?\n"),
            QString("(y/n)"));
        /* If "(y/n)?" appeared 200 chars ago, the new tail's last 120
         * chars should not match. The detector slices to 120 chars. */
        QString tail = QStringLiteral("(y/n)?\n") + QString(200, QLatin1Char('x'));
        QVERIFY(QSocToolShellBash::detectInteractivePrompt(tail).isEmpty());
    }

    void backgroundPromptWarnsOncePerQuietPeriod()
    {
        QTemporaryDir directory(QDir::tempPath() + "/test_qsoc_prompt_XXXXXX");
        QVERIFY(directory.isValid());
        QSocToolShellBash bash;
        QSignalSpy        stuck(&bash, &QSocToolShellBash::processStuckDetected);
        QSignalSpy        resumed(&bash, &QSocToolShellBash::processProgressResumed);
        QSignalSpy        finished(&bash, &QSocToolShellBash::backgroundProcessFinished);
        const QString     reply = bash.execute(
            {{"command",
              "i=0; while [ ! -f release ] && [ \"$i\" -lt 200 ]; do i=$((i+1)); sleep 0.05; done"},
             {"working_directory", directory.path().toStdString()},
             {"background", true}});
        const int id = backgroundProcessId(reply);
        QVERIFY2(id > 0, qPrintable(reply));
        const auto snapshot = [&] { return QSocToolShellBash::snapshotActive(&bash).first(); };
        QFile      log(snapshot().outputPath);
        QVERIFY(log.open(QIODevice::WriteOnly | QIODevice::Append));
        const auto append = [&](const QByteArray &text) {
            QCOMPARE(log.write(text), text.size());
            QVERIFY(log.flush());
        };
        const auto tick = [&](qint64 now) {
            QVERIFY(
                QMetaObject::invokeMethod(
                    &bash, "tickWatchdog", Qt::DirectConnection, Q_ARG(qint64, now)));
        };
        append("Continue (y/n)?");
        tick(0);
        tick(44000);
        tick(45000);
        tick(47000);
        QCOMPARE(stuck.count(), 0);
        tick(49000);
        tick(51000);
        QCOMPARE(stuck.count(), 1);
        QCOMPARE(stuck.first().first().toInt(), id);
        QVERIFY(snapshot().isStuck);

        append("\nworking\n");
        tick(53000);
        QVERIFY(!snapshot().isStuck);
        tick(98000);
        tick(100000);
        tick(102000);
        QCOMPARE(stuck.count(), 1);
        QCOMPARE(resumed.count(), 1);
        QCOMPARE(resumed.first().first().toInt(), id);

        append("Press Enter to continue");
        tick(104000);
        tick(149000);
        tick(151000);
        tick(153000);
        QCOMPARE(stuck.count(), 2);
        log.close();
        QFile release(directory.filePath("release"));
        QVERIFY(release.open(QIODevice::WriteOnly));
        release.close();
        QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 5000);
        QVERIFY(!snapshot().isStuck);
        QCOMPARE(resumed.count(), 1);
    }

    void managementWaits_areSafeAndAbortable()
    {
#ifdef Q_OS_WIN
        QSKIP("The bash tool is unavailable on Windows");
#else
        if (!qEnvironmentVariableIsSet("QSOC_TEST_SHELL_MANAGE_CHILD")) {
            QTemporaryDir scratch;
            QVERIFY(scratch.isValid());

            IsolatedTestProcess child;
            auto                environment = QProcessEnvironment::systemEnvironment();
            environment.insert(QStringLiteral("QSOC_TEST_SHELL_MANAGE_CHILD"), QStringLiteral("1"));
            environment.insert(QStringLiteral("TMPDIR"), scratch.path());
            child.setProcessEnvironment(environment);
            prepareIsolatedTestProcess(&child);
            child.start(
                QCoreApplication::applicationFilePath(),
                {QStringLiteral("managementWaits_areSafeAndAbortable")});
            QVERIFY(child.waitForStarted(5000));
            const qint64 childPid = child.processId();
            const bool   stopped  = child.waitForFinished(12000);
#ifdef Q_OS_UNIX
            const bool cleanExit = stopped && child.exitStatus() == QProcess::NormalExit
                                   && child.exitCode() == 0;
            if (!cleanExit && childPid > 0) {
                ::kill(-static_cast<pid_t>(childPid), SIGKILL);
            }
#endif
            if (!stopped) {
                child.waitForFinished(1000);
            }
            const QByteArray childOutput = child.readAllStandardOutput()
                                           + child.readAllStandardError();
            QVERIFY2(stopped, "bash_manage lifecycle scenario hung");
            QVERIFY2(child.exitStatus() == QProcess::NormalExit, childOutput.constData());
            QVERIFY2(child.exitCode() == 0, childOutput.constData());
            return;
        }

        QSocToolShellBash  bash;
        QSocToolBashManage manage;
        QSignalSpy         finishedSpy(&bash, &QSocToolShellBash::backgroundProcessFinished);
        QVERIFY(finishedSpy.isValid());
        const std::string longCommand = "(sleep 8; kill -KILL 0) & exec sleep 30";
        const std::string stubbornCommand
            = "(trap '' TERM; sleep 8; kill -KILL 0) & trap '' TERM; printf ready; exec sleep 30";
        const QString startResult = bash.execute({{"command", longCommand}, {"background", true}});
        QVERIFY2(!startResult.startsWith("Error:"), qPrintable(startResult));
        QCOMPARE(QSocToolShellBash::activeProcessCount(), 1);
        const int processId = QSocToolShellBash::snapshotActive().constFirst().id;

        QString nestedResult;
        QTimer::singleShot(0, &manage, [&manage, &nestedResult, processId]() {
            nestedResult = manage.execute(
                {{"process_id", processId}, {"action", "wait"}, {"timeout", 1000}});
        });
        bool removed = false;
        QTimer::singleShot(10, &manage, [&removed, processId]() {
            removed = QSocToolShellBash::killActive(processId);
        });
        const QString result = manage.execute(
            {{"process_id", processId}, {"action", "wait"}, {"timeout", 1000}});

        QVERIFY(removed);
        QVERIFY2(result.startsWith("Process completed (exit code "), qPrintable(result));
        QCOMPARE(
            nestedResult, QString("Error: Another blocking shell call is active for this agent."));
        QCOMPARE(QSocToolShellBash::activeProcessCount(), 0);
        QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.size(), 1, 1000);

        const QString secondStartResult = bash.execute(
            {{"command", longCommand}, {"background", true}});
        QVERIFY2(!secondStartResult.startsWith("Error:"), qPrintable(secondStartResult));
        QCOMPARE(QSocToolShellBash::activeProcessCount(), 1);
        const int secondProcessId = QSocToolShellBash::snapshotActive().constFirst().id;

        QString terminateResult;
        QTimer::singleShot(0, &manage, [&manage, &terminateResult, secondProcessId]() {
            terminateResult = manage.execute(
                {{"process_id", secondProcessId}, {"action", "terminate"}});
        });
        QTimer::singleShot(10, &manage, [secondProcessId]() {
            QSocToolShellBash::killActive(secondProcessId);
        });
        const QString waitResult = manage.execute(
            {{"process_id", secondProcessId}, {"action", "wait"}, {"timeout", 1000}});

        QVERIFY2(waitResult.startsWith("Process completed (exit code "), qPrintable(waitResult));
        QCOMPARE(
            terminateResult,
            QString("Error: Another blocking shell call is active for this agent."));
        QCOMPARE(QSocToolShellBash::activeProcessCount(), 0);
        QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.size(), 2, 1000);

        const QString thirdStartResult = bash.execute(
            {{"command", longCommand}, {"background", true}});
        QVERIFY2(!thirdStartResult.startsWith("Error:"), qPrintable(thirdStartResult));
        QCOMPARE(QSocToolShellBash::activeProcessCount(), 1);
        const int thirdProcessId = QSocToolShellBash::snapshotActive().constFirst().id;

        const auto timeoutSchema = manage.getParametersSchema()["properties"]["timeout"];
        QVERIFY(!timeoutSchema.contains("minimum"));
        for (const int timeout : {0, -1}) {
            QTimer::singleShot(10, &manage, &QSocToolBashManage::abort);
            QCOMPARE(
                manage.execute(
                    {{"process_id", thirdProcessId}, {"action", "wait"}, {"timeout", timeout}}),
                QString("Wait aborted; process is still running."));
        }
        QString nestedTimeoutResult;
        QTimer::singleShot(0, &manage, [&manage, &nestedTimeoutResult, thirdProcessId]() {
            nestedTimeoutResult = manage.execute(
                {{"process_id", thirdProcessId}, {"action", "wait"}, {"timeout", 2000}});
        });
        QElapsedTimer timeoutElapsed;
        timeoutElapsed.start();
        const QString timeoutResult = manage.execute(
            {{"process_id", thirdProcessId}, {"action", "wait"}, {"timeout", 20}});
        QVERIFY2(
            timeoutResult.startsWith("Process still running after additional 20ms wait."),
            qPrintable(timeoutResult));
        QCOMPARE(
            nestedTimeoutResult,
            QString("Error: Another blocking shell call is active for this agent."));
        QVERIFY2(timeoutElapsed.elapsed() < 500, "nested wait delayed the outer deadline");
        QCOMPARE(QSocToolShellBash::activeProcessCount(), 1);

        QTimer::singleShot(10, &manage, &QSocToolBashManage::abort);
        const QString abortResult = manage.execute(
            {{"process_id", thirdProcessId}, {"action", "wait"}, {"timeout", 1000}});
        QCOMPARE(abortResult, QString("Wait aborted; process is still running."));
        const auto abortSnapshots = QSocToolShellBash::snapshotActive();
        QCOMPARE(abortSnapshots.size(), 1);
        QVERIFY(abortSnapshots.constFirst().isRunning);
        QVERIFY(QSocToolShellBash::killActive(thirdProcessId));
        QCOMPARE(QSocToolShellBash::activeProcessCount(), 0);
        QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.size(), 3, 1000);

        const QString fourthStartResult = bash.execute(
            {{"command", stubbornCommand}, {"background", true}});
        QVERIFY2(!fourthStartResult.startsWith("Error:"), qPrintable(fourthStartResult));
        QCOMPARE(QSocToolShellBash::activeProcessCount(), 1);
        const int fourthProcessId = QSocToolShellBash::snapshotActive().constFirst().id;
        QTRY_VERIFY_WITH_TIMEOUT(
            QSocToolShellBash::tailActive(fourthProcessId, 64).contains("ready"), 1000);

        QTimer::singleShot(10, &manage, &QSocToolBashManage::abort);
        const QString terminateAbortResult = manage.execute(
            {{"process_id", fourthProcessId}, {"action", "terminate"}});
        QCOMPARE(
            terminateAbortResult,
            QString("Terminate requested; wait aborted; process is still running."));
        const auto terminateSnapshots = QSocToolShellBash::snapshotActive();
        QCOMPARE(terminateSnapshots.size(), 1);
        QVERIFY(terminateSnapshots.constFirst().isRunning);
        QSocToolShellBash::killAllActive();
        QCOMPARE(QSocToolShellBash::activeProcessCount(), 0);
        QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.size(), 4, 1000);

        const QString fifthStartResult = bash.execute(
            {{"command", "exec true"}, {"background", true}});
        QVERIFY2(!fifthStartResult.startsWith("Error:"), qPrintable(fifthStartResult));
        QCOMPARE(QSocToolShellBash::activeProcessCount(), 1);
        const int fifthProcessId = QSocToolShellBash::snapshotActive().constFirst().id;
        QTRY_VERIFY_WITH_TIMEOUT(!QSocToolShellBash::snapshotActive().constFirst().isRunning, 1000);
        const QString finishedKillResult = manage.execute(
            {{"process_id", fifthProcessId}, {"action", "kill"}});
        QVERIFY2(
            finishedKillResult.startsWith("Process already finished (exit code 0):"),
            qPrintable(finishedKillResult));
        QCOMPARE(QSocToolShellBash::activeProcessCount(), 0);
        QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.size(), 5, 1000);

        const QString sixthStartResult = bash.execute(
            {{"command", longCommand}, {"background", true}});
        QVERIFY2(!sixthStartResult.startsWith("Error:"), qPrintable(sixthStartResult));
        QCOMPARE(QSocToolShellBash::activeProcessCount(), 1);
        const int sixthProcessId = QSocToolShellBash::snapshotActive().constFirst().id;

        auto                        *deletedWaitManage = new QSocToolBashManage;
        QPointer<QSocToolBashManage> deletedWaitGuard(deletedWaitManage);
        QTimer::singleShot(10, &bash, [deletedWaitManage]() { delete deletedWaitManage; });
        const QString deletedWaitResult = deletedWaitManage->execute(
            {{"process_id", sixthProcessId}, {"action", "wait"}, {"timeout", 1000}});
        QVERIFY(deletedWaitGuard.isNull());
        QCOMPARE(deletedWaitResult, QString("Wait aborted; process is still running."));
        const auto deletedWaitSnapshots = QSocToolShellBash::snapshotActive();
        QCOMPARE(deletedWaitSnapshots.size(), 1);
        QVERIFY(deletedWaitSnapshots.constFirst().isRunning);
        QVERIFY(QSocToolShellBash::killActive(sixthProcessId));
        QCOMPARE(QSocToolShellBash::activeProcessCount(), 0);
        QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.size(), 6, 1000);

        const QString seventhStartResult = bash.execute(
            {{"command", stubbornCommand}, {"background", true}});
        QVERIFY2(!seventhStartResult.startsWith("Error:"), qPrintable(seventhStartResult));
        QCOMPARE(QSocToolShellBash::activeProcessCount(), 1);
        const int seventhProcessId = QSocToolShellBash::snapshotActive().constFirst().id;
        QTRY_VERIFY_WITH_TIMEOUT(
            QSocToolShellBash::tailActive(seventhProcessId, 64).contains("ready"), 1000);

        auto                        *deletedTerminateManage = new QSocToolBashManage;
        QPointer<QSocToolBashManage> deletedTerminateGuard(deletedTerminateManage);
        QTimer::singleShot(10, &bash, [deletedTerminateManage]() { delete deletedTerminateManage; });
        const QString deletedTerminateResult = deletedTerminateManage->execute(
            {{"process_id", seventhProcessId}, {"action", "terminate"}});
        QVERIFY(deletedTerminateGuard.isNull());
        QCOMPARE(
            deletedTerminateResult,
            QString("Terminate requested; wait aborted; process is still running."));
        const auto deletedTerminateSnapshots = QSocToolShellBash::snapshotActive();
        QCOMPARE(deletedTerminateSnapshots.size(), 1);
        QVERIFY(deletedTerminateSnapshots.constFirst().isRunning);
        QVERIFY(QSocToolShellBash::killActive(seventhProcessId));
        QCOMPARE(QSocToolShellBash::activeProcessCount(), 0);
        QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.size(), 7, 1000);

        const std::string childIgnoresTerm
            = "(trap '' TERM; sleep 8; kill -KILL 0) & "
              "(trap '' TERM; exec sleep 30) & child=$!; "
              "printf 'ready child=%s\\n' \"$child\"; wait \"$child\"";
        const QString eighthStartResult = bash.execute(
            {{"command", childIgnoresTerm}, {"background", true}});
        QVERIFY2(!eighthStartResult.startsWith("Error:"), qPrintable(eighthStartResult));
        QCOMPARE(QSocToolShellBash::activeProcessCount(), 1);
        const int eighthProcessId = QSocToolShellBash::snapshotActive().constFirst().id;
        QTRY_VERIFY_WITH_TIMEOUT(
            QSocToolShellBash::tailActive(eighthProcessId, 64).contains("ready"), 1000);
        const QRegularExpression childPattern(QStringLiteral("child=(\\d+)"));
        const auto               childMatch = childPattern.match(
            QSocToolShellBash::tailActive(eighthProcessId, 128));
        QVERIFY(childMatch.hasMatch());
        const qint64 stubbornChildPid = childMatch.captured(1).toLongLong();
        QVERIFY(processExists(stubbornChildPid));

        bool graceProbeRan        = false;
        bool notificationWasEarly = false;
        QTimer::singleShot(100, &bash, [&]() {
            graceProbeRan        = true;
            notificationWasEarly = finishedSpy.size() != 7;
        });
        const QString forceKillResult = manage.execute(
            {{"process_id", eighthProcessId}, {"action", "terminate"}});
        QVERIFY(graceProbeRan);
        QVERIFY(!notificationWasEarly);
        QVERIFY2(
            forceKillResult.startsWith("Process force-killed after terminate timeout (exit code "),
            qPrintable(forceKillResult));
        QCOMPARE(QSocToolShellBash::activeProcessCount(), 0);
        QTRY_VERIFY_WITH_TIMEOUT(!processExists(stubbornChildPid), 1000);
        QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.size(), 8, 1000);

        const QString terminalLatchStartResult = bash.execute(
            {{"command", "(trap '' TERM; printf ready; exec sleep 1) & child=$!; wait \"$child\""},
             {"background", true}});
        QVERIFY2(!terminalLatchStartResult.startsWith("Error:"), qPrintable(terminalLatchStartResult));
        QCOMPARE(QSocToolShellBash::activeProcessCount(), 1);
        const int terminalLatchProcessId = QSocToolShellBash::snapshotActive().constFirst().id;
        QTRY_VERIFY_WITH_TIMEOUT(
            QSocToolShellBash::tailActive(terminalLatchProcessId, 64).contains("ready"), 1000);

        QTimer::singleShot(20, &manage, &QSocToolBashManage::abort);
        const QString terminalLatchAbortResult = manage.execute(
            {{"process_id", terminalLatchProcessId}, {"action", "terminate"}});
        QCOMPARE(
            terminalLatchAbortResult,
            QString("Terminate requested; wait aborted; process is still running."));
        QCOMPARE(finishedSpy.size(), 8);
        QCOMPARE(QSocToolShellBash::activeProcessCount(), 1);
        QTRY_VERIFY_WITH_TIMEOUT(
            manage.execute({{"process_id", terminalLatchProcessId}, {"action", "output"}})
                .contains("(FINISHED)"),
            2000);
        QTest::qWait(100);
        QVERIFY(manage.execute({{"process_id", terminalLatchProcessId}, {"action", "output"}})
                    .contains("(FINISHED)"));
        QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.size(), 9, 1000);
        const QString terminalLatchStatus = manage.execute(
            {{"process_id", terminalLatchProcessId}, {"action", "status"}});
        QVERIFY2(terminalLatchStatus.contains("Status: FINISHED"), qPrintable(terminalLatchStatus));
        QCOMPARE(QSocToolShellBash::activeProcessCount(), 0);

        const QString tenthStartResult = bash.execute(
            {{"command", longCommand}, {"background", true}});
        QVERIFY2(!tenthStartResult.startsWith("Error:"), qPrintable(tenthStartResult));
        QCOMPARE(QSocToolShellBash::activeProcessCount(), 1);
        const int     tenthProcessId = QSocToolShellBash::snapshotActive().constFirst().id;
        const QString killResult     = manage.execute(
            {{"process_id", tenthProcessId}, {"action", "kill"}});
        QVERIFY2(killResult.startsWith("Process killed (exit code "), qPrintable(killResult));
        QCOMPARE(QSocToolShellBash::activeProcessCount(), 0);
        QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.size(), 10, 1000);
#endif
    }

    void scopedAbort_matchesForegroundOwner()
    {
#ifdef Q_OS_WIN
        QSKIP("The bash tool is unavailable on Windows");
#else
        QSocToolRegistry  registry;
        QSocToolShellBash bash(&registry);
        QObject           ownerA;
        QObject           ownerB;
        registry.registerTool(&bash);

        bool timedOut = false;
        QTimer::singleShot(20, &registry, [&]() { registry.abortCalls(&ownerB); });
        QTimer::singleShot(120, &registry, [&]() { registry.abortCalls(&ownerA); });
        QTimer::singleShot(1000, &registry, [&]() {
            timedOut = true;
            registry.abortAll();
        });

        QElapsedTimer elapsed;
        elapsed.start();
        const QString result = registry.executeTool(
            QStringLiteral("bash"),
            {{"command", "sleep 5"}, {"working_directory", QDir::tempPath().toStdString()}},
            &ownerA);

        QVERIFY(!timedOut);
        QVERIFY2(elapsed.elapsed() >= 80, "wrong owner cancelled the foreground command");
        QVERIFY2(elapsed.elapsed() < 1000, "matching owner did not cancel the foreground command");
        QCOMPARE(result, QStringLiteral("Command aborted."));
#endif
    }

    void blockingShellCalls_areOwnerScoped()
    {
#ifdef Q_OS_WIN
        QSKIP("The bash tool is unavailable on Windows");
#else
        QSocToolRegistry   registry;
        QSocToolShellBash  bash;
        QSocToolBashManage manage;
        QObject            ownerA;
        QObject            ownerB;
        registry.registerTool(&bash);
        registry.registerTool(&manage);

        const json background = {{"command", "exec sleep 5"}, {"background", true}};
        const QString firstStart = registry.executeTool(QStringLiteral("bash"), background, &ownerA);
        QVERIFY2(firstStart.startsWith("Started in background."), qPrintable(firstStart));
        const int     firstProcessId = QSocToolShellBash::snapshotActive().constLast().id;
        const QString secondStart
            = registry.executeTool(QStringLiteral("bash"), background, &ownerA);
        QVERIFY2(secondStart.startsWith("Started in background."), qPrintable(secondStart));
        const int secondProcessId = QSocToolShellBash::snapshotActive().constLast().id;

        QString sameOwnerWait;
        QString otherOwnerWait;
        QTimer::singleShot(0, &registry, [&]() {
            sameOwnerWait = registry.executeTool(
                QStringLiteral("bash_manage"),
                {{"process_id", secondProcessId}, {"action", "wait"}, {"timeout", 20}},
                &ownerA);
            otherOwnerWait = registry.executeTool(
                QStringLiteral("bash_manage"),
                {{"process_id", secondProcessId}, {"action", "wait"}, {"timeout", 20}},
                &ownerB);
        });
        const QString outerWait = registry.executeTool(
            QStringLiteral("bash_manage"),
            {{"process_id", firstProcessId}, {"action", "wait"}, {"timeout", 80}},
            &ownerA);

        QCOMPARE(
            sameOwnerWait, QString("Error: Another blocking shell call is active for this agent."));
        QVERIFY2(
            otherOwnerWait.startsWith("Process still running after additional 20ms wait."),
            qPrintable(otherOwnerWait));
        QVERIFY2(
            outerWait.startsWith("Process still running after additional 80ms wait."),
            qPrintable(outerWait));

        QString sameOwnerBash;
        QString sameOwnerManage;
        QString otherOwnerBash;
        QString otherOwnerManage;
        QTimer::singleShot(0, &registry, [&]() {
            sameOwnerBash = registry.executeTool(
                QStringLiteral("bash"), {{"command", "printf blocked"}}, &ownerA);
            sameOwnerManage = registry.executeTool(
                QStringLiteral("bash_manage"),
                {{"process_id", firstProcessId}, {"action", "wait"}, {"timeout", 20}},
                &ownerA);
            otherOwnerBash
                = registry
                      .executeTool(QStringLiteral("bash"), {{"command", "printf nested"}}, &ownerB);
            otherOwnerManage = registry.executeTool(
                QStringLiteral("bash_manage"),
                {{"process_id", firstProcessId}, {"action", "wait"}, {"timeout", 20}},
                &ownerB);
        });
        const QString outerBash = registry.executeTool(
            QStringLiteral("bash"), {{"command", "sleep 0.15; printf outer"}}, &ownerA);

        QCOMPARE(
            sameOwnerBash,
            QString(
                "Error: Another blocking shell call is active for this agent. Use "
                "background=true for concurrent commands."));
        QCOMPARE(
            sameOwnerManage,
            QString("Error: Another blocking shell call is active for this agent."));
        QCOMPARE(otherOwnerBash, QString("status: ok\nexit_code: 0\nnested\n"));
        QVERIFY2(
            otherOwnerManage.startsWith("Process still running after additional 20ms wait."),
            qPrintable(otherOwnerManage));
        QCOMPARE(outerBash, QString("status: ok\nexit_code: 0\nouter\n"));
        QCOMPARE(QSocToolShellBash::activeProcessCount(), 2);
        QSocToolShellBash::killAllActive();
        QCOMPARE(QSocToolShellBash::activeProcessCount(), 0);
#endif
    }

    void blockingShellCalls_shareRegistryFallback()
    {
#ifdef Q_OS_WIN
        QSKIP("The bash tool is unavailable on Windows");
#else
        QSocToolRegistry   registry;
        QSocToolShellBash  bash;
        QSocToolBashManage manage;
        registry.registerTool(&bash);
        registry.registerTool(&manage);

        const QString started = registry.executeTool(
            QStringLiteral("bash"), {{"command", "exec sleep 5"}, {"background", true}});
        QVERIFY2(started.startsWith("Started in background."), qPrintable(started));
        const int processId = QSocToolShellBash::snapshotActive().constLast().id;

        QString nested;
        QTimer::singleShot(0, &registry, [&]() {
            nested = registry.executeTool(
                QStringLiteral("bash_manage"),
                {{"process_id", processId}, {"action", "wait"}, {"timeout", 20}});
        });
        const QString outer
            = registry.executeTool(QStringLiteral("bash"), {{"command", "sleep 0.08; printf outer"}});

        QCOMPARE(nested, QString("Error: Another blocking shell call is active for this agent."));
        QCOMPARE(outer, QString("status: ok\nexit_code: 0\nouter\n"));
        const QString after = registry.executeTool(
            QStringLiteral("bash_manage"),
            {{"process_id", processId}, {"action", "wait"}, {"timeout", 20}});
        QVERIFY2(
            after.startsWith("Process still running after additional 20ms wait."),
            qPrintable(after));
        QSocToolShellBash::killAllActive();
#endif
    }

    void blockingShellCalls_shareProcessAcrossOwners()
    {
#ifdef Q_OS_WIN
        QSKIP("The bash tool is unavailable on Windows");
#else
        QSocToolRegistry   registry;
        QSocToolShellBash  bash;
        QSocToolBashManage manage;
        QObject            ownerA;
        QObject            ownerB;
        registry.registerTool(&bash);
        registry.registerTool(&manage);

        QTemporaryDir scratch;
        QVERIFY(scratch.isValid());
        const QString releasePath = scratch.filePath(QStringLiteral("release"));
        const QString command     = QStringLiteral(
                                        "printf shared; while [ ! -e '%1' ]; do sleep 0.01; done")
                                        .arg(releasePath);
        const QString started     = registry.executeTool(
            QStringLiteral("bash"),
            {{"command", command.toStdString()}, {"background", true}},
            &ownerA);
        QVERIFY2(started.startsWith("Started in background."), qPrintable(started));
        const int processId = QSocToolShellBash::snapshotActive().constLast().id;

        bool    releaseCreated = false;
        QString nested;
        QTimer::singleShot(0, &registry, [&]() {
            QTimer::singleShot(20, &registry, [&]() {
                QFile release(releasePath);
                releaseCreated = release.open(QIODevice::WriteOnly);
            });
            nested = registry.executeTool(
                QStringLiteral("bash_manage"),
                {{"process_id", processId}, {"action", "wait"}, {"timeout", 1000}},
                &ownerB);
        });
        const QString outer = registry.executeTool(
            QStringLiteral("bash_manage"),
            {{"process_id", processId}, {"action", "wait"}, {"timeout", 1000}},
            &ownerA);

        QVERIFY(releaseCreated);
        QVERIFY2(nested.startsWith("Process completed (exit code 0):"), qPrintable(nested));
        QVERIFY2(outer.startsWith("Process completed (exit code 0):"), qPrintable(outer));
        QVERIFY(nested.contains(QStringLiteral("shared")));
        QVERIFY(outer.contains(QStringLiteral("shared")));
        QCOMPARE(QSocToolShellBash::activeProcessCount(), 0);
#endif
    }

    void blockingShellCalls_ignoreDestroyedOwnerAddress()
    {
#ifdef Q_OS_WIN
        QSKIP("The bash tool is unavailable on Windows");
#else
        QSocToolRegistry  registry;
        QSocToolShellBash bash;
        registry.registerTool(&bash);

        std::optional<QObject> owner;
        owner.emplace();
        QObject *const originalAddress = &owner.value();
        QString        nested;
        QTimer::singleShot(0, &registry, [&]() {
            owner.reset();
            owner.emplace();
            QCOMPARE(&owner.value(), originalAddress);
            nested = registry.executeTool(
                QStringLiteral("bash"), {{"command", "printf replacement"}}, &owner.value());
        });
        const QString outer = registry.executeTool(
            QStringLiteral("bash"), {{"command", "sleep 0.08; printf outer"}}, originalAddress);

        QCOMPARE(nested, QString("status: ok\nexit_code: 0\nreplacement\n"));
        QCOMPARE(outer, QString("status: ok\nexit_code: 0\nouter\n"));
#endif
    }

    void foregroundWaits_areSafeAndIsolated()
    {
#ifdef Q_OS_WIN
        QSKIP("The bash tool is unavailable on Windows");
#else
        if (!qEnvironmentVariableIsSet("QSOC_TEST_SHELL_FOREGROUND_CHILD")) {
            QTemporaryDir scratch;
            QVERIFY(scratch.isValid());

            IsolatedTestProcess child;
            auto                environment = QProcessEnvironment::systemEnvironment();
            environment
                .insert(QStringLiteral("QSOC_TEST_SHELL_FOREGROUND_CHILD"), QStringLiteral("1"));
            environment.insert(QStringLiteral("TMPDIR"), scratch.path());
            child.setProcessEnvironment(environment);
            prepareIsolatedTestProcess(&child);
            child.start(
                QCoreApplication::applicationFilePath(),
                {QStringLiteral("foregroundWaits_areSafeAndIsolated")});
            QVERIFY(child.waitForStarted(5000));
            const qint64 childPid  = child.processId();
            const bool   stopped   = child.waitForFinished(12000);
            const bool   cleanExit = stopped && child.exitStatus() == QProcess::NormalExit
                                     && child.exitCode() == 0;
            if (!cleanExit && childPid > 0) {
                ::kill(-static_cast<pid_t>(childPid), SIGKILL);
            }
            if (!stopped) {
                child.waitForFinished(1000);
            }
            const QByteArray childOutput = child.readAllStandardOutput()
                                           + child.readAllStandardError();
            QVERIFY2(stopped, "foreground bash lifecycle scenario hung");
            QVERIFY2(child.exitStatus() == QProcess::NormalExit, childOutput.constData());
            QVERIFY2(child.exitCode() == 0, childOutput.constData());
            return;
        }

        const QString workDir      = QDir::tempPath();
        const QString nestedMarker = QDir(workDir).filePath(QStringLiteral("nested-marker"));
        QFile::remove(nestedMarker);

        QSocToolShellBash bash;
        QSocToolShellBash other;
        const std::string longCommand = "(sleep 8; kill -KILL 0) & exec sleep 30";

        QString sameInstanceResult;
        QString nestedResult;
        QString nestedBackgroundResult;
        QTimer::singleShot(0, &bash, [&]() {
            sameInstanceResult = bash.execute(
                {{"command", "touch same-instance-marker"},
                 {"working_directory", workDir.toStdString()}});
        });
        QTimer::singleShot(0, &other, [&]() {
            nestedResult = other.execute(
                {{"command", "touch nested-marker"}, {"working_directory", workDir.toStdString()}});
            nestedBackgroundResult = other.execute(
                {{"command", longCommand},
                 {"working_directory", workDir.toStdString()},
                 {"background", true}});
        });
        QElapsedTimer elapsed;
        elapsed.start();
        const QString timeoutResult = bash.execute(
            {{"command", longCommand},
             {"working_directory", workDir.toStdString()},
             {"timeout", 20}});
        QVERIFY2(timeoutResult.contains("timed out after 20ms"), qPrintable(timeoutResult));
        QCOMPARE(
            sameInstanceResult,
            QString(
                "Error: Another blocking shell call is active for this agent. Use "
                "background=true for concurrent commands."));
        QCOMPARE(nestedResult, QString("status: ok\nexit_code: 0\n(no output)\n"));
        QVERIFY2(
            nestedBackgroundResult.startsWith("Started in background."),
            qPrintable(nestedBackgroundResult));
        QVERIFY2(elapsed.elapsed() < 500, "nested foreground command delayed the outer deadline");
        QVERIFY(QFileInfo::exists(nestedMarker));
        QCOMPARE(QSocToolShellBash::activeProcessCount(), 2);
        QSocToolShellBash::killAllActive();
        QCOMPARE(QSocToolShellBash::activeProcessCount(), 0);

        const QString descendantFile = QDir(workDir).filePath(QStringLiteral("descendant.pid"));
        QFile::remove(descendantFile);
        qint64     descendantPid     = -1;
        const auto cleanupDescendant = qScopeGuard([&descendantPid]() {
            if (processExists(descendantPid)) {
                ::kill(static_cast<pid_t>(descendantPid), SIGKILL);
            }
        });
        QTimer     abortWhenReady;
        abortWhenReady.setInterval(5);
        QObject::connect(&abortWhenReady, &QTimer::timeout, &bash, [&]() {
            if (QFileInfo::exists(descendantFile)) {
                abortWhenReady.stop();
                bash.abort();
            }
        });
        abortWhenReady.start();
        const QString abortResult = bash.execute(
            {{"command",
              "(sleep 8; kill -KILL 0) & sleep 30 & "
              "printf '%s' $! > descendant.pid; wait"},
             {"working_directory", workDir.toStdString()},
             {"timeout", 1000}});
        abortWhenReady.stop();
        QCOMPARE(abortResult, QString("Command aborted."));
        QFile pidFile(descendantFile);
        QVERIFY(pidFile.open(QIODevice::ReadOnly | QIODevice::Text));
        descendantPid = QString::fromLatin1(pidFile.readAll()).trimmed().toLongLong();
        pidFile.close();
        QVERIFY(descendantPid > 0);
        QTRY_VERIFY_WITH_TIMEOUT(!processExists(descendantPid), 1000);
        descendantPid = -1;
        QCOMPARE(QSocToolShellBash::activeProcessCount(), 0);

        QCOMPARE(
            bash.execute(
                {{"command", "printf ready"}, {"working_directory", workDir.toStdString()}}),
            QString("status: ok\nexit_code: 0\nready\n"));

        const QString selfBackgroundedFile = QDir(workDir).filePath(
            QStringLiteral("self-backgrounded.pid"));
        QFile::remove(selfBackgroundedFile);
        qint64     selfBackgroundedPid     = -1;
        const auto cleanupSelfBackgrounded = qScopeGuard([&selfBackgroundedPid]() {
            if (processExists(selfBackgroundedPid)) {
                ::kill(static_cast<pid_t>(selfBackgroundedPid), SIGKILL);
            }
        });
        QCOMPARE(
            bash.execute(
                {{"command", "sleep 2 & printf '%s' $! > self-backgrounded.pid"},
                 {"working_directory", workDir.toStdString()}}),
            QString("status: ok\nexit_code: 0\n(no output)\n"));
        QFile selfBackgroundedPidFile(selfBackgroundedFile);
        QVERIFY(selfBackgroundedPidFile.open(QIODevice::ReadOnly | QIODevice::Text));
        selfBackgroundedPid
            = QString::fromLatin1(selfBackgroundedPidFile.readAll()).trimmed().toLongLong();
        selfBackgroundedPidFile.close();
        QVERIFY(processExists(selfBackgroundedPid));
        ::kill(static_cast<pid_t>(selfBackgroundedPid), SIGKILL);
        QTRY_VERIFY_WITH_TIMEOUT(!processExists(selfBackgroundedPid), 1000);
        selfBackgroundedPid = -1;

        auto                       *deleted = new QSocToolShellBash;
        QPointer<QSocToolShellBash> deletedGuard(deleted);
        QTimer::singleShot(10, QCoreApplication::instance(), [deleted]() { delete deleted; });
        QCOMPARE(
            deleted->execute(
                {{"command", longCommand},
                 {"working_directory", workDir.toStdString()},
                 {"timeout", 1000}}),
            QString("Command aborted."));
        QVERIFY(deletedGuard.isNull());
        QCOMPARE(QSocToolShellBash::activeProcessCount(), 0);
        QCOMPARE(
            other.execute(
                {{"command", "printf after-delete"}, {"working_directory", workDir.toStdString()}}),
            QString("status: ok\nexit_code: 0\nafter-delete\n"));

        auto         *ownerA      = new QSocToolShellBash;
        auto         *ownerB      = new QSocToolShellBash;
        const QString backgroundA = ownerA->execute(
            {{"command", longCommand},
             {"working_directory", workDir.toStdString()},
             {"background", true}});
        const QString backgroundB = ownerB->execute(
            {{"command", longCommand},
             {"working_directory", workDir.toStdString()},
             {"background", true}});
        QVERIFY2(backgroundA.startsWith("Started in background."), qPrintable(backgroundA));
        QVERIFY2(backgroundB.startsWith("Started in background."), qPrintable(backgroundB));
        QCOMPARE(QSocToolShellBash::activeProcessCount(), 2);

        const int idA = backgroundProcessId(backgroundA);
        const int idB = backgroundProcessId(backgroundB);
        QVERIFY(idA > 0);
        QVERIFY(idB > 0);
        QVERIFY(idA != idB);

        /* Deleting an owner drops its entry and leaves the other owner's
           alone. Stopping a tree costs a watchdog tick at worst, and the
           command self-destructs after 8 s, so identity is the stable
           property here and liveness is not. */
        delete ownerA;
        QTRY_COMPARE_WITH_TIMEOUT(backgroundIds(), QList<int>{idB}, 5000);
        delete ownerB;
        QTRY_COMPARE_WITH_TIMEOUT(QSocToolShellBash::activeProcessCount(), 0, 5000);
#endif
    }

    void shellArgumentsHandleUnsignedOverflowAndStrictWaitTimeout()
    {
        const quint64 highBit = quint64{1} << 63;
        const quint64 maxU64  = std::numeric_limits<quint64>::max();
        const qint64  overInt = static_cast<qint64>(std::numeric_limits<int>::max()) + 1;

        QCOMPARE(QSocShellCommand::timeoutArgument({{"timeout", highBit}}, 60000), 60000);
        QCOMPARE(QSocShellCommand::timeoutArgument({{"timeout", maxU64}}, 60000), 60000);
        QCOMPARE(QSocShellCommand::timeoutArgument({{"timeout", overInt}}, 60000), 60000);
        QCOMPARE(QSocShellCommand::timeoutArgument({{"timeout", 0}}, 60000), 60000);
        QCOMPARE(QSocShellCommand::timeoutArgument({{"timeout", -5}}, 60000), 60000);
        QCOMPARE(QSocShellCommand::timeoutArgument({{"timeout_ms", 1234}}, 60000), 1234);

        QCOMPARE(QSocShellCommand::maxLinesArgument({{"max_lines", highBit}}, 200), 200);
        QCOMPARE(QSocShellCommand::maxLinesArgument({{"max_lines", maxU64}}, 200), 200);
        QCOMPARE(QSocShellCommand::maxLinesArgument({{"max_lines", 50}}, 200), 50);

        QCOMPARE(QSocShellCommand::maxOutputArgument({{"max_output", highBit}}, 1024), qint64(1024));
        QCOMPARE(QSocShellCommand::maxOutputArgument({{"max_output", maxU64}}, 1024), qint64(1024));
        QCOMPARE(QSocShellCommand::maxOutputArgument({{"max_output", 0}}, 1024), qint64(1024));
        QCOMPARE(QSocShellCommand::maxOutputArgument({{"max_output", -1}}, 1024), qint64(1024));
        QCOMPARE(QSocShellCommand::maxOutputArgument({{"max_output", 4096}}, 1024), qint64(4096));

        int     waitMs = 0;
        QString error;
        QVERIFY(QSocShellCommand::parseWaitTimeout(json::object(), &waitMs, &error));
        QCOMPARE(waitMs, QSocShellCommand::kDefaultTimeoutMs);
        QVERIFY(QSocShellCommand::parseWaitTimeout({{"timeout", 0}}, &waitMs, &error));
        QCOMPARE(waitMs, QSocShellCommand::kDefaultTimeoutMs);
        QVERIFY(QSocShellCommand::parseWaitTimeout({{"timeout", -10}}, &waitMs, &error));
        QCOMPARE(waitMs, QSocShellCommand::kDefaultTimeoutMs);
        QVERIFY(QSocShellCommand::parseWaitTimeout({{"timeout", 2500}}, &waitMs, &error));
        QCOMPARE(waitMs, 2500);

        QVERIFY(!QSocShellCommand::parseWaitTimeout({{"timeout", "abc"}}, &waitMs, &error));
        QCOMPARE(error, QStringLiteral("Error: timeout must be an integer"));
        QVERIFY(!QSocShellCommand::parseWaitTimeout({{"timeout", true}}, &waitMs, &error));
        QCOMPARE(error, QStringLiteral("Error: timeout must be an integer"));
        QVERIFY(!QSocShellCommand::parseWaitTimeout({{"timeout", overInt}}, &waitMs, &error));
        QCOMPARE(error, QStringLiteral("Error: timeout exceeds the supported range"));
        QVERIFY(!QSocShellCommand::parseWaitTimeout({{"timeout", maxU64}}, &waitMs, &error));
        QCOMPARE(error, QStringLiteral("Error: timeout exceeds the supported range"));
    }
};

} /* namespace */

QSOC_TEST_MAIN(Test)
#include "test_qsocagenttoolshell.moc"
