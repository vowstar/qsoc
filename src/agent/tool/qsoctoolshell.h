// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2025 Huang Rui <vowstar@gmail.com>

#ifndef QSOCTOOLSHELL_H
#define QSOCTOOLSHELL_H

#include "agent/qsoctool.h"
#include "common/qsocboundedcapture.h"
#include "common/qsocprojectmanager.h"

#include <functional>
#include <memory>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QMap>
#include <QPointer>
#include <QProcess>
#include <QSet>
#include <QTimer>

class QSocToolShellBash;

/**
 * @brief Capture file of one bash process, read into a bounded head and tail.
 */
struct QSocBashOutput
{
    QString            path;
    qint64             offset = 0; /* bytes of path already in capture */
    QSocBoundedCapture capture;

    /**
     * @brief Move new bytes of path into capture.
     * @details Each raw chunk also goes to @p sink. Once offset passes
     *          @p releaseAfter (negative: never), the consumed part of the
     *          file is released where the filesystem supports it, so disk
     *          use stays bounded while the process keeps writing.
     */
    void drain(const std::function<void(const QByteArray &)> &sink = {}, qint64 releaseAfter = -1);
    QString text();
    QString lastLines(int count);
};

/**
 * @brief Info for a background bash process that timed out but is still running
 */
struct QSocBashProcessInfo
{
    enum class GroupStopState {
        NotRequested,
        Requested,
        Stopped,
    };

    QProcess                       *process = nullptr;
    QPointer<QSocToolShellBash>     owner;
    QPointer<QObject>               scope; /* the caller that started it */
    std::shared_ptr<QSocBashOutput> output;
    QString                         command;
    qint64                          processGroupId  = 0;
    GroupStopState                  groupStopState  = GroupStopState::NotRequested;
    bool                            groupPollActive = false;
    qint64                          startTime       = 0;
    qint64                          maxOutputBytes  = 0; /* 0 means "use default cap" */
    /* Watchdog state. lastKnownSize/lastSizeChangeAt feed both the
     * output-size kill rule and the no-progress stuck detector. */
    qint64  lastKnownSize    = -1;
    qint64  lastSizeChangeAt = 0;
    int     quietChecks      = 0;
    QString killReason;  /* set by watchdog when it kills the process */
    QString stuckReason; /* set when stuck detector first matches */
    /* Cleanup waits until the blocking bash_manage call returns. */
    int  activeWaiters  = 0;
    bool removeWhenIdle = false;
};

class QSocToolBashManage;

/**
 * @brief Tool to execute shell commands
 */
class QSocToolShellBash : public QSocTool
{
    Q_OBJECT

public:
    explicit QSocToolShellBash(
        QObject *parent = nullptr, QSocProjectManager *projectManager = nullptr);
    ~QSocToolShellBash() override;

    QString getName() const override;
    QString getDescription() const override;
    json    getParametersSchema() const override;
    QString execute(const json &arguments) override;
    void    abort() override;

    void setProjectManager(QSocProjectManager *projectManager);
    void setWorkingDirectoryProvider(std::function<QString()> provider)
    {
        workingDirectoryProvider = std::move(provider);
    }

    /**
     * @brief Stop background processes tracked by bash_manage.
     * @details Force-stops tracked QProcess objects and removes confirmed
     *          stopped entries. A process that does not stop remains tracked;
     *          entries observed by bash_manage remain valid until their active
     *          wait unwinds.
     */
    static void killAllActive();
    /** @brief Signal all foreground and background shell trees before immediate exit. */
    static void killAllForExit();
    void        killOwned() { killTracked(this); }
    bool        ownsProcess(int processId) const;

    /**
     * @brief Match a tail of bash output against common interactive prompts.
     * @details Public so a unit test can pin the regex without driving a
     *          real QProcess through a 45s no-progress window. Returns the
     *          matched prompt fragment (e.g. "(y/n)") or an empty string.
     */
    static QString detectInteractivePrompt(const QString &tail);

