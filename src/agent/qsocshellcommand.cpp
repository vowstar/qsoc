// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

#include "agent/qsocshellcommand.h"

#include "agent/qsoctool.h"

#include <QCoreApplication>
#include <QHash>
#include <QProcess>
#include <QThread>

#include <limits>

#ifdef Q_OS_UNIX
#include <cerrno>
#include <csignal>
#include <unistd.h>
#endif
#ifdef Q_OS_LINUX
#include <sys/prctl.h>
#endif

using json = nlohmann::json;

namespace QSocShellCommand {

namespace {

void appendLine(QString *text, const QString &line)
{
    *text += line;
    if (!text->endsWith(QLatin1Char('\n'))) {
        *text += QLatin1Char('\n');
    }
}

QString lastOutputBlock(const Handle &handle)
{
    return QStringLiteral("%1: %2\nOutput file: %3\nLast output:\n%4\n\n")
        .arg(handle.idLabel, handle.id, handle.outputFile, handle.lastOutput);
}

} // namespace

QString resultText(const Outcome &outcome)
{
    /* Every field the reader needs to judge the call goes ahead of the body,
     * where a reader that stops early still finds it. */
    QString text = QSocTool::statusLine(outcome.status);
    text += outcome.exitCode < 0 ? QStringLiteral("exit_code: unknown\n")
                                 : QStringLiteral("exit_code: %1\n").arg(outcome.exitCode);
    if (!outcome.exitSignal.isEmpty()) {
        text += QStringLiteral("exit_signal: SIG%1\n").arg(outcome.exitSignal);
    }
    if (outcome.timedOut) {
        text += QStringLiteral("timed_out: true\n");
    }
    if (outcome.aborted) {
        text += QStringLiteral("aborted: true\n");
    }
    if (outcome.transportDead) {
        text += QStringLiteral("transport_dead: true\n");
    }
    if (!outcome.error.isEmpty()) {
        appendLine(&text, QStringLiteral("error: ") + outcome.error);
    }
    appendLine(&text, outcome.output.isEmpty() ? QStringLiteral("(no output)") : outcome.output);
    return text;
}

QString timedOutText(int timeoutMs, const Handle &handle)
{
    return QSocTool::statusLine(QSocToolResultStatus::Dispatched)
           + QStringLiteral("Command timed out after %1ms but is STILL RUNNING.\n").arg(timeoutMs)
           + lastOutputBlock(handle)
           + QStringLiteral(
                 "Use bash_manage tool with %1=%2 to: check status, wait more, read output, "
                 "kill, or terminate.")
                 .arg(handle.idKey, handle.id);
}

QString stillRunningAfterAbortText(const Handle &handle)
{
    return QSocTool::statusLine(QSocToolResultStatus::Uncertain)
           + QStringLiteral("Abort requested but the command is STILL RUNNING.\n")
           + lastOutputBlock(handle)
           + QStringLiteral("Use bash_manage tool with %1=%2 to stop it.")
                 .arg(handle.idKey, handle.id);
}

QString abortedText()
{
    return QStringLiteral("Command aborted.");
}

QString signalName(int signal)
{
    static const QHash<int, QString> names{
        {1, QStringLiteral("HUP")},
        {2, QStringLiteral("INT")},
        {3, QStringLiteral("QUIT")},
        {6, QStringLiteral("ABRT")},
        {9, QStringLiteral("KILL")},
        {11, QStringLiteral("SEGV")},
        {13, QStringLiteral("PIPE")},
        {15, QStringLiteral("TERM")},
    };
    return names.value(signal, QString::number(signal));
}

namespace {

int positiveInt(const json &field, int fallback)
{
    if (!field.is_number_integer()) {
        return fallback;
    }
    if (field.is_number_unsigned()) {
        const auto value = field.get<quint64>();
        return value > 0 && value <= static_cast<quint64>(std::numeric_limits<int>::max())
                   ? static_cast<int>(value)
                   : fallback;
    }
    const auto value = field.get<qint64>();
    return value > 0 && value <= std::numeric_limits<int>::max() ? static_cast<int>(value)
                                                                 : fallback;
}

} // namespace

int timeoutArgument(const json &arguments, int fallback)
{
    for (const char *key : {"timeout", "timeout_ms"}) {
        const auto field = arguments.find(key);
        if (field != arguments.end() && field->is_number_integer()) {
            return positiveInt(*field, fallback);
        }
    }
    return fallback;
}

int maxLinesArgument(const json &arguments, int fallback)
{
    const auto field = arguments.find("max_lines");
    return field != arguments.end() ? positiveInt(*field, fallback) : fallback;
}

qint64 maxOutputArgument(const json &arguments, qint64 fallback)
{
    const auto field = arguments.find("max_output");
    if (field == arguments.end() || !field->is_number_integer()) {
        return fallback;
    }
    if (field->is_number_unsigned()) {
        const auto value = field->get<quint64>();
        return value > 0 && value <= static_cast<quint64>(std::numeric_limits<qint64>::max())
                   ? static_cast<qint64>(value)
                   : fallback;
    }
    const auto value = field->get<qint64>();
    return value > 0 ? value : fallback;
}

bool parseWaitTimeout(const json &arguments, int *timeoutMs, QString *error, int fallback)
{
    if (timeoutMs != nullptr) {
        *timeoutMs = fallback;
    }
    const auto field = arguments.find("timeout");
    if (field == arguments.end()) {
        return true;
    }
    if (!field->is_number_integer()) {
        if (error != nullptr) {
            *error = QStringLiteral("Error: timeout must be an integer");
        }
        return false;
    }
    if (field->is_number_unsigned()) {
        const auto value = field->get<quint64>();
        if (value > static_cast<quint64>(std::numeric_limits<int>::max())) {
            if (error != nullptr) {
                *error = QStringLiteral("Error: timeout exceeds the supported range");
            }
            return false;
        }
        if (value > 0 && timeoutMs != nullptr) {
            *timeoutMs = static_cast<int>(value);
        }
        return true;
    }
    const auto value = field->get<qint64>();
    if (value > std::numeric_limits<int>::max()) {
        if (error != nullptr) {
            *error = QStringLiteral("Error: timeout exceeds the supported range");
        }
        return false;
    }
    if (value > 0 && timeoutMs != nullptr) {
        *timeoutMs = static_cast<int>(value);
    }
    return true;
}

json bashSchema()
{
    return {
        {"type", "object"},
        {"properties",
         {{"command", {{"type", "string"}, {"description", "The bash command to execute"}}},
          {"timeout",
           {{"type", "integer"},
            {"description",
             "Timeout in milliseconds (default: 60000). "
             "On timeout, the command keeps running and can be managed via bash_manage tool."}}},
          {"working_directory",
           {{"type", "string"},
            {"description", "Working directory for the command (default: the working directory)"}}},
          {"background",
           {{"type", "boolean"},
            {"description",
             "Run in background (default: false). When true, returns an id immediately "
             "without waiting; manage via bash_manage tool."}}},
          {"max_output",
           {{"type", "integer"},
            {"description",
             "Cap on stdout+stderr bytes of a background or timed-out command "
             "(default: 5242880 = 5 MB). When its output grows past this, the command is "
             "killed and bash_manage reports why. Long output keeps its head and tail."}}}}},
        {"required", json::array({"command"})}};
}

json bashManageSchema(const char *idKey, const char *idType)
{
    return {
        {"type", "object"},
        {"properties",
         {{idKey,
           {{"type", idType}, {"description", "Id from a bash timeout or background response"}}},
          {"action",
           {{"type", "string"},
            {"enum", json::array({"status", "wait", "output", "kill", "terminate"})},
            {"description",
             "Action: status (check state), wait (wait more time), "
             "output (read the last max_lines lines), kill (force kill), "
             "terminate (graceful stop, then force kill after 5s)"}}},
          {"timeout",
           {{"type", "integer"},
            {"maximum", std::numeric_limits<int>::max()},
            {"description", "Additional wait time in ms for 'wait'; non-positive values use 60000"}}},
          {"max_lines",
           {{"type", "integer"},
            {"description", "Lines of output to return for 'output' (default 200)"}}}}},
        {"required", json::array({idKey, "action"})}};
}

void prepareProcessGroup(QProcess *process)
{
    if (process == nullptr) {
        return;
    }
#if defined(Q_OS_UNIX) && QT_VERSION >= 0x060000
#ifdef Q_OS_LINUX
    const bool  bindParentDeath = QCoreApplication::instance() != nullptr
                                  && QThread::currentThread()
                                         == QCoreApplication::instance()->thread();
    const pid_t parentPid       = bindParentDeath ? ::getpid() : -1;
    process->setChildProcessModifier([bindParentDeath, parentPid]() {
        if (::setpgid(0, 0) != 0) {
            ::_exit(127);
        }
        if (bindParentDeath && ::prctl(PR_SET_PDEATHSIG, SIGKILL) == 0 && ::getppid() != parentPid) {
            ::_exit(127);
        }
    });
#else
    process->setChildProcessModifier([]() {
        if (::setpgid(0, 0) != 0) {
            ::_exit(127);
        }
    });
#endif
#else
    Q_UNUSED(process);
#endif
}

bool processGroupRunning(const qint64 processGroupId)
{
#ifdef Q_OS_UNIX
    if (processGroupId <= 0) {
        return false;
    }
    errno = 0;
    return ::kill(-static_cast<pid_t>(processGroupId), 0) == 0 || errno == EPERM;
#else
    Q_UNUSED(processGroupId);
    return false;
#endif
}

bool terminateProcessGroup(const qint64 processGroupId)
{
#ifdef Q_OS_UNIX
    return processGroupId > 0 && ::kill(-static_cast<pid_t>(processGroupId), SIGTERM) == 0;
#else
    Q_UNUSED(processGroupId);
    return false;
#endif
}

bool killProcessGroup(const qint64 processGroupId)
{
#ifdef Q_OS_UNIX
    return processGroupId > 0 && ::kill(-static_cast<pid_t>(processGroupId), SIGKILL) == 0;
#else
    Q_UNUSED(processGroupId);
    return false;
#endif
}

} // namespace QSocShellCommand
