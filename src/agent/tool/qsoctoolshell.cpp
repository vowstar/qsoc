// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2025 Huang Rui <vowstar@gmail.com>

#include "agent/tool/qsoctoolshell.h"

#include "agent/qsocshellcommand.h"

#include "common/qsocmachine.h"
#include "common/qsocshellpath.h"

#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QPointer>
#include <QProcess>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QStringDecoder>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>

#include <algorithm>
#include <limits>

#ifdef Q_OS_UNIX
#include <cerrno>
#include <csignal>
#include <unistd.h>
#endif
#ifdef Q_OS_LINUX
#include <fcntl.h>
#include <poll.h>
#include <sys/syscall.h>
#endif

namespace {

constexpr qint64 kDefaultMaxOutputBytes = qint64{5} * 1024 * 1024; /* 5 MB */
constexpr qint64 kStuckThresholdMs      = qint64{45} * 1000;
constexpr int    kQuietChecks           = 3;
constexpr int    kWatchdogTickMs        = 2000;
constexpr int    kTerminateGraceMs      = 5000;
constexpr int    kActiveTerminateMs     = 2000;
constexpr int    kForceStopMs           = 1000;
constexpr auto   kBlockingWaitBusy = "Error: Another blocking shell call is active for this agent.";
constexpr auto   kForegroundWaitBusy
    = "Error: Another blocking shell call is active for this agent. Use background=true for "
      "concurrent commands.";

class BlockingShellGuard;
thread_local QList<BlockingShellGuard *> blockingShellGuards;

QObject *blockingShellKey(QSocTool *tool, const QSocToolCallContext *context)
{
    if (context != nullptr && context->executionScope() != nullptr) {
        return context->executionScope();
    }
    return tool;
}

class BlockingShellGuard final
{
public:
    BlockingShellGuard(QSocTool *tool, const QSocToolCallContext *context, const bool enabled = true)
        : key_(enabled ? blockingShellKey(tool, context) : nullptr)
        , acquired_(key_.isNull())
    {
        if (!key_.isNull()) {
            acquired_ = std::none_of(
                blockingShellGuards.cbegin(),
                blockingShellGuards.cend(),
                [this](const BlockingShellGuard *guard) {
                    return guard != nullptr && guard->key() == key_.data();
                });
        }
        if (!key_.isNull() && acquired_) {
            blockingShellGuards.append(this);
        }
    }

    ~BlockingShellGuard() { blockingShellGuards.removeOne(this); }

    Q_DISABLE_COPY_MOVE(BlockingShellGuard)

    bool     acquired() const { return acquired_; }
    QObject *key() const { return key_.data(); }

private:
    QPointer<QObject> key_;
    bool              acquired_ = false;
};

bool processTreeRunning(
    const QPointer<QProcess> &process, qint64 processGroupId, bool trackProcessGroup);
bool trackedProcessRunning(QSocBashProcessInfo &info);

void destroyProcessInfo(QSocBashProcessInfo &info)
{
    QProcess *process = info.process;
    info.process      = nullptr;
    delete process;

    if (info.output && !info.output->path.isEmpty()) {
        QDir(QFileInfo(info.output->path).absolutePath()).removeRecursively();
        info.output->path.clear();
    }
}

void requestProcessCleanup(QMap<int, QSocBashProcessInfo> &processes, const int processId)
{
    auto it = processes.find(processId);
    if (it == processes.end()) {
        return;
    }
    if (trackedProcessRunning(it.value())) {
        return;
    }

    it->removeWhenIdle = true;
    if (it->activeWaiters != 0) {
        return;
    }

    QSocBashProcessInfo info = processes.take(processId);
    destroyProcessInfo(info);
}

void releaseProcessWaiter(
    QMap<int, QSocBashProcessInfo> &processes, const int processId, const bool remove)
{
    auto it = processes.find(processId);
    if (it == processes.end()) {
        return;
    }

    Q_ASSERT(it->activeWaiters > 0);
    if (it->activeWaiters == 0) {
        return;
    }

    --it->activeWaiters;
    if (remove || (it->activeWaiters == 0 && it->removeWhenIdle)) {
        requestProcessCleanup(processes, processId);
    }
}

#if defined(Q_OS_LINUX) && defined(SYS_pidfd_open) && defined(SYS_pidfd_send_signal)
bool stillRunning(int fd)
{
    pollfd item{fd, POLLIN, 0};
    int    result;
    do {
        result = ::poll(&item, 1, 0);
    } while (result < 0 && errno == EINTR);
    return result == 0;
}

QList<pid_t> processChildren(pid_t pid)
{
    const QDir   threads(QStringLiteral("/proc/%1/task").arg(pid));
    QList<pid_t> result;
    for (const auto &tid : threads.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        QFile children(threads.filePath(tid + "/children"));
        if (!children.open(QIODevice::ReadOnly))
            continue;
        for (const auto &entry : children.readAll().split(' ')) {
            const auto child = entry.toInt();
            if (child > 1)
                result.append(child);
        }
    }
    return result;
}

/* A wrapper can start a new session. Pin only its verified descendants before
 * signalling the shell, since its exit can immediately reparent them. */
class SeparateProcesses
{
public:
    SeparateProcesses() = default;
    Q_DISABLE_COPY_MOVE(SeparateProcesses)

    ~SeparateProcesses()
    {
        for (int fd : std::as_const(handles))
            ::close(fd);
    }

    bool running() const { return std::any_of(handles.cbegin(), handles.cend(), stillRunning); }

    void signalTree(pid_t root, int signo)
    {
        if (root > 1 && !captured)
            capture(root);
        for (int fd : std::as_const(handles))
            ::syscall(SYS_pidfd_send_signal, fd, signo, nullptr, 0);
    }

private:
    static bool belongsTo(pid_t child, pid_t parent, int parentFd)
    {
        QFile stat(QStringLiteral("/proc/%1/stat").arg(child));
        if (!stat.open(QIODevice::ReadOnly))
            return false;
        const auto record = stat.readAll();
        const auto end    = record.lastIndexOf(')');
        return end >= 0 && record.mid(end + 2).split(' ').value(1).toInt() == parent
               && stillRunning(parentFd);
    }