    /**
     * @brief Snapshot of active background process info, sorted by id.
     * @details The task overlay reads this to render rows; consumers
     *          should not retain QProcess pointers because they belong
     *          to bashTool's static map and may be deleted on exit.
     *          Returns a list of {id, command, startedAtMs, outputPath,
     *          isStuck} tuples: a minimal projection so callers do not
     *          accidentally pin internal state.
     */
    struct BackgroundSnapshot
    {
        int               id;
        QString           command;
        qint64            startedAtMs;
        QString           outputPath;
        bool              isStuck;
        bool              isRunning;
        int               exitCode;
        bool              crashed;
        bool              stopRequested;
        QPointer<QObject> scope;
    };
    static QList<BackgroundSnapshot> snapshotActive(const QSocToolShellBash *owner = nullptr);
    static int                       activeProcessCount();
    static bool                      killActive(int processId);
    static QString                   tailActive(int processId, int maxBytes);

signals:
    /**
     * @brief Fired when a backgrounded bash process exits.
     * @details Either explicit `background: true` or timeout-handoff. The
     *          REPL uses this to surface a dim notification line; the
     *          process and its output stay in activeProcesses for the
     *          agent to inspect via bash_manage.
     */
    void backgroundProcessFinished(int processId, int exitCode, const QString &command);

    /**
     * @brief Fired once when a background process appears stuck.
     * @details "Stuck" means the capture file size has not grown for the
     *          stuck-window AND the tail of the file looks like an
     *          interactive prompt (y/n, password, "press enter").
     */
    void processStuckDetected(int processId, const QString &reason, const QString &tailHint);
    void processProgressResumed(int processId);

private:
    std::function<QString()> workingDirectoryProvider;
    struct ForegroundWaitContext
    {
        QPointer<QProcess> process;
        QEventLoop        *loop           = nullptr;
        qint64             processGroupId = 0;
        bool               aborted        = false;
        bool               stopRequested  = false;
    };

    static void cancelForegroundWait(ForegroundWaitContext *wait);

    QSocProjectManager           *projectManager = nullptr;
    QSet<ForegroundWaitContext *> foregroundWaits_;

    static QMap<int, QSocBashProcessInfo> activeProcesses;
    static QSet<QSocToolShellBash *>      liveInstances_;
    static int                            nextProcessId;
    static void                           killTracked(const QSocToolShellBash *owner);
    static void markTrackedStopped(int processId, const QPointer<QProcess> &expectedProcess);
    static void requestTrackedStop(int processId);
    static void pollTrackedStop(int processId, const QPointer<QProcess> &expectedProcess);
    void        notifyBackgroundFinished(int processId, int exitCode, const QString &command);

    QTimer       *watchdogTimer_ = nullptr;
    QElapsedTimer watchdogClock_;

    friend class QSocToolBashManage;

private slots:
    void tickWatchdog(qint64 now);
};

/**
 * @brief Tool to manage timed-out bash processes
 */
class QSocToolBashManage : public QSocTool
{
    Q_OBJECT

public:
    explicit QSocToolBashManage(QObject *parent = nullptr);
    ~QSocToolBashManage() override;
    void setOwner(QSocToolShellBash *owner)
    {
        owner_      = owner;
        ownerBound_ = true;
    }

    QString getName() const override;
    QString getDescription() const override;
    json    getParametersSchema() const override;
    QString execute(const json &arguments) override;
    void    abort() override;

private:
    struct WaitContext
    {
        QEventLoop *loop    = nullptr;
        bool        aborted = false;
    };

    static void    cancelWait(WaitContext *wait);
    static QString collectOutput(const QSocBashProcessInfo &info, int exitCode);

    QSet<WaitContext *>         activeWaits_;
    QPointer<QSocToolShellBash> owner_;
    bool                        ownerBound_ = false;
};

#endif // QSOCTOOLSHELL_H
