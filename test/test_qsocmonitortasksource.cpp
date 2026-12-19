// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

#include "agent/qsoctaskeventqueue.h"
#include "agent/tool/qsoctoolmonitor.h"
#include "qsoc_test.h"

#include <QFile>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#ifdef Q_OS_UNIX
#include <cerrno>
#include <signal.h>
#endif

namespace {

QStringList eventKinds(const QSignalSpy &spy)
{
    QStringList out;
    for (const auto &args : spy) {
        const auto event = args.at(0).value<QSocTaskEvent>();
        out.append(event.kind + QLatin1Char(':') + event.content);
    }
    return out;
}

} /* namespace */

class Test : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase()
    {
#ifdef Q_OS_WIN
        QSKIP("requires a POSIX shell (/bin/bash); not supported on Windows");
#endif
    }

    void localMonitorEmitsLineEventsAndCompletion()
    {
        QSocTaskEventQueue    queue;
        QSocMonitorTaskSource source(nullptr, &queue, nullptr);
        QSignalSpy            spy(&queue, &QSocTaskEventQueue::taskEventQueued);

        const auto started = source.startLocal(
            QStringLiteral("printf 'a\\nb\\n'"), QStringLiteral("two lines"), 0, false);
        QVERIFY2(started.ok, qPrintable(started.error));

        QTRY_VERIFY_WITH_TIMEOUT(spy.size() >= 4, 3000);
        const QStringList kinds = eventKinds(spy);
        QVERIFY(kinds.contains(QStringLiteral("task_started:two lines")));
        QVERIFY(kinds.contains(QStringLiteral("monitor_line:a")));
        QVERIFY(kinds.contains(QStringLiteral("monitor_line:b")));
        QVERIFY(
            kinds.join(QLatin1Char('\n')).contains(QStringLiteral("task_notification:completed")));
        QVERIFY(source.tailFor(started.taskId, 1024).contains(QStringLiteral("a\nb")));
    }

    void localMonitorFlushesPartialLineOnExit()
    {
        QSocTaskEventQueue    queue;
        QSocMonitorTaskSource source(nullptr, &queue, nullptr);
        QSignalSpy            spy(&queue, &QSocTaskEventQueue::taskEventQueued);

        const auto started = source.startLocal(
            QStringLiteral("printf partial"), QStringLiteral("partial"), 0, false);
        QVERIFY2(started.ok, qPrintable(started.error));

        QTRY_VERIFY_WITH_TIMEOUT(
            eventKinds(spy).contains(QStringLiteral("monitor_line:partial")), 3000);
    }

    void monitorStopEmitsStoppedNotification()
    {
        QSocTaskEventQueue    queue;
        QSocMonitorTaskSource source(nullptr, &queue, nullptr);
        QSignalSpy            spy(&queue, &QSocTaskEventQueue::taskEventQueued);

        const auto started = source.startLocal(
            QStringLiteral("while true; do sleep 1; done"), QStringLiteral("long"), 0, true);
        QVERIFY2(started.ok, qPrintable(started.error));
        QVERIFY(source.stop(started.taskId));

        const auto rows = source.listTasks();
        QCOMPARE(rows.size(), 1);
        QCOMPARE(rows.first().status, QSocTask::Status::Completed);
        QVERIFY(!rows.first().canKill);

        QTRY_VERIFY_WITH_TIMEOUT(
            eventKinds(spy)
                .join(QLatin1Char('\n'))
                .contains(QStringLiteral("task_notification:stopped")),
            3000);
    }

    void monitorStopKillsEntireProcessGroup()
    {
#ifndef Q_OS_UNIX
        QSKIP("POSIX process groups only");
#else
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const QString pidFile = directory.filePath(QStringLiteral("child.pid"));

        QSocTaskEventQueue    queue;
        QSocMonitorTaskSource source(nullptr, &queue, nullptr);
        const auto            started = source.startLocal(
            QStringLiteral("sleep 30 & echo $! > '%1'; wait").arg(pidFile),
            QStringLiteral("group"),
            0,
            true);
        QVERIFY2(started.ok, qPrintable(started.error));

        QFile marker(pidFile);
        QTRY_VERIFY_WITH_TIMEOUT(marker.exists() && marker.size() > 0, 3000);
        QVERIFY(marker.open(QIODevice::ReadOnly));
        const qint64 childPid = marker.readAll().trimmed().toLongLong();
        QVERIFY(childPid > 1);
        const auto pidAlive = [](qint64 pid) {
            errno = 0;
            return ::kill(static_cast<pid_t>(pid), 0) == 0 || errno == EPERM;
        };
        const auto cleanup = qScopeGuard([childPid, &pidAlive]() {
            if (pidAlive(childPid)) {
                ::kill(static_cast<pid_t>(childPid), SIGKILL);
            }
        });
        QVERIFY(pidAlive(childPid));
        QVERIFY(source.stop(started.taskId));
        QTRY_VERIFY_WITH_TIMEOUT(!pidAlive(childPid), 2000);
#endif
    }
};

QSOC_TEST_MAIN(Test)
#include "test_qsocmonitortasksource.moc"