    void capture(pid_t root)
    {
        captured = true;
        QMap<pid_t, int> pending;
        pending.insert(root, static_cast<int>(::syscall(SYS_pidfd_open, root, 0)));
        QSet<pid_t> seen{root};
        while (!pending.isEmpty()) {
            const pid_t parent   = pending.firstKey();
            const int   parentFd = pending.take(parent);
            if (parentFd < 0)
                continue;
            for (pid_t child : processChildren(parent)) {
                if (seen.contains(child))
                    continue;
                const int fd = static_cast<int>(::syscall(SYS_pidfd_open, child, 0));
                if (fd < 0)
                    continue;
                if (!belongsTo(child, parent, parentFd) || !stillRunning(fd)) {
                    ::close(fd);
                    continue;
                }
                seen.insert(child);
                pending.insert(child, fd);
            }
            if (parent != root && ::getpgid(parent) != root)
                handles.append(parentFd);
            else
                ::close(parentFd);
        }
    }

    QList<int> handles;
    bool       captured = false;
};
#endif

class QSocBashProcess final : public QProcess
{
public:
    QSocBashProcess()
    {
#ifdef Q_OS_UNIX
        connect(this, &QProcess::started, this, [this]() { processGroupId_ = processId(); });
#endif
    }

    qint64 processGroupId() const { return processGroupId_; }

#if defined(Q_OS_LINUX) && defined(SYS_pidfd_open) && defined(SYS_pidfd_send_signal)
    SeparateProcesses separate;
#endif

#if defined(Q_OS_UNIX) && QT_VERSION < 0x060000
protected:
    void setupChildProcess() override
    {
        if (::setpgid(0, 0) != 0) {
            ::_exit(127);
        }
    }
#endif

private:
    qint64 processGroupId_ = 0;
};

bool separateRunning(const QPointer<QProcess> &process)
{
#if defined(Q_OS_LINUX) && defined(SYS_pidfd_open) && defined(SYS_pidfd_send_signal)
    const auto *shell = dynamic_cast<const QSocBashProcess *>(process.data());
    return shell && shell->separate.running();
#else
    Q_UNUSED(process);
    return false;
#endif
}

#ifdef Q_OS_UNIX
void signalSeparate(const QPointer<QProcess> &process, int signo)
{
#if defined(Q_OS_LINUX) && defined(SYS_pidfd_open) && defined(SYS_pidfd_send_signal)
    if (auto *shell = dynamic_cast<QSocBashProcess *>(process.data()))
        shell->separate.signalTree(static_cast<pid_t>(shell->processId()), signo);
#else
    Q_UNUSED(process);
    Q_UNUSED(signo);
#endif
}
#endif

bool processTreeRunning(
    const QPointer<QProcess> &process, const qint64 processGroupId, const bool trackProcessGroup)
{
    return (!process.isNull() && process->state() != QProcess::NotRunning)
           || (trackProcessGroup && QSocShellCommand::processGroupRunning(processGroupId))
           || separateRunning(process);
}

bool trackedProcessRunning(QSocBashProcessInfo &info)
{
    using GroupStopState = QSocBashProcessInfo::GroupStopState;

    if (info.groupStopState == GroupStopState::Stopped) {
        return false;
    }

    const QPointer<QProcess> process = info.process;
    const bool leaderRunning = !process.isNull() && process->state() != QProcess::NotRunning;
    if (info.groupStopState == GroupStopState::NotRequested) {
        return leaderRunning;
    }
    if (leaderRunning || QSocShellCommand::processGroupRunning(info.processGroupId)
        || separateRunning(process)) {
        return true;
    }

    info.groupStopState = GroupStopState::Stopped;
    info.processGroupId = 0;
    return false;
}

void terminateProcessTree(const QPointer<QProcess> &process, const qint64 processGroupId)
{
#ifdef Q_OS_UNIX
    signalSeparate(process, SIGTERM);
#endif
    if (QSocShellCommand::terminateProcessGroup(processGroupId)) {
        return;
    }
    if (!process.isNull() && process->state() != QProcess::NotRunning) {
        process->terminate();
    }
}

/** Kill the whole tree; true when the group itself took the signal. */
bool killProcessTree(const QPointer<QProcess> &process, const qint64 processGroupId)
{
#ifdef Q_OS_UNIX
    signalSeparate(process, SIGKILL);
#endif
    if (QSocShellCommand::killProcessGroup(processGroupId)) {
        return true;
    }
    if (!process.isNull() && process->state() != QProcess::NotRunning) {
        process->kill();
    }
    return false;
}

bool waitForProcessTreeStopped(
    const QPointer<QProcess> &process,
    const qint64              processGroupId,
    const bool                trackProcessGroup,
    const int                 timeoutMs)
{
    QElapsedTimer elapsed;
    elapsed.start();

    while (processTreeRunning(process, processGroupId, trackProcessGroup)) {
        const int remaining = timeoutMs - static_cast<int>(elapsed.elapsed());
        if (remaining <= 0) {
            return false;
        }
        const int slice = qMin(remaining, 20);
        if (!process.isNull() && process->state() != QProcess::NotRunning) {
            process->waitForFinished(slice);
        } else {
            QThread::msleep(static_cast<unsigned long>(slice));
        }
    }
    return true;
}

bool forceStopProcess(
    const QPointer<QProcess> &process, const qint64 processGroupId, const bool trackProcessGroup)
{
    if (!processTreeRunning(process, processGroupId, trackProcessGroup)) {
        return true;
    }

    const bool groupTookSignal = killProcessTree(process, processGroupId);
    if (waitForProcessTreeStopped(process, processGroupId, trackProcessGroup, kForceStopMs)) {
        return true;
    }

    /* SIGKILL cannot be caught, so once the group took it nothing there runs
       again. A member that still answers kill(0) is a reparented zombie whose
       reaping belongs to init, and waiting on that is not this call's job. */
    return groupTookSignal && !separateRunning(process)
           && (process.isNull() || process->state() == QProcess::NotRunning);
}

#ifdef Q_OS_LINUX
constexpr bool kCanReleasePrefix = true;
#else
constexpr bool kCanReleasePrefix = false;
#endif

/* Free the disk blocks before @p end; offsets and the file size stay. */
void releasePrefix(const QFile &file, const qint64 end)
{
#ifdef Q_OS_LINUX
    const off_t aligned = static_cast<off_t>(end) & ~off_t(4095);
    if (aligned > 0) {
        ::fallocate(file.handle(), FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 0, aligned);
    }
#else
    Q_UNUSED(file);
    Q_UNUSED(end);
#endif
}

} /* namespace */

void QSocBashOutput::drain(
    const std::function<void(const QByteArray &)> &sink, const qint64 releaseAfter)
{
    const bool release = kCanReleasePrefix && releaseAfter >= 0;
    QFile      file(path);
    if (!file.open(release ? QIODevice::ReadWrite : QIODevice::ReadOnly) || !file.seek(offset)) {
        return;
    }
    for (QByteArray chunk = file.read(65536); !chunk.isEmpty(); chunk = file.read(65536)) {
        offset += chunk.size();
        /* Carriage returns are dropped as a text-mode read would drop them. */
        capture.append(QByteArray(chunk).replace('\r', QByteArrayView()));
        if (sink) {
            sink(chunk);
        }
    }
    if (release && offset > releaseAfter) {
        releasePrefix(file, offset);
    }
}

QString QSocBashOutput::text()
{
    drain();
    return capture.text();
}

QString QSocBashOutput::lastLines(const int count)
{
    drain();
    QString tail = QString::fromUtf8(capture.tailBytes(65536));
    if (tail.endsWith(QLatin1Char('\n'))) {
        tail.chop(1);
    }
    const QStringList lines = tail.split(QLatin1Char('\n'));
    return lines.mid(qMax(qsizetype(0), lines.size() - count)).join(QLatin1Char('\n'));
}

/* Static members */
QMap<int, QSocBashProcessInfo> QSocToolShellBash::activeProcesses;
QSet<QSocToolShellBash *>      QSocToolShellBash::liveInstances_;
int                            QSocToolShellBash::nextProcessId = 1;

QSocToolShellBash::QSocToolShellBash(QObject *parent, QSocProjectManager *projectManager)
    : QSocTool(parent)
    , projectManager(projectManager)
{
    liveInstances_.insert(this);
    /* One shared timer drives every active process: cheaper than a
     * QTimer per process, and the work each tick is just a stat() plus
     * a small tail read. */
    watchdogTimer_ = new QTimer(this);
    watchdogTimer_->setInterval(kWatchdogTickMs);
    watchdogClock_.start();
    connect(watchdogTimer_, &QTimer::timeout, this, [this] {
        tickWatchdog(watchdogClock_.elapsed());
    });
    watchdogTimer_->start();
}

QSocToolShellBash::~QSocToolShellBash()
{
    liveInstances_.remove(this);
    QSocToolShellBash::abort();
    killTracked(this);
}

bool QSocToolShellBash::ownsProcess(int processId) const
{
    const auto it = activeProcesses.constFind(processId);
    return it != activeProcesses.cend() && it->owner.data() == this;
}

void QSocToolShellBash::killAllActive()
{
    killTracked(nullptr);
}

void QSocToolShellBash::killAllForExit()
{
    for (QSocToolShellBash *instance : std::as_const(liveInstances_)) {
        if (instance == nullptr) {
            continue;
        }
        for (const ForegroundWaitContext *wait : std::as_const(instance->foregroundWaits_)) {
            if (wait != nullptr) {
                killProcessTree(wait->process, wait->processGroupId);
            }
        }
    }
    for (auto it = activeProcesses.begin(); it != activeProcesses.end(); ++it) {
        killProcessTree(it.value().process, it.value().processGroupId);
    }
}

void QSocToolShellBash::markTrackedStopped(
    const int processId, const QPointer<QProcess> &expectedProcess)
{
    auto it = activeProcesses.find(processId);
    if (it == activeProcesses.end() || expectedProcess.isNull()
        || it->process != expectedProcess.data()
        || it->groupStopState == QSocBashProcessInfo::GroupStopState::NotRequested) {
        return;
    }

    it->groupStopState  = QSocBashProcessInfo::GroupStopState::Stopped;
    it->processGroupId  = 0;
    it->groupPollActive = false;
}

void QSocToolShellBash::requestTrackedStop(const int processId)
{
    auto it = activeProcesses.find(processId);
    if (it == activeProcesses.end()
        || it->groupStopState == QSocBashProcessInfo::GroupStopState::Stopped) {
        return;
    }

    it->groupStopState = QSocBashProcessInfo::GroupStopState::Requested;
    if (!it->stuckReason.isEmpty() && it->owner) {
        const auto owner = it->owner;
        QTimer::singleShot(0, owner.data(), [owner, processId]() {
            if (owner)
                emit owner->processProgressResumed(processId);
        });
    }
    it->stuckReason.clear();
    if (it->groupPollActive) {
        return;
    }

    it->groupPollActive = true;
    pollTrackedStop(processId, it->process);
}

void QSocToolShellBash::pollTrackedStop(
    const int processId, const QPointer<QProcess> &expectedProcess)
{
    auto it = activeProcesses.find(processId);
    if (it == activeProcesses.end() || expectedProcess.isNull()
        || it->process != expectedProcess.data()) {
        return;
    }
    if (!trackedProcessRunning(it.value())) {
        it->groupPollActive = false;
        return;
    }

    QTimer::singleShot(20, expectedProcess.data(), [processId, expectedProcess]() {
        pollTrackedStop(processId, expectedProcess);
    });
}

void QSocToolShellBash::killTracked(const QSocToolShellBash *owner)
{
    const QList<int> processIds = activeProcesses.keys();
    for (const int processId : processIds) {
        auto it = activeProcesses.find(processId);
        if (it == activeProcesses.end()) {
            continue;
        }
        if (owner != nullptr && it->owner.data() != owner) {
            continue;
        }

        QPointer<QProcess> process = it->process;
        if (trackedProcessRunning(it.value())) {
            requestTrackedStop(processId);
        }
        const bool groupStopRequested = it->groupStopState
                                        == QSocBashProcessInfo::GroupStopState::Requested;
        if (!forceStopProcess(process, it->processGroupId, groupStopRequested)) {
            /* The tree outlived the stop budget. Its owner is going away and
               the watchdog only visits its own entries, so leaving this one
               unmarked strands it in the registry for good. */
            it = activeProcesses.find(processId);
            if (it != activeProcesses.end()) {
                it->removeWhenIdle = true;
            }
            continue;
        }
        if (groupStopRequested) {
            markTrackedStopped(processId, process);
        }

        it = activeProcesses.find(processId);
        if (it == activeProcesses.end() || (!process.isNull() && it->process != process.data())) {
            continue;
        }
        requestProcessCleanup(activeProcesses, processId);
    }
}

QList<QSocToolShellBash::BackgroundSnapshot> QSocToolShellBash::snapshotActive(
    const QSocToolShellBash *owner)
{
    QList<BackgroundSnapshot> out;
    for (auto it = activeProcesses.begin(); it != activeProcesses.end(); ++it) {
        auto &info = it.value();
        if (owner && info.owner.data() != owner)
            continue;
        BackgroundSnapshot snap;
        snap.id          = it.key();
        snap.command     = info.command;
        snap.startedAtMs = info.startTime;
        snap.outputPath  = info.output ? info.output->path : QString();
        snap.isRunning   = trackedProcessRunning(info);
        snap.isStuck     = snap.isRunning && !info.stuckReason.isEmpty();
        snap.exitCode    = info.process != nullptr ? info.process->exitCode() : -1;
        snap.crashed = info.process == nullptr || info.process->exitStatus() == QProcess::CrashExit;
        snap.stopRequested = info.groupStopState
                             != QSocBashProcessInfo::GroupStopState::NotRequested;
        snap.scope         = info.scope;
        out.append(snap);
    }
    std::sort(out.begin(), out.end(), [](const BackgroundSnapshot &a, const BackgroundSnapshot &b) {
        return a.id < b.id;
    });
    return out;
}

int QSocToolShellBash::activeProcessCount()
{
    return static_cast<int>(activeProcesses.size());
}

bool QSocToolShellBash::killActive(int processId)
{
    auto it = activeProcesses.find(processId);
    if (it == activeProcesses.end())
        return false;
    QPointer<QProcess> process        = it->process;
    const qint64       processGroupId = it->processGroupId;
    bool               stopped        = true;
    if (trackedProcessRunning(it.value())) {
        requestTrackedStop(processId);
        terminateProcessTree(process, processGroupId);
        stopped = waitForProcessTreeStopped(process, processGroupId, true, kActiveTerminateMs);
        if (!stopped) {
            stopped = forceStopProcess(process, processGroupId, true);
        }
    }

    if (stopped) {
        markTrackedStopped(processId, process);
    }

    it = activeProcesses.find(processId);
    if (it == activeProcesses.end()) {
        return true;
    }
    if (process.isNull() || it->process != process.data()) {
        return false;
    }
    if (!stopped) {
        return false;
    }

    requestProcessCleanup(activeProcesses, processId);
    return true;
}

QString QSocToolShellBash::tailActive(int processId, int maxBytes)
{
    auto it = activeProcesses.constFind(processId);
    if (it == activeProcesses.constEnd() || !it->output)
        return QString();
    it->output->drain();
    return QString::fromUtf8(it->output->capture.tailBytes(maxBytes));
}

QString QSocToolShellBash::getName() const
{
    return "bash";
}

QString QSocToolShellBash::getDescription() const
{
    return "Execute a bash command in the project directory. "
           "Returns stdout and stderr. Set timeout as needed (no upper limit). "
           "When piping verification output to tail or tee, use set -o pipefail so a failed "
           "check returns a nonzero status. "
           "Only one blocking shell call can run per agent; use background=true for concurrency. "
           "If command times out, process keeps running and can be managed via bash_manage tool. "
           "Each call starts a fresh process in the project directory; cwd does not persist "
           "across calls. Use absolute paths or chain with && (e.g. 'cd build && make')."
           + (localShellExecutor().kind == QSocShellExecutor::Kind::GitBash
                  ? QStringLiteral(" ") + gitBashGuidance()
                  : QString());
}

json QSocToolShellBash::getParametersSchema() const
{
    return QSocShellCommand::bashSchema();
}

QString QSocToolShellBash::detectInteractivePrompt(const QString &tail)
{
    static const QRegularExpression prompt(QStringLiteral(
        "(?i)("
        "\\([yY]/[nN]\\)|\\([nN]/[yY]\\)|[yY]/[nN]\\?|"
        "press\\s+(?:any\\s+key|enter|return)(?:\\s+to\\s+continue)?|"
        "continue\\?|proceed\\?|are you sure|"
        "passw(?:or)?d:|passphrase:"
        ")[? :.]*$"));
    return prompt.match(tail.right(120).trimmed().section(QLatin1Char('\n'), -1)).captured(1);
}

void QSocToolShellBash::tickWatchdog(qint64 now)
{
    if (activeProcesses.isEmpty())
        return;
    QList<int> stuckHits;
    QList<int> resumed;

    /* An entry whose owner was destroyed while its tree was still stopping
       belongs to no watchdog, so collect it here once it goes idle. */
    const QList<int> trackedIds = activeProcesses.keys();
    for (const int processId : trackedIds) {
        auto entry = activeProcesses.find(processId);
        if (entry == activeProcesses.end() || !entry->owner.isNull() || !entry->removeWhenIdle) {
            continue;
        }
        requestProcessCleanup(activeProcesses, processId);
    }

    for (auto it = activeProcesses.begin(); it != activeProcesses.end(); ++it) {
        auto &info = it.value();
        if (info.owner.data() != this) {
            continue;
        }
        if (!trackedProcessRunning(info)
            || info.groupStopState != QSocBashProcessInfo::GroupStopState::NotRequested)
            continue;

        const qint64 cap  = info.maxOutputBytes > 0 ? info.maxOutputBytes : kDefaultMaxOutputBytes;
        const qint64 size = QFileInfo(info.output->path).size();

        if (size > cap && info.killReason.isEmpty()) {
            info.killReason = QStringLiteral("output exceeded %1 bytes").arg(cap);
            requestTrackedStop(it.key());
            killProcessTree(info.process, info.processGroupId);
            continue;
        }

        if (size != info.lastKnownSize) {
            info.lastKnownSize    = size;
            info.lastSizeChangeAt = now;
            info.quietChecks      = 0;
            if (!info.stuckReason.isEmpty())
                resumed.append(it.key());
            info.stuckReason.clear();
            continue;
        }
        const qint64 quietMs = now - info.lastSizeChangeAt;
        if (quietMs < kStuckThresholdMs || info.quietChecks >= kQuietChecks)
            continue;
        if (++info.quietChecks < kQuietChecks)
            continue;
        const QString prompt = detectInteractivePrompt(info.output->lastLines(1));
        if (prompt.isEmpty())
            continue;
        info.stuckReason = QStringLiteral("no output for %1s; tail looks interactive (%2)")
                               .arg(quietMs / 1000)
                               .arg(prompt);
        stuckHits.append(it.key());
    }

    /* Signal handlers may remove other processes. */
    const QPointer<QSocToolShellBash> owner(this);
    for (int id : resumed) {
        if (owner && ownsProcess(id))
            emit processProgressResumed(id);
    }
    for (int id : stuckHits) {
        const auto it = activeProcesses.find(id);
        if (!owner || it == activeProcesses.end() || it->stuckReason.isEmpty()
            || !trackedProcessRunning(it.value()))
            continue;
        const QString reason = it->stuckReason;
        const QString tail   = it->output->lastLines(5);
        emit          processStuckDetected(id, reason, tail);
    }
}

QString QSocToolShellBash::execute(const json &arguments)
{
    QPointer<QSocToolCallContext> callContext(currentCallContext());

    if (!arguments.contains("command") || !arguments["command"].is_string()) {
        return "Error: command is required";
    }

    QString command = QString::fromStdString(arguments["command"].get<std::string>());

    const int timeout = QSocShellCommand::timeoutArgument(arguments);

    /* Get working directory */
    QString workingDir;
    if (arguments.contains("working_directory") && arguments["working_directory"].is_string()) {
        workingDir = QString::fromStdString(arguments["working_directory"].get<std::string>());
    }

    /* Explicit background mode: return process_id immediately, never block. */
    bool background = false;
    if (arguments.contains("background") && arguments["background"].is_boolean()) {
        background = arguments["background"].get<bool>();
    }

    const BlockingShellGuard blockingGuard(this, callContext.data(), !background);
    if (!background && !blockingGuard.acquired()) {
        return QString::fromLatin1(kForegroundWaitBusy);
    }

    /* Per-call output cap. 0 means "use built-in default". */
    qint64 maxOutputBytes = 0;
    if (arguments.contains("max_output") && arguments["max_output"].is_number_integer()) {
        const auto raw = arguments["max_output"].get<long long>();
        if (raw > 0)
            maxOutputBytes = raw;
    }

    if (workingDir.isEmpty() && workingDirectoryProvider)
        workingDir = workingDirectoryProvider();
    if (workingDir.isEmpty() && projectManager) {
        workingDir = projectManager->getProjectPath();
    }

    if (workingDir.isEmpty()) {
        workingDir = QDir::currentPath();
    }

    const QString shellExe = QSocShellPath::bashPath();
    if (shellExe.isEmpty()) {
        return "Error: No usable POSIX shell found. Install bash (Git for "
               "Windows on Windows) or set QSOC_GIT_BASH_PATH.";
    }

    /* Create temp dir for output */
    auto *tempDir = new QTemporaryDir(QDir::tempPath() + "/qsoc-bash-XXXXXX");
    if (!tempDir->isValid()) {
        delete tempDir;
        return "Error: Failed to create temporary directory";
    }
    tempDir->setAutoRemove(false);
    QString outputPath = tempDir->path() + "/output.log";
    delete tempDir;
    auto outputLog  = std::make_shared<QSocBashOutput>();
    outputLog->path = outputPath;

    /* Touch the file so bash_manage can tail it before any output lands. */
    {
        QFile sentinel(outputPath);
        if (!sentinel.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            QDir(QFileInfo(outputPath).absolutePath()).removeRecursively();
            return "Error: Failed to create output file";
        }
        sentinel.close();
    }

    /* Create process on heap (survives timeout). Redirect merged stdout/stderr
     * straight to the capture file so we don't need a readyRead lambda
     * keeping a stack QFile alive past execute(). */
    auto *process = new QSocBashProcess();
    QSocShellCommand::prepareProcessGroup(process);
    process->setWorkingDirectory(workingDir);
    process->setProcessChannelMode(QProcess::MergedChannels);
    process->setStandardInputFile(QProcess::nullDevice());
    process->setStandardOutputFile(outputPath, QIODevice::Append);

    process->start(shellExe, QStringList() << "-c" << command);

    if (!process->waitForStarted(5000)) {
        QString error
            = QString("Error: Failed to start bash process: %1").arg(process->errorString());
        delete process;
        QDir(QFileInfo(outputPath).absolutePath()).removeRecursively();
        return error;
    }
    const qint64 processGroup = process->processGroupId();

    /* Background mode: register and return immediately, no event loop. */
    if (background) {
        const int           processId = nextProcessId++;
        QSocBashProcessInfo info;
        info.process        = process;
        info.owner          = this;
        info.scope          = callContext ? callContext->executionScope() : nullptr;
        info.output         = outputLog;
        info.command        = command;
        info.processGroupId = processGroup;
        info.startTime      = QDateTime::currentMSecsSinceEpoch();
        info.maxOutputBytes = maxOutputBytes;
        activeProcesses.insert(processId, info);
        QObject::connect(
            process,
            QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
            this,
            [this, processId, command](int exitCode, QProcess::ExitStatus) {
                notifyBackgroundFinished(processId, exitCode, command);
            },
            Qt::QueuedConnection);
        if (callContext)
            callContext->setResultStatus(ResultStatus::Dispatched);
        return QString(
                   "Started in background.\n"
                   "Process ID: %1\n"
                   "Output file: %2\n\n"
                   "Use bash_manage tool with process_id=%1 to: "
                   "check status, wait, read output, kill, or terminate.")
            .arg(processId)
            .arg(outputPath);
    }

    QPointer<QSocToolShellBash> owner(this);
    QPointer<QProcess>          processGuard(process);
    QEventLoop                  loop;
    bool                        finished = false;
    ForegroundWaitContext       wait{processGuard, &loop, processGroup, false};
    qint64                      reported = 0;
    const qint64   outputLimit = maxOutputBytes > 0 ? maxOutputBytes : kDefaultMaxOutputBytes;
    QStringDecoder decoder(QStringDecoder::Utf8);
    const auto     report = [&](const QByteArray &bytes) {
        if (!callContext || callContext->isCancellationRequested() || reported >= outputLimit)
            return;
        const QByteArray shown = bytes.left(outputLimit - reported);
        reported += shown.size();
        callContext->reportOutput(decoder(shown));
    };
    /* The capture holds head and tail in memory, so past the output cap the
       file only needs the bytes not yet drained. */
    const auto drainOutput = [&]() { outputLog->drain(report, outputLimit); };
    QTimer     outputTimer;
    QObject::connect(&outputTimer, &QTimer::timeout, &loop, drainOutput);
    outputTimer.start(100);

    QObject::connect(
        process,
        QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
        &loop,
        [&finished, &loop](int, QProcess::ExitStatus) {
            finished = true;
            loop.quit();
        });

    QTimer::singleShot(timeout, &loop, [&loop]() { loop.quit(); });

    const auto cancelWait = [&wait]() { cancelForegroundWait(&wait); };
    if (!callContext.isNull()) {
        QObject::connect(
            callContext.data(), &QSocToolCallContext::cancellationRequested, &loop, cancelWait);
        if (callContext->isCancellationRequested()) {
            cancelWait();
        }
    }

    // cppcheck-suppress danglingLifetime
    foregroundWaits_.insert(&wait);
    if (!wait.aborted) {
        loop.exec();
    }
    outputTimer.stop();
    drainOutput();
    const bool aborted = wait.aborted;
    if (!owner.isNull()) {
        owner->foregroundWaits_.remove(&wait);
    }

    if (aborted && forceStopProcess(processGuard, processGroup, wait.stopRequested)) {
        if (callContext)
            callContext->setResultStatus(ResultStatus::Uncertain);
        delete processGuard.data();
        QDir(QFileInfo(outputPath).absolutePath()).removeRecursively();
        return QSocShellCommand::abortedText();
    }

    if (!aborted
        && (finished || (!processGuard.isNull() && processGuard->state() == QProcess::NotRunning))) {
        /* Process completed within timeout. Output is already on disk
         * because setStandardOutputFile redirected stdout+stderr there
         * before start; just read the capture file. */
        QSocShellCommand::Outcome outcome;
        outcome.output   = outputLog->text();
        outcome.exitCode = processGuard->exitCode();
        /* A signalled process has no exit status; Qt reports the signal. */
        if (processGuard->exitStatus() == QProcess::CrashExit) {
            outcome.exitSignal = QSocShellCommand::signalName(outcome.exitCode);
            outcome.exitCode   = -1;
        }
        outcome.status = outcome.exitCode == 0 ? ResultStatus::Ok : ResultStatus::Failed;
        if (callContext)
            callContext->setResultStatus(outcome.status);
        delete processGuard.data();
        QDir(QFileInfo(outputPath).absolutePath()).removeRecursively();
        return QSocShellCommand::resultText(outcome);
    }

    /* Timeout: process still running, store it */
    if (callContext)
        callContext->setResultStatus(aborted ? ResultStatus::Uncertain : ResultStatus::Dispatched);
    int processId = nextProcessId++;

    QSocBashProcessInfo info;
    info.process        = processGuard.data();
    info.owner          = owner;
    info.scope          = callContext ? callContext->executionScope() : nullptr;
    info.output         = outputLog;
    info.command        = command;
    info.processGroupId = processGroup;
    if (wait.stopRequested) {
        info.groupStopState = QSocBashProcessInfo::GroupStopState::Requested;
    }
    info.startTime      = QDateTime::currentMSecsSinceEpoch();
    info.maxOutputBytes = maxOutputBytes;
    activeProcesses.insert(processId, info);
    if (wait.stopRequested) {
        requestTrackedStop(processId);
    }
    if (!owner.isNull()) {
        QObject::connect(
            processGuard.data(),
            QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
            owner.data(),
            [owner, processId, command](int exitCode, QProcess::ExitStatus) {
                if (!owner.isNull()) {
                    owner->notifyBackgroundFinished(processId, exitCode, command);
                }
            },
            Qt::QueuedConnection);
    }

    const QSocShellCommand::Handle handle{
        QStringLiteral("process_id"),
        QStringLiteral("Process ID"),
        QString::number(processId),
        outputPath,
        outputLog->lastLines(QSocShellCommand::kLastOutputLines)};
    return aborted ? QSocShellCommand::stillRunningAfterAbortText(handle)
                   : QSocShellCommand::timedOutText(timeout, handle);
}

void QSocToolShellBash::abort()
{
    for (ForegroundWaitContext *wait : std::as_const(foregroundWaits_)) {
        cancelForegroundWait(wait);
    }
}

void QSocToolShellBash::cancelForegroundWait(ForegroundWaitContext *wait)
{
    wait->aborted = true;
    if (!wait->process.isNull() && wait->process->state() != QProcess::NotRunning) {
        wait->stopRequested = true;
        killProcessTree(wait->process, wait->processGroupId);
    }
    if (wait->loop != nullptr && wait->loop->isRunning()) {
        wait->loop->quit();
    }
}

void QSocToolShellBash::setProjectManager(QSocProjectManager *projectManager)
{
    this->projectManager = projectManager;
}

void QSocToolShellBash::notifyBackgroundFinished(
    const int processId, const int exitCode, const QString &command)
{
    auto it = activeProcesses.find(processId);
    if (it != activeProcesses.end() && trackedProcessRunning(it.value())) {
        QTimer::singleShot(20, this, [this, processId, exitCode, command]() {
            notifyBackgroundFinished(processId, exitCode, command);
        });
        return;
    }
    if (it != activeProcesses.end())
        it->stuckReason.clear();
    emit backgroundProcessFinished(processId, exitCode, command);
}

/* QSocToolBashManage */

QSocToolBashManage::QSocToolBashManage(QObject *parent)
    : QSocTool(parent)
{}

QSocToolBashManage::~QSocToolBashManage()
{
    QSocToolBashManage::abort();
}

void QSocToolBashManage::abort()
{
    for (WaitContext *wait : std::as_const(activeWaits_)) {
        cancelWait(wait);
    }
}

void QSocToolBashManage::cancelWait(WaitContext *wait)
{
    wait->aborted = true;
    if (wait->loop->isRunning()) {
        wait->loop->quit();
    }
}

QString QSocToolBashManage::getName() const
{
    return "bash_manage";
}

QString QSocToolBashManage::getDescription() const
{
    return "Manage a timed-out bash process: check status, wait more, read output, kill, "
           "or terminate. Terminate requests graceful exit, then force-kills after 5 seconds. "
           "Use process_id from bash tool timeout response. A terminal status, wait, kill, "
           "or terminate returns final output and releases the process record after the active "
           "wait finishes. Aborting a wait leaves a running process tracked. Only one blocking "
           "shell call can run per agent. A process that does not stop remains tracked.";
}

json QSocToolBashManage::getParametersSchema() const
{
    return QSocShellCommand::bashManageSchema("process_id", "integer");
}

QString QSocToolBashManage::collectOutput(const QSocBashProcessInfo &info, int exitCode)
{
    /* No buffered remainder to flush: the process redirects stdout+stderr
     * straight to the capture file via setStandardOutputFile, so the file
     * already contains everything that was emitted up to exit. */
    const QString output = info.output->text();

    if (exitCode != 0) {
        return QString("Command exited with code %1:\n%2").arg(exitCode).arg(output);
    }

    return output.isEmpty() ? "(no output)" : output;
}

QString QSocToolBashManage::execute(const json &arguments)
{
    QPointer<QSocToolCallContext> callContext(currentCallContext());
    const auto                    bindCancellation = [callContext](WaitContext *wait) {
        if (callContext.isNull()) {
            return;
        }
        QObject::connect(
            callContext.data(), &QSocToolCallContext::cancellationRequested, wait->loop, [wait]() {
                cancelWait(wait);
            });
        if (callContext->isCancellationRequested()) {
            cancelWait(wait);
        }
    };

    if (!arguments.contains("process_id") || !arguments["process_id"].is_number_integer()) {
        return "Error: process_id is required";
    }
    if (!arguments.contains("action") || !arguments["action"].is_string()) {
        return "Error: action is required";
    }

    int     processId = arguments["process_id"].get<int>();
    QString action    = QString::fromStdString(arguments["action"].get<std::string>());

    if ((ownerBound_ && (owner_.isNull() || !owner_->ownsProcess(processId)))
        || !QSocToolShellBash::activeProcesses.contains(processId)) {
        return QString(
                   "Error: No active process with ID %1. "
                   "It may have already been cleaned up.")
            .arg(processId);
    }

    if (action == "status") {
        auto    it        = QSocToolShellBash::activeProcesses.find(processId);
        auto   &info      = it.value();
        bool    running   = trackedProcessRunning(info);
        qint64  elapsed   = QDateTime::currentMSecsSinceEpoch() - info.startTime;
        QString lastLines = info.output->lastLines(10);
        qint64  fileSize  = QFileInfo(info.output->path).size();

        QString result = QString(
                             "Process ID: %1\n"
                             "Command: %2\n"
                             "Status: %3\n"
                             "Running time: %4ms\n"
                             "Output size: %5 bytes\n"
                             "Last output:\n%6")
                             .arg(processId)
                             .arg(info.command)
                             .arg(running ? "RUNNING" : "FINISHED")
                             .arg(elapsed)
                             .arg(fileSize)
                             .arg(lastLines);

        if (!info.killReason.isEmpty()) {
            result += QStringLiteral("\n\nKilled by watchdog: %1").arg(info.killReason);
        }
        if (running && !info.stuckReason.isEmpty()) {
            result += QStringLiteral("\n\nLikely stuck: %1").arg(info.stuckReason);
        }

        if (!running) {
            int     exitCode = info.process->exitCode();
            QString output   = collectOutput(info, exitCode);
            result
                += QString("\n\nProcess has finished (exit code %1):\n%2").arg(exitCode).arg(output);
            requestProcessCleanup(QSocToolShellBash::activeProcesses, processId);
        }

        return result;
    }

    if (action == "wait") {
        auto  it          = QSocToolShellBash::activeProcesses.find(processId);
        auto &info        = it.value();
        int   waitTimeout = 60000;
        if (arguments.contains("timeout")) {
            const auto &timeout = arguments["timeout"];
            if (!timeout.is_number_integer()) {
                return "Error: timeout must be an integer";
            }
            if (timeout.is_number_unsigned()
                && timeout.get<quint64>() > static_cast<quint64>(std::numeric_limits<int>::max())) {
                return "Error: timeout exceeds the supported range";
            }
            const auto value = timeout.get<qint64>();
            if (value > std::numeric_limits<int>::max()) {
                return "Error: timeout exceeds the supported range";
            }
            if (value > 0) {
                waitTimeout = static_cast<int>(value);
            }
        }

        if (!trackedProcessRunning(info)) {
            int     exitCode = info.process->exitCode();
            QString output   = collectOutput(info, exitCode);
            requestProcessCleanup(QSocToolShellBash::activeProcesses, processId);
            return QString("Process already finished (exit code %1):\n%2").arg(exitCode).arg(output);
        }
        const BlockingShellGuard blockingGuard(this, callContext.data());
        if (!blockingGuard.acquired()) {
            return kBlockingWaitBusy;
        }

        /* Process stdout is already redirected to the capture file at the
         * OS level by setStandardOutputFile, so the file grows on its own
         * while we wait. */
        QEventLoop                   loop;
        QPointer<QProcess>           process = info.process;
        QPointer<QSocToolBashManage> guard(this);
        WaitContext                  wait{&loop};
        ++info.activeWaiters;

        const auto processStopped = [processId, process]() {
            auto it = QSocToolShellBash::activeProcesses.find(processId);
            return it == QSocToolShellBash::activeProcesses.end() || process.isNull()
                   || it->process != process.data() || !trackedProcessRunning(it.value());
        };

        auto connFinish = QObject::connect(
            process.data(),
            QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
            &loop,
            [&loop, &processStopped](int, QProcess::ExitStatus) {
                if (processStopped()) {
                    loop.quit();
                }
            });

        QTimer treePoll;
        treePoll.setInterval(20);
        QObject::connect(&treePoll, &QTimer::timeout, &loop, [&loop, &processStopped]() {
            if (processStopped()) {
                loop.quit();
            }
        });
        treePoll.start();
        QTimer::singleShot(waitTimeout, &loop, [&loop]() { loop.quit(); });

        bindCancellation(&wait);

        // cppcheck-suppress danglingLifetime
        activeWaits_.insert(&wait);
        if (!wait.aborted) {
            loop.exec();
        }
        if (!guard.isNull()) {
            guard->activeWaits_.remove(&wait);
        }

        QObject::disconnect(connFinish);

        it = QSocToolShellBash::activeProcesses.find(processId);
        if (it == QSocToolShellBash::activeProcesses.end() || process.isNull()
            || it->process != process.data()) {
            return QString("Error: Process %1 was removed while waiting.").arg(processId);
        }

        if (!trackedProcessRunning(it.value())) {
            const int     exitCode = process->exitCode();
            const QString output   = collectOutput(it.value(), exitCode);
            const QString result
                = QString("Process completed (exit code %1):\n%2").arg(exitCode).arg(output);
            releaseProcessWaiter(QSocToolShellBash::activeProcesses, processId, true);
            return result;
        }

        if (wait.aborted) {
            releaseProcessWaiter(QSocToolShellBash::activeProcesses, processId, false);
            return "Wait aborted; process is still running.";
        }

        const QString lastOutput = it->output->lastLines(50);
        const QString result     = QString(
                                       "Process still running after additional %1ms wait.\n"
                                       "Last output:\n%2")
                                       .arg(waitTimeout)
                                       .arg(lastOutput);
        releaseProcessWaiter(QSocToolShellBash::activeProcesses, processId, false);
        return result;
    }

    if (action == "output") {
        auto   &info       = QSocToolShellBash::activeProcesses[processId];
        QString lastOutput = info.output->lastLines(QSocShellCommand::maxLinesArgument(arguments));
        bool    running    = trackedProcessRunning(info);
        return QString("Process %1 (%2):\n%3")
            .arg(processId)
            .arg(running ? "RUNNING" : "FINISHED")
            .arg(lastOutput);
    }

    if (action == "kill") {
        auto &info = QSocToolShellBash::activeProcesses[processId];
        if (!trackedProcessRunning(info)) {
            const int     exitCode = info.process->exitCode();
            const QString output   = collectOutput(info, exitCode);
            requestProcessCleanup(QSocToolShellBash::activeProcesses, processId);
            return QString("Process already finished (exit code %1):\n%2").arg(exitCode).arg(output);
        }

        QPointer<QProcess> process        = info.process;
        const qint64       processGroupId = info.processGroupId;
        QSocToolShellBash::requestTrackedStop(processId);
        const bool stopped = forceStopProcess(process, processGroupId, true);
        if (stopped) {
            QSocToolShellBash::markTrackedStopped(processId, process);
        }
        auto it = QSocToolShellBash::activeProcesses.find(processId);
        if (it == QSocToolShellBash::activeProcesses.end() || process.isNull()
            || it->process != process.data()) {
            return QString("Error: Process %1 was removed while killing.").arg(processId);
        }
        if (!stopped) {
            const QString lastOutput = it->output->lastLines(50);
            return QString("Kill requested, but process is still running.\nLast output:\n%1")
                .arg(lastOutput);
        }

        const int     exitCode = process->exitCode();
        const QString output   = collectOutput(it.value(), exitCode);
        const QString result
            = QString("Process killed (exit code %1):\n%2").arg(exitCode).arg(output);
        requestProcessCleanup(QSocToolShellBash::activeProcesses, processId);
        return result;
    }

    if (action == "terminate") {
        auto &info = QSocToolShellBash::activeProcesses[processId];
        if (!trackedProcessRunning(info)) {
            const int     exitCode = info.process->exitCode();
            const QString output   = collectOutput(info, exitCode);
            requestProcessCleanup(QSocToolShellBash::activeProcesses, processId);
            return QString("Process already finished (exit code %1):\n%2").arg(exitCode).arg(output);
        }
        const BlockingShellGuard blockingGuard(this, callContext.data());
        if (!blockingGuard.acquired()) {
            return kBlockingWaitBusy;
        }

        QPointer<QProcess>           process        = info.process;
        const qint64                 processGroupId = info.processGroupId;
        QPointer<QSocToolBashManage> guard(this);
        ++info.activeWaiters;
        QSocToolShellBash::requestTrackedStop(processId);
        terminateProcessTree(process, processGroupId);

        /* Wait up to 5s for graceful exit */
        QEventLoop  loop;
        WaitContext wait{&loop};

        const auto processStopped = [processId, process]() {
            auto it = QSocToolShellBash::activeProcesses.find(processId);
            return it == QSocToolShellBash::activeProcesses.end() || process.isNull()
                   || it->process != process.data() || !trackedProcessRunning(it.value());
        };

        auto connFinish = QObject::connect(
            process.data(),
            QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
            &loop,
            [&loop, &processStopped](int, QProcess::ExitStatus) {
                if (processStopped()) {
                    loop.quit();
                }
            });

        QTimer treePoll;
        treePoll.setInterval(20);
        QObject::connect(&treePoll, &QTimer::timeout, &loop, [&loop, &processStopped]() {
            if (processStopped()) {
                loop.quit();
            }
        });
        treePoll.start();
        QTimer::singleShot(kTerminateGraceMs, &loop, [&loop]() { loop.quit(); });

        bindCancellation(&wait);

        // cppcheck-suppress danglingLifetime
        activeWaits_.insert(&wait);
        if (!wait.aborted) {
            loop.exec();
        }
        if (!guard.isNull()) {
            guard->activeWaits_.remove(&wait);
        }

        QObject::disconnect(connFinish);

        auto it = QSocToolShellBash::activeProcesses.find(processId);
        if (it == QSocToolShellBash::activeProcesses.end() || process.isNull()
            || it->process != process.data()) {
            return QString("Error: Process %1 was removed while terminating.").arg(processId);
        }

        if (!trackedProcessRunning(it.value())) {
            const int     exitCode = process->exitCode();
            const QString output   = collectOutput(it.value(), exitCode);
            const QString result
                = QString("Process terminated (exit code %1):\n%2").arg(exitCode).arg(output);
            releaseProcessWaiter(QSocToolShellBash::activeProcesses, processId, true);
            return result;
        }

        if (wait.aborted) {
            releaseProcessWaiter(QSocToolShellBash::activeProcesses, processId, false);
            return "Terminate requested; wait aborted; process is still running.";
        }

        const bool stopped = forceStopProcess(process, processGroupId, true);
        if (!stopped) {
            const QString lastOutput = it->output->lastLines(50);
            releaseProcessWaiter(QSocToolShellBash::activeProcesses, processId, false);
            return QString(
                       "Terminate timed out and force kill was requested, but the process "
                       "is still running.\nLast output:\n%1")
                .arg(lastOutput);
        }
        QSocToolShellBash::markTrackedStopped(processId, process);

        const int     exitCode = process->exitCode();
        const QString output   = collectOutput(it.value(), exitCode);
        const QString result   = QString(
                                     "Process force-killed after terminate timeout "
                                     "(exit code %1):\n%2")
                                     .arg(exitCode)
                                     .arg(output);
        releaseProcessWaiter(QSocToolShellBash::activeProcesses, processId, true);
        return result;
    }

    return QString("Error: Unknown action '%1'. Use: status, wait, output, kill, terminate")
        .arg(action);
}

#include "moc_qsoctoolshell.cpp"
