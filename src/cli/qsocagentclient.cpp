// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

/* TUI input and rendering for the daemon client. */

#include "agent/client/qsocagentdaemonclient.h"
#include "agent/client/qsocdaemonconnection.h"
#include "cli/qsocagentfocus.h"
#include "cli/qsocagentinputhistory.h"
#include "cli/qsocagenttaskmodel.h"
#include "cli/qsoccliworker.h"
#include "cli/qsoccommandcompletion.h"
#include "cli/qsocresourceformat.h"
#include "common/qsocinterrupt.h"
#include "common/qsocmessageauthority.h"
#include <QSocketNotifier>

#include "agent/protocol/qsocagentoptions.h"
#include "agent/protocol/qsocagentprotocol.h"
#include "agent/protocol/qsocagentruntimeevent.h"
#include "agent/protocol/qsocmessagemarkup.h"
#include "cli/qagenthistorysearch.h"
#include "cli/qagentinputmonitor.h"
#include "cli/qsocexternaleditor.h"
#include "cli/qsoctranscriptrenderer.h"
#include "cli/qsocturnstatus.h"
#include "cli/qterminalcapability.h"
#include "common/qsocconsole.h"
#include "tui/qtuicompositor.h"
#include "tui/qtuigraphics.h"
#include "tui/qtuilineinput.h"
#include "tui/qtuimenu.h"
#include "tui/qtuipathpicker.h"
#include "tui/qtuiscrollview.h"
#include "tui/qtuisecretprompt.h"
#include <QDir>
#include <QElapsedTimer>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QTimer>

#include <QCoreApplication>
#include <QEventLoop>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStringList>

#include <cmath>

#ifdef Q_OS_WIN
#include <windows.h>
#elif defined(Q_OS_UNIX)
#include <unistd.h>
#endif

using json = nlohmann::json;

namespace {

bool isKnownClientCommand(const QString &input, const QStringList &commandNames)
{
    if (input.isEmpty() || input.at(0).isSpace())
        return false;
    const bool singleLine = !input.contains(QLatin1Char('\n'))
                            && !input.contains(QLatin1Char('\r'));
    if (input.at(0) == QLatin1Char('!'))
        return singleLine;
    if (input.at(0) == QLatin1Char('#'))
        return singleLine && !input.startsWith(QStringLiteral("##"))
               && !input.startsWith(QStringLiteral("#!"));
    if (input.at(0) != QLatin1Char('/'))
        return false;
    qsizetype split = 0;
    while (split < input.size() && !input.at(split).isSpace())
        ++split;
    const QString cmd = input.left(split);
    if (cmd.size() <= 1 || cmd.indexOf(QLatin1Char('/'), 1) >= 0)
        return false;
    return commandNames.contains(cmd, Qt::CaseInsensitive);
}

} // namespace

/* ---------------------------------------------------------------------- */
/* The TUI client loop. */

bool QSocCliWorker::runAgentClientLoop(
    const QString &requestedSocket, const QSocAgentRuntimeOptions &options)
{
    const bool          singleQuery   = parser.isSet("query");
    const bool          resourcesOnly = parser.isSet("resources");
    QTerminalCapability termCap;
    if (!singleQuery && !resourcesOnly && !termCap.useEnhancedMode())
        return showError(
            1, QStringLiteral("Error: interactive terminal required. Use -q for a single query."));
    if (!singleQuery && !resourcesOnly && (termCap.columns() < 40 || termCap.rows() < 10))
        return showError(1, QStringLiteral("Error: terminal too small (minimum 40x10)."));

    QSocDaemonConnection connection(requestedSocket);
    if (!connection.start())
        return showError(1, connection.error());
    auto      &client            = connection.client();
    QString    resourceWorkspace = options.sshTarget.isEmpty()
                                           && QDir::isAbsolutePath(options.workspace)
                                       ? options.workspace
                                       : options.projectDirectory;
    const auto resourceParams    = [&](bool remote) {
        QJsonArray paths;
        if (!remote && QDir::isAbsolutePath(resourceWorkspace))
            paths.append(QDir::cleanPath(resourceWorkspace));
        return QJsonObject{{"paths", paths}};
    };
    if (resourcesOnly) {
        if (!client.hasCapability("resources"))
            return showError(1, "Resource queries are unsupported by this daemon.");
        const auto reply
            = client.request("resources", resourceParams(!options.sshTarget.isEmpty()), 3500);
        if (reply.contains("error"))
            return showError(1, reply.value("error").toString());
        const auto result = reply.value("result").toObject();
        if (result.value("scope") != "local_daemon" || !result.value("status").isString())
            return showError(1, "Invalid resource response from daemon.");
        QSocConsole::out() << QJsonDocument(result).toJson(QJsonDocument::Indented) << Qt::flush;
        const auto status = result.value("status").toString();
        exitCode          = status == "ok" || status == "partial" || status == "unknown" ? 0 : 1;
        return exitCode == 0;
    }
    if (!singleQuery)
        QTuiGraphics::probeTerminal();
    const auto displaySurface = [&] {
        if (singleQuery)
            return "none";
        switch (QTuiGraphics::protocol()) {
        case QTuiGraphics::Protocol::None:
            return "none";
        case QTuiGraphics::Protocol::Cells:
            return "cells";
        default:
            return "bitmap";
        }
    };
    QJsonObject params{
        {"display_surface", displaySurface()},
        {"table_charts", !singleQuery && QTuiCompositor::drawsTableCharts()},
        {"project_directory", options.projectDirectory},
        {"launch_directory", options.launchDirectory},
        {"client_program", options.clientProgram},
        {"project_name", options.projectName},
        {"workspace", options.workspace},
        {"ssh_target", options.sshTarget},
        {"single_query", singleQuery},
        {"resume_session_id", options.resumeSessionId},
        {"continue_latest_session", options.continueLatestSession},
        {"max_context_tokens", options.maxContextTokens},
        {"max_turns", options.maxTurns},
        {"temperature", options.temperature},
        {"effort_level", options.effortLevel},
        {"tool_presentation", options.toolPresentation},
        {"streaming", options.streaming},
        {"streaming_from_config", options.streamingFromConfig},
        {"verbose", options.verbose},
        {"single_query", singleQuery}};

    QTuiCompositor     compositor;
    auto              &statusBarWidget = compositor.statusBar();
    auto              &inputWidget     = compositor.inputLine();
    QAgentInputMonitor inputMonitor;
    inputMonitor.setAtomicPattern(
        QRegularExpression(QStringLiteral(R"(\[Pasted text #\d+(?: \+\d+ lines)?\])")));
    QEventLoop  mainLoop;
    bool        daemonLost = false;
    bool        closing    = false;
    bool        running    = false;
    QJsonObject interruptTarget;
    qint64      activeOperation    = -1;
    qint64      interruptRequestId = 0;
    qint64      turnRequestId      = 0;
    QTimer      taskTimer;
    QTimer      interruptDeadline;
    interruptDeadline.setSingleShot(true);
    bool   planMode          = false;
    bool   remoteWorkspace   = !options.sshTarget.isEmpty();
    qint64 resourceRequestId = 0;
    QTimer resourceDeadline;
    resourceDeadline.setSingleShot(true);
    QString               resumeHint;
    QSocCommandCompletion completions;
    bool                  queryStreamed = false;
    QSocAgentInputHistory inputHistory;
    QStringList           history;
    QString               ghost;
    QString               idleStatus      = QStringLiteral("Ready");
    const auto            clearSuggestion = [&] {
        ghost.clear();
        inputWidget.setGhostText({});
    };
    QString             searchDraft;
    QString             searchResult;
    QAgentHistorySearch historySearch(history);
    int                 historyPosition = 0;
    QString             draft;
    QString             commandPrefix;
    qint64              completionRequestId = 0;
    bool                completeOnReply     = false;
    QString             completionQuery;
    int                 completionStart = -1;
    QTimer              completionTimer;
    completionTimer.setSingleShot(true);
    const auto hideCompletion = [&] {
        completionTimer.stop();
        commandPrefix.clear();
        completionRequestId = 0;
        completeOnReply     = false;
        compositor.completionPopup().setVisible(false);
        inputMonitor.setSubmitBlocked(false);
        completionStart = -1;
    };

    const auto showHistoryMatch = [&] {
        const auto query = inputMonitor.getInputBuffer();
        const auto match = historySearch.findNext(query);
        searchResult     = match.index < 0 ? searchDraft : match.text;
        inputWidget.setSearchMode(true, query, match.text, match.index < 0);
        compositor.invalidate();
    };
    const auto finishHistorySearch = [&](const QString &text) {
        inputWidget.setSearchMode(false, {}, {}, false);
        inputMonitor.setSubmitBlocked(false);
        inputMonitor.setInputBuffer(text);
    };

    QSocTranscriptRenderer renderer(compositor);
    QElapsedTimer          lastInterrupt;
    QSocAgentFocus         focus(
        compositor,
        renderer,
        [&](const QString &method, const QJsonObject &values) {
            return client.request(method, values, 2000);
        },
        QSocAgentFocus::supports(client.greeting()));
    const auto send = [&](const QString &method, const QJsonObject &values = QJsonObject()) {
        const auto id = client.nextId();
        client.send({{"id", id}, {"method", method}, {"params", values}});
        return id;
    };
    const auto dismissInterrupt = [&] {
        interruptDeadline.stop();
        interruptRequestId = 0;
        if (compositor.taskOverlay().mode() == QTuiTaskOverlay::Mode::ConfirmInterrupt)
            compositor.taskOverlay().close();
        interruptTarget = {};
    };
    connect(&compositor.taskOverlay(), &QTuiTaskOverlay::interruptConfirmed, &client, [&] {
        if (running || interruptTarget.contains("operation"))
            send("abort", interruptTarget);
        interruptTarget = {};
    });
    const auto consumeQueryInterrupt = [&] {
        const int edges = QSocInterrupt::drainSignalPipe();
        for (int i = 0; i < edges; ++i) {
            send("abort");
            if (lastInterrupt.isValid() && lastInterrupt.elapsed() < 2000)
                client.disconnectFromDaemon();
            lastInterrupt.start();
        }
    };
#ifdef Q_OS_WIN
    QTimer interruptTimer;
    if (singleQuery && QSocInterrupt::handlerReady()) {
        connect(&interruptTimer, &QTimer::timeout, &client, consumeQueryInterrupt);
        interruptTimer.start(20);
    }
#else
    std::unique_ptr<QSocketNotifier> interrupt;
    if (singleQuery && QSocInterrupt::handlerReady() && QSocInterrupt::signalReadFd() >= 0) {
        interrupt
            = std::make_unique<QSocketNotifier>(QSocInterrupt::signalReadFd(), QSocketNotifier::Read);
        connect(interrupt.get(), &QSocketNotifier::activated, &client, consumeQueryInterrupt);
    }
#endif
    connect(&client, &QSocAgentDaemonClient::disconnected, &mainLoop, [&] {
        daemonLost = !closing;
        mainLoop.quit();
    });
    const auto applySnapshot = [&](const QJsonObject &state) {
        if (state.isEmpty())
            return;
        if (state.contains("messages"))
            focus.leave();
        if (state.contains("commands")) {
            auto &commandNames = completions.commands;
            commandNames.clear();
            for (const auto &value : state.value("commands").toArray())
                commandNames.append(value.toString());
            commandNames.append("/figures");
            commandNames.append("/details");
            commandNames.append("/quit");
            if (client.hasCapability("resources") && !commandNames.contains("/resources"))
                commandNames.append("/resources");
            commandNames.removeDuplicates();
        }
        completions.model = state.value("model").toString();
        if (state.contains("model_names")) {
            completions.models.names = state.value("model_names").toObject();
            completions.models.warnings.clear();
            for (const auto &warning : state.value("model_warnings").toArray())
                completions.models.warnings.append(warning.toString());
        }
        if (state.contains("resume_command"))
            resumeHint = state.value("resume_command").toString();
        const auto model
            = completions.models.label(completions.model, state.value("model_name").toString());
        focus.setMainTitle(QStringLiteral("QSoC Agent · ") + model);
        statusBarWidget.setModel(model);
        completions.effort = state.value("effort").toString();
        statusBarWidget.setEffortLevel(completions.effort);
        if (state.value("effort_levels").isArray()) {
            completions.levels.clear();
            for (const auto &value : state.value("effort_levels").toArray())
                completions.levels.append(value.toString());
        }
        planMode = state.value("plan_mode").toBool();
        statusBarWidget.setPlanMode(planMode);
        const QString remote = state.value("remote").toString();
        remoteWorkspace      = !remote.isEmpty();
        const auto cwd       = state.value("cwd").toString();
        if (!remoteWorkspace && QDir::isAbsolutePath(cwd))
            resourceWorkspace = cwd;
        statusBarWidget.setRemoteState(remote, !remote.isEmpty());
        if (state.contains("messages")) {
            const auto messages = json::parse(QJsonDocument(state.value("messages").toArray())
                                                  .toJson(QJsonDocument::Compact)
                                                  .toStdString());
            renderer.replaceHistory(messages);
            history.clear();
            for (const auto &message : messages) {
                if (const auto shell = QSocShellCommandMessage::parse(message))
                    history.append(QLatin1Char('!') + shell->command);
                else if (
                    QSocMessageAuthority::isUserRequest(message) && message.contains("content")
                    && message["content"].is_string())
                    history.append(QString::fromStdString(message["content"].get<std::string>()));
            }
            historyPosition = history.size();
        }
        compositor.invalidate();
    };
    const auto handleInteraction = [&](const QSocAgentRuntimeEvent &event) {
        if (!event.json.is_object())
            return;
        const auto data
            = QJsonDocument::fromJson(QByteArray::fromStdString(event.json.dump())).object();
        QJsonObject answer{{"request_id", data.value("request_id")}, {"canceled", true}};
        if (singleQuery) {
            send("answer", answer);
            return;
        }
        dismissInterrupt();
        clearSuggestion();
        statusBarWidget.setStatus(QStringLiteral("Waiting for input"));
        compositor.render();
        inputMonitor.stop();
        const QString type = data.value("type").toString();
        if (type == "secret" || type == "edit") {
            compositor.pause();
            QString text, error;
            if (type == "secret") {
                text = QTuiSecretPrompt::exec(event.text);
                answer.insert("canceled", text.isEmpty());
            } else {
                answer.insert("canceled", !QSocExternalEditor::editText(event.text, text, error));
                answer.insert("error", error);
            }
            answer.insert("text", text);
            compositor.resume();
        } else if (type == "directory") {
            QTuiPathPicker picker;
            picker.setTitle(event.text);
            picker.setStartPath(data.value("start").toString());
            picker.setHomePath(data.value("home").toString());
            QString listError;
            picker.setListDirs([&](const QString &path) {
                const auto response = client.request("list_dirs", {{"path", path}});
                const auto result   = response.value("result").toObject();
                listError = response.value("error").toString(result.value("error").toString());
                QStringList dirs;
                for (const auto &value : result.value("directories").toArray())
                    dirs.append(value.toString());
                return dirs;
            });
            picker.setListError([&] { return listError; });
            const QString selected = picker.exec();
            answer.insert("text", selected);
            answer.insert("canceled", selected.isEmpty());
        } else {
            QTuiMenu menu;
            menu.setTitle(type == "plan" ? QStringLiteral("Approve this plan?") : event.text);
            QList<QTuiMenu::MenuItem> items;
            const auto                rows = data.value("options").toArray();
            for (const auto &row : rows) {
                const auto object = row.toObject();
                items.append(
                    {object.value("label").toString(),
                     object.value("description").toString(),
                     object.value("marked").toBool()});
            }
            if (type == "plan") {
                compositor.printContent(event.text + "\n");
                compositor.contentView().scrollToBottom();
                menu.setHighlight(1);
                items = {{"Approve & execute", {}, false}, {"Keep planning", {}, false}};
            } else if (type == "ask")
                items.append({"Other…", "Type an answer", false});
            menu.setItems(items);
            menu.setSearchable(type == "menu");
            if (type == "plan")
                compositor.render(menu.lineCount());
            const int index = menu.exec();
            answer.insert("index", index);
            answer.insert("canceled", index < 0);
            if (type == "plan")
                answer.insert("approved", index == 0);
            else if (type == "ask" && index >= 0) {
                if (index < rows.size())
                    answer.insert("choice", items[index].label);
                else {
                    compositor.pause();
                    const auto text = QTuiLineInput::exec("Your answer: ");
                    answer.insert("text", text);
                    answer.insert("canceled", text.isEmpty());
                    compositor.resume();
                }
            }
        }
        send("answer", answer);
        statusBarWidget.setStatus(running ? QStringLiteral("Reasoning") : idleStatus);
        statusBarWidget.resetProgress();
        inputMonitor.resetEscState();
        inputMonitor.start(!singleQuery);
        compositor.invalidate();
        compositor.render();
    };
    connect(
        &client,
        &QSocAgentDaemonClient::eventReceived,
        &compositor,
        [&](const QSocAgentRuntimeEvent &event) {
            if (event.kind == QSocAgentRuntimeEvent::Kind::AskUser) {
                handleInteraction(event);
                return;
            }
            using Kind = QSocAgentRuntimeEvent::Kind;
            if (singleQuery) {
                if (event.kind == Kind::ContentChunk || event.kind == Kind::ReasoningChunk
                    || (queryStreamed
                        && (event.kind == Kind::Retrying || event.kind == Kind::RunComplete))) {
                    renderer.apply(event);
                    queryStreamed = event.kind != Kind::Retrying;
                    if (!queryStreamed)
                        compositor.clearTranscript();
                } else if (event.kind == Kind::Output) {
                    QSocConsole::out() << event.text << Qt::flush;
                }
                return;
            }
            if (event.kind == Kind::UserMessage || event.kind == Kind::Status) {
                activeOperation = event.json.is_object() ? event.json.value("operation", qint64(-1))
                                                         : -1;
            }
            focus.route(event);
            switch (event.kind) {
            case QSocAgentRuntimeEvent::Kind::ContentChunk:
            case QSocAgentRuntimeEvent::Kind::ReasoningChunk:
            case QSocAgentRuntimeEvent::Kind::ToolOutput:
            case QSocAgentRuntimeEvent::Kind::ToolFinished:
                statusBarWidget.resetProgress();
                if (event.kind == QSocAgentRuntimeEvent::Kind::ContentChunk)
                    statusBarWidget.setStatus(QStringLiteral("Responding"));
                else if (event.kind != QSocAgentRuntimeEvent::Kind::ToolOutput)
                    statusBarWidget.setStatus(QStringLiteral("Reasoning"));
                compositor.render();
                break;
            case QSocAgentRuntimeEvent::Kind::Output:
            case QSocAgentRuntimeEvent::Kind::TaskNotification:
                compositor.render();
                break;
            case QSocAgentRuntimeEvent::Kind::SessionStarted:
            case QSocAgentRuntimeEvent::Kind::SessionCleared:
                idleStatus = QStringLiteral("Ready");
                clearSuggestion();
                compositor.render();
                break;
            case QSocAgentRuntimeEvent::Kind::ToolStarted:
                statusBarWidget.toolCalled(event.secondary, renderer.pendingToolDetail(event.callId));
                compositor.render();
                break;
            case QSocAgentRuntimeEvent::Kind::RunComplete:
            case QSocAgentRuntimeEvent::Kind::RunError:
            case QSocAgentRuntimeEvent::Kind::RunAborted:
                activeOperation = -1;
                dismissInterrupt();
                idleStatus = event.kind == QSocAgentRuntimeEvent::Kind::RunError
                                 ? QStringLiteral("Turn failed")
                             : event.kind == QSocAgentRuntimeEvent::Kind::RunAborted
                                 ? QStringLiteral("Turn stopped")
                                 : QStringLiteral("Turn finished");
                statusBarWidget.stopTimers();
                statusBarWidget.setStatus(idleStatus);
                compositor.render();
                break;
            case QSocAgentRuntimeEvent::Kind::UserStatusLine:
                statusBarWidget.setUserLine(event.text);
                compositor.invalidate();
                break;
            case QSocAgentRuntimeEvent::Kind::InputPrediction:
                if (!running && !inputWidget.isSearchMode() && !focus.active()
                    && inputMonitor.getInputBuffer().isEmpty()
                    && compositor.currentFocus() == QTuiCompositor::FocusOwner::Input) {
                    ghost = event.text;
                    inputWidget.setGhostText(ghost);
                    compositor.invalidate();
                }
                break;
            case QSocAgentRuntimeEvent::Kind::Retrying:
                statusBarWidget.resetProgress();
                statusBarWidget.setStatus(
                    QSocTurnStatus::retry(event.attempt, event.maxAttempts, event.text));
                compositor.invalidate();
                break;
            case QSocAgentRuntimeEvent::Kind::QueuedRequest:
                compositor.queuedList().addRequest(event.text);
                compositor.invalidate();
                break;
            case QSocAgentRuntimeEvent::Kind::UserMessage:
                dismissInterrupt();
                compositor.render();
                break;
            case QSocAgentRuntimeEvent::Kind::ProcessingQueued:
                compositor.queuedList().removeRequest(event.text);
                compositor.invalidate();
                break;
            case QSocAgentRuntimeEvent::Kind::Status:
                running = event.text != "Ready";
                if (!running) {
                    activeOperation = -1;
                    dismissInterrupt();
                }
                if (running) {
                    clearSuggestion();
                    statusBarWidget.startTimers(event.text == "Reasoning");
                } else {
                    statusBarWidget.stopTimers();
                }
                statusBarWidget.setStatus(running ? event.text : idleStatus);
                compositor.render();
                break;
            case QSocAgentRuntimeEvent::Kind::Tokens:
                statusBarWidget.updateTokens(event.inputTokens, event.outputTokens);
                compositor.render();
                break;
            case QSocAgentRuntimeEvent::Kind::ContextUsage:
                statusBarWidget
                    .setContextUsage(event.usedTokens, event.maxTokens, event.threshold, event.flag);
                compositor.render();
                break;
            case QSocAgentRuntimeEvent::Kind::SessionResumed:
                idleStatus = QStringLiteral("Ready");
                clearSuggestion();
                if (event.json.is_object() && event.json.contains("messages")
                    && event.json.contains("input") && event.json["input"].is_string())
                    inputMonitor.setInputBuffer(
                        QString::fromStdString(event.json["input"].get<std::string>()));
                compositor.render();
                break;
            case QSocAgentRuntimeEvent::Kind::ModelChanged: {
                completions.model = event.text;
                const auto label  = completions.models.label(event.text, event.secondary);
                focus.setMainTitle(QStringLiteral("QSoC Agent · ") + label);
                statusBarWidget.setModel(label);
                if (event.json.is_object() && event.json.contains("effort_levels")
                    && event.json.at("effort_levels").is_array()) {
                    completions.levels.clear();
                    for (const auto &value : event.json.at("effort_levels")) {
                        if (value.is_string())
                            completions.levels.append(
                                QString::fromStdString(value.get<std::string>()));
                    }
                    completions.effort = QString::fromStdString(
                        event.json.value("effort", std::string()));
                    statusBarWidget.setEffortLevel(completions.effort);
                }
                compositor.render();
                break;
            }
            case QSocAgentRuntimeEvent::Kind::EffortChanged:
                completions.effort = event.text;
                statusBarWidget.setEffortLevel(completions.effort);
                compositor.render();
                break;
            case QSocAgentRuntimeEvent::Kind::PlanModeChanged:
                planMode = event.flag;
                statusBarWidget.setPlanMode(event.flag);
                compositor.render();
                break;
            case QSocAgentRuntimeEvent::Kind::WorkingDirChanged:
                if (!remoteWorkspace && QDir::isAbsolutePath(event.text))
                    resourceWorkspace = event.text;
                break;
            case QSocAgentRuntimeEvent::Kind::RemoteChanged:
                remoteWorkspace = !event.text.isEmpty();
                statusBarWidget.setRemoteState(event.text, event.flag);
                compositor.render();
                break;
            default:
                /* Unknown kinds are ignored, not fatal. */
                break;
            }
        });
    if (!singleQuery) {
        inputWidget.setPlaceholder(QStringLiteral("Type a prompt, /command, or !shell"));
        compositor.topBanner().setIntro({"QSoC Agent", "Type 'exit' to exit, '/help' for commands"});
        statusBarWidget.setStatus("Starting");
        compositor.start();
    }
    const auto cleanup = qScopeGuard([&] {
        closing = true;
        inputMonitor.stop();
        compositor.stop();
        client.disconnectFromDaemon();
    });
    const auto fail    = [&](const QString &message) {
        inputMonitor.stop();
        compositor.stop();
        return showError(1, message);
    };
    const auto opened     = client.request("open", params, 0);
    const auto openResult = opened.value("result").toObject();
    if (opened.contains("error") || !openResult.value("ok").toBool())
        return fail(opened.value("error").toString(openResult.value("error").toString()));
    const auto initialState = openResult.value("snapshot").toObject();
    applySnapshot(initialState);
    if (!singleQuery && !initialState.value("messages").toArray().isEmpty()) {
        compositor.dismissTopBanner();
        compositor.contentView().scrollToBottom();
    }
    if (singleQuery) {
        // The runtime sends exactly the same events as interactive mode; render
        // once for redirected output and report early/persistence errors too.
        compositor.clearTranscript();
        connect(&inputMonitor, &QAgentInputMonitor::escPressed, &client, [&] { send("abort"); });
        connect(&inputMonitor, &QAgentInputMonitor::ctrlCPressed, &client, [&] { send("abort"); });
        connect(&inputMonitor, &QAgentInputMonitor::inputReady, &client, [&](const QString &text) {
            send("turn", {{"input", text}});
        });
        if (termCap.useEnhancedMode())
            inputMonitor.start(!singleQuery);
        const auto reply  = client.request("turn", {{"input", parser.value("query")}}, 0);
        const auto result = reply.value("result").toObject();
        if (reply.contains("error") || result.value("error").toBool())
            return fail(reply.value("error").toString(result.value("error_text").toString()));
        if (result.value("aborted").toBool())
            return showInfo(
                0,
                result.value("stop_notice").toString().isEmpty()
                    ? QStringLiteral("(interrupted)")
                    : result.value("stop_notice").toString());
        if (result.contains("persisted") && !result.value("persisted").toBool())
            return fail("Session persistence failed.");
        if (queryStreamed) {
            compositor.finishStream();
            QString content = compositor.contentView().toAnsi(
                qMax(20, compositor.getTerminalWidth() - 1));
            content.replace(QLatin1Char('\n'), QStringLiteral("\r\n"));
            QSocConsole::out() << content;
            if (!content.endsWith('\n'))
                QSocConsole::out() << "\r\n";
            QSocConsole::out().flush();
            return true;
        }
        return showInfo(0, result.value("final_text").toString());
    }
    if (options.resumeSessionId == "-") {
        const auto reply = client.request("command", {{"input", "/resume"}}, 0);
        applySnapshot(reply.value("result").toObject().value("snapshot").toObject());
    }
    const auto savedHistory = inputHistory.load(options.projectDirectory);
    if (!savedHistory.isEmpty())
        history = savedHistory;
    historyPosition = history.size();
    statusBarWidget.setStatus("Ready");
    connect(&interruptDeadline, &QTimer::timeout, &compositor, [&] {
        interruptRequestId = 0;
        compositor.printContent("Interrupt check timed out. No interrupt sent.\n");
        compositor.render();
    });
    connect(&resourceDeadline, &QTimer::timeout, &compositor, [&] {
        compositor.printContent("Resource query timed out. A reply is still pending.\n");
        compositor.render();
    });
    connect(&client, &QSocAgentDaemonClient::replyReceived, &compositor, [&](const QJsonObject &reply) {
        const auto replyId = reply.value("id").toInteger();
        if (interruptRequestId && replyId == interruptRequestId) {
            dismissInterrupt();
            const auto target = reply.value("result").toObject();
            if (reply.contains("error") || target.value("operation").toInteger(-1) < 0) {
                compositor.printContent("Cannot verify the current operation. No interrupt sent.\n");
            } else if (target.value("running").toBool() && running) {
                interruptTarget.insert("operation", target.value("operation"));
                compositor.taskOverlay().confirmInterrupt(
                    target.value("deferred").toBool() || compositor.queuedList().lineCount() > 0);
            }
            compositor.render();
            return;
        }
        if (resourceRequestId && replyId == resourceRequestId) {
            resourceRequestId = 0;
            resourceDeadline.stop();
            const auto result = reply.value("result").toObject();
            if (reply.contains("error"))
                compositor.printContent("Resources: " + reply.value("error").toString() + "\n");
            else if (result.value("scope") != "local_daemon")
                compositor.printContent("Invalid resource response from daemon.\n");
            else
                compositor.printContent(
                    QSocResourceFormat::summary(result, client.daemonProcessId()));
            compositor.render();
            return;
        }
        if (reply.contains("error"))
            compositor.printContent("Error: " + reply.value("error").toString() + "\n");
        const auto result = reply.value("result").toObject();
        if (result.contains("items") && result.contains("query")) {
            if (!completionRequestId || completionRequestId != replyId)
                return;
            completionRequestId = 0;
            QStringList items, possible;
            for (const auto &value : result.value("items").toArray()) {
                const auto path = value.toString();
                if (QSocCommandCompletion::suggestFile(completionQuery, path))
                    items.append(path);
                else if (completeOnReply)
                    possible.append(path);
            }
            if (completeOnReply && items.size() == 1) {
                inputMonitor.insertCompletion(completionStart, items.first());
                return;
            }
            if (items.isEmpty())
                items = possible;
            auto &popup = compositor.completionPopup();
            popup.setTitle("@file");
            popup.setItems(items, completionQuery);
            popup.setVisible(!items.isEmpty());
            inputMonitor.setSubmitBlocked(!items.isEmpty());
            compositor.invalidate();
            return;
        }
        if (result.value("error").toBool() && !result.value("error_shown").toBool())
            compositor.printContent("Error: " + result.value("error_text").toString() + "\n");
        if (result.contains("handled") && !result.value("handled").toBool())
            compositor.printContent("Unknown command. Type /help for commands.\n");
        if (result.contains("persisted") && !result.value("persisted").toBool())
            compositor.printContent("Session persistence failed.\n");
        applySnapshot(result.value("snapshot").toObject());
        if ((reply.contains("error") && turnRequestId && replyId == turnRequestId)
            || result.contains("handled") || result.contains("final_text")) {
            turnRequestId   = 0;
            activeOperation = -1;
            running         = false;
            dismissInterrupt();
            if (reply.contains("error"))
                idleStatus = QStringLiteral("Request failed");
            else if (result.contains("final_text"))
                idleStatus = QSocTurnStatus::outcome(result);
            statusBarWidget.setStatus(idleStatus);
            statusBarWidget.stopTimers();
            taskTimer.start(0);
        }
        compositor.render();
    });
    const auto showCommands = [&](const QString &text, bool requested) {
        const auto command = completions.complete(text, requested);
        if (command.labels.isEmpty())
            return false;
        commandPrefix = command.prefix;
        auto &popup   = compositor.completionPopup();
        popup.setTitle(command.title);
        popup.setItems(command.labels, text.mid(commandPrefix.size()), command.replacements);
        popup.setHighlight(command.highlight);
        popup.setSubmitOnEnter(command.submitOnEnter);
        popup.setVisible(true);
        inputMonitor.setSubmitBlocked(true);
        return true;
    };
    connect(&inputMonitor, &QAgentInputMonitor::inputChanged, &compositor, [&](const QString &text) {
        if (inputWidget.isSearchMode()) {
            historySearch.rewind();
            showHistoryMatch();
            return;
        }
        clearSuggestion();
        inputWidget.setText(text);
        inputWidget.setCursorPos(inputMonitor.getCursorPos());
        hideCompletion();
        const QString prefix = text.left(inputMonitor.getCursorPos());
        if (prefix != text || !showCommands(text, false)) {
            static const QRegularExpression reference(QStringLiteral(R"((?:^|\s)@([^\s@]*)$)"));
            const auto                      match = reference.match(prefix);
            if (match.hasMatch() && (prefix == text || text.at(prefix.size()).isSpace())) {
                completionStart = match.capturedStart(1) - 1;
                completionQuery = match.captured(1);
                if (text == "@" || completionQuery.size() >= 3)
                    completionTimer.start(100);
            }
        }
        compositor.invalidate();
    });
    connect(&completionTimer, &QTimer::timeout, &client, [&] {
        completionRequestId = send("complete", {{"query", completionQuery}});
    });
    const auto acceptCompletion = [&](int key) {
        if (inputWidget.isSearchMode()) {
            finishHistorySearch(searchResult);
            return;
        }
        const auto &popup = compositor.completionPopup();
        if (!popup.lineCount())
            return;
        if (completionStart >= 0) {
            inputMonitor.insertCompletion(completionStart, popup.replacement());
            return;
        }
        const bool submit = key == 'E' && popup.submitsOnEnter();
        inputMonitor.setInputBuffer(commandPrefix + popup.replacement());
        if (submit)
            inputMonitor.submitNow();
    };
    connect(&inputMonitor, &QAgentInputMonitor::submitBlockedKey, &inputMonitor, acceptCompletion);
    connect(
        &inputMonitor, &QAgentInputMonitor::pastedReceived, &inputMonitor, [&](const QString &text) {
            if (compositor.taskOverlay().mode() == QTuiTaskOverlay::Mode::Hidden)
                inputMonitor.insertText(inputHistory.paste(text));
        });
    connect(&inputMonitor, &QAgentInputMonitor::inputReady, &inputMonitor, [&](const QString &text) {
        if (inputWidget.isSearchMode()) {
            finishHistorySearch(searchResult);
            return;
        }
        const QString trimmed = text.trimmed();
        if (trimmed.isEmpty())
            return;
        const bool leadingSpace = !text.isEmpty() && text.at(0).isSpace();
        if ((!leadingSpace && (trimmed == "/exit" || trimmed == "/quit")) || trimmed == "exit"
            || trimmed == "quit") {
            closing = true;
            mainLoop.quit();
            return;
        }
        if (!leadingSpace && trimmed.compare("/model", Qt::CaseInsensitive) == 0
            && !completions.models.names.isEmpty()) {
            for (const auto &warning : std::as_const(completions.models.warnings))
                compositor.printContent(warning + "\n");
            inputMonitor.setInputBuffer("/model ");
            return;
        }
        if (!leadingSpace && trimmed.compare("/effort", Qt::CaseInsensitive) == 0
            && !completions.levels.isEmpty()) {
            inputMonitor.setInputBuffer("/effort ");
            return;
        }
        if (!leadingSpace
            && (trimmed == "/details" || trimmed == "/details on" || trimmed == "/details off")) {
            hideCompletion();
            if (trimmed == "/details")
                compositor.contentView().toggleToolDetails();
            else {
                const bool visible = trimmed == "/details on";
                compositor.contentView().setToolDetailsVisible(visible);
                statusBarWidget.setDetailsVisible(visible);
            }
            compositor.invalidate();
            compositor.render();
            return;
        }
        if (!leadingSpace && trimmed == "/figures") {
            hideCompletion();
            compositor.dismissTopBanner();
            const auto figures = compositor.contentView().figures();
            if (figures.isEmpty()) {
                compositor.printContent("No figures in this session.\n");
            } else {
                QTuiMenu                  menu;
                QList<QTuiMenu::MenuItem> items;
                for (const auto &figure : figures)
                    items.append({figure.second, {}, false});
                menu.setTitle(QStringLiteral("Figures"));
                menu.setItems(items);
                menu.setSearchable(true);
                menu.setHighlight(int(items.size()) - 1);
                const int index = menu.exec();
                if (index >= 0)
                    compositor.contentView().revealBlock(figures[index].first);
                inputMonitor.resetEscState();
                inputMonitor.start(!singleQuery);
            }
            compositor.invalidate();
            compositor.render();
            return;
        }
        static const QRegularExpression resourceCommand(QStringLiteral(R"(^/resources(?:\s|$))"));
        if (!leadingSpace && resourceCommand.match(trimmed).hasMatch()) {
            hideCompletion();
            compositor.dismissTopBanner();
            if (trimmed != "/resources")
                compositor.printContent("Usage: /resources\n");
            else if (!client.hasCapability("resources"))
                compositor.printContent("Resource queries are unsupported by this daemon.\n");
            else if (resourceRequestId)
                compositor.printContent("A resource query is already pending.\n");
            else {
                resourceRequestId = client.nextId();
                resourceDeadline.start(3500);
                client.send(
                    {{"id", resourceRequestId},
                     {"method", "resources"},
                     {"params", resourceParams(remoteWorkspace)}});
            }
            compositor.render();
            return;
        }
        if (history.isEmpty() || history.last() != text)
            history.append(text);
        inputHistory.append(
            text,
            options.projectDirectory,
            options.sshTarget.isEmpty() ? "local" : options.sshTarget);
        historyPosition = history.size();
        compositor.dismissTopBanner();
        const QString expanded = inputHistory.expand(text);
        const bool    command  = isKnownClientCommand(expanded, completions.commands);
        if (focus.active() && !command) {
            statusBarWidget.setStatus(focus.send(expanded));
            compositor.render();
            return;
        }
        clearSuggestion();
        if (!running) {
            statusBarWidget.setStatus(QStringLiteral("Reasoning"));
            statusBarWidget.startTimers();
        }
        qint64 submitted = 0;
        if (client.hasCapability("submit")) {
            submitted = send("submit", {{"input", expanded}});
        } else {
            /* Legacy daemon fallback: echo recognized `/` or `#` commands locally. */
            if (command && !expanded.startsWith(QLatin1Char('!'))) {
                QSocAgentRuntimeEvent echo;
                echo.kind = QSocAgentRuntimeEvent::Kind::UserMessage;
                echo.text = text;
                renderer.apply(echo);
            }
            submitted = send(command ? "command" : "turn", {{"input", expanded}});
        }
        if (!running)
            turnRequestId = submitted;
        running = true;
        compositor.render();
    });
    const auto escape = [&] {
        auto &overlay = compositor.taskOverlay();
        if (interruptRequestId) {
            dismissInterrupt();
        } else if (overlay.mode() != QTuiTaskOverlay::Mode::Hidden) {
            overlay.handleKey(Qt::Key_Escape, false);
        } else if (inputWidget.isSearchMode()) {
            finishHistorySearch(searchDraft);
        } else if (
            compositor.completionPopup().isVisible() || completionTimer.isActive()
            || completionRequestId) {
            const auto buffer = inputMonitor.getInputBuffer();
            hideCompletion();
            if (buffer == "/model " || buffer == "/effort ")
                inputMonitor.setInputBuffer({});
            compositor.invalidate();
        } else if (!focus.escape()) {
            if (!running)
                return false;
            dismissInterrupt();
            hideCompletion();
            if (activeOperation >= 0) {
                interruptTarget.insert("operation", activeOperation);
                overlay.confirmInterrupt(compositor.queuedList().lineCount() > 0);
            } else if (client.hasCapability("interrupt_confirmation")) {
                interruptRequestId = send("interrupt_state");
                interruptDeadline.start(3000);
            } else {
                overlay.confirmInterrupt(compositor.queuedList().lineCount() > 0);
            }
        }
        compositor.render();
        return true;
    };
    connect(&inputMonitor, &QAgentInputMonitor::escEscPressed, &inputMonitor, [&] {
        if (!running && !focus.active() && !inputWidget.isSearchMode()
            && compositor.taskOverlay().mode() == QTuiTaskOverlay::Mode::Hidden
            && !compositor.completionPopup().isVisible() && inputMonitor.getInputBuffer().isEmpty())
            send("command", {{"input", "/rewind"}});
    });
    connect(&inputMonitor, &QAgentInputMonitor::ctrlCPressed, &inputMonitor, [&](bool hadInput) {
        if (focus.interrupt(hadInput)) {
            compositor.render();
            return;
        }
        if (lastInterrupt.isValid() && lastInterrupt.elapsed() < 2000) {
            closing = true;
            mainLoop.quit();
            return;
        }
        lastInterrupt.start();
        if (running)
            send("abort");
        else if (!hadInput) {
            closing = true;
            mainLoop.quit();
        }
    });
    connect(&inputMonitor, &QAgentInputMonitor::arrowKey, &inputMonitor, [&](int key) {
        if (compositor.taskOverlay().mode() != QTuiTaskOverlay::Mode::Hidden) {
            compositor.taskOverlay().handleKey(
                key == 'A'   ? Qt::Key_Up
                : key == 'B' ? Qt::Key_Down
                : key == 'C' ? Qt::Key_Right
                             : Qt::Key_Left,
                false);
            return;
        }
        if (inputWidget.isSearchMode() || (key != 'A' && key != 'B'))
            return;
        if (compositor.completionPopup().isVisible()) {
            compositor.completionPopup().moveHighlight(key == 'A' ? -1 : 1);
            compositor.invalidate();
            return;
        }
        if (historyPosition == history.size())
            draft = inputMonitor.getInputBuffer();
        historyPosition = qBound(0, historyPosition + (key == 'A' ? -1 : 1), int(history.size()));
        inputMonitor.setInputBuffer(
            historyPosition == history.size() ? draft : history[historyPosition]);
    });
    connect(&inputMonitor, &QAgentInputMonitor::historySearchRequested, &inputMonitor, [&] {
        if (!inputWidget.isSearchMode()) {
            searchDraft = inputMonitor.getInputBuffer();
            historySearch.reset();
            hideCompletion();
            inputMonitor.setSubmitBlocked(true);
        }
        showHistoryMatch();
    });
    connect(&inputMonitor, &QAgentInputMonitor::externalEditorRequested, &inputMonitor, [&] {
        inputMonitor.stop();
        compositor.pause();
        QString    result, error;
        const bool ok = QSocExternalEditor::editText(
            inputHistory.expand(inputMonitor.getInputBuffer()), result, error);
        compositor.resume();
        inputMonitor.start(!singleQuery);
        if (ok)
            inputMonitor.setInputBuffer(result);
        else
            compositor.printContent(error + "\n");
    });
    connect(&inputMonitor, &QAgentInputMonitor::mouseWheel, &compositor, [&](int direction) {
        if (compositor.taskOverlay().mode() != QTuiTaskOverlay::Mode::Hidden) {
            compositor.taskOverlay().handleKey(direction == 0 ? Qt::Key_Up : Qt::Key_Down, false);
            return;
        }
        if (compositor.completionPopup().isVisible()) {
            compositor.completionPopup().moveHighlight(direction == 0 ? -1 : 1);
            compositor.invalidate();
            return;
        }
        if (direction == 0)
            compositor.scrollContentUp();
        else
            compositor.scrollContentDown();
    });
    connect(&inputMonitor, &QAgentInputMonitor::pageKey, &compositor, [&](int direction) {
        const int page = qMax(1, compositor.contentView().viewportHeight() - 2);
        if (direction == 0)
            compositor.scrollContentUp(page);
        else
            compositor.scrollContentDown(page);
    });
    connect(
        &inputMonitor,
        &QAgentInputMonitor::mouseClick,
        &compositor,
        [&](int button, int col, int row, bool pressed) {
            if (button != 0)
                return;
            auto     &popup = compositor.completionPopup();
            const int index = popup.indexAt(col - 1, row - 1);
            if (index >= 0) {
                if (pressed) {
                    popup.setHighlight(index);
                    acceptCompletion('E');
                }
                return;
            }
            if (pressed)
                compositor.selectionStart(col - 1, row - 1);
            else
                compositor.selectionFinish(col - 1, row - 1);
        });
    connect(&inputMonitor, &QAgentInputMonitor::mouseDrag, &compositor, [&](int col, int row) {
        compositor.selectionUpdate(col - 1, row - 1);
    });
    connect(&inputMonitor, &QAgentInputMonitor::copyFocusedBlockRequested, &compositor, [&] {
        compositor.copyFocusedBlock();
    });
    connect(&inputMonitor, &QAgentInputMonitor::redrawRequested, &compositor, [&] {
        compositor.invalidate();
        compositor.render();
    });
    connect(&inputMonitor, &QAgentInputMonitor::toggleTodosRequested, &compositor, [&] {
        auto &todos = compositor.todoList();
        todos.setVisible(!todos.isVisible());
        compositor.invalidate();
    });
    connect(&inputMonitor, &QAgentInputMonitor::planModeToggleRequested, &compositor, [&] {
        send("plan_mode", {{"enabled", !planMode}});
    });
    connect(&inputMonitor, &QAgentInputMonitor::terminalFocusChanged, &compositor, [&](bool focused) {
        statusBarWidget.setUserWatching(focused);
        send("watching", {{"enabled", focused}});
    });
    QSocAgentTaskModel tasks([&](const QString &method, const QJsonObject &values) {
        return client.request(method, values, 2000);
    });
    connect(&tasks, &QSocTaskRegistry::estimateRefreshRequested, &compositor, [&] {
        tasks.refresh(true);
    });
    compositor.taskOverlay().setRegistry(&tasks);
    compositor.taskOverlay().setAgentActionsEnabled(focus.enabled());
    connect(
        &compositor.taskOverlay(),
        &QTuiTaskOverlay::historyRequested,
        &compositor,
        [&](bool enabled) { tasks.setHistoryVisible(enabled); });
    const auto focusOn = [&](const QString &id) {
        clearSuggestion();
        focus.enter(id);
        compositor.render();
    };
    connect(&compositor.taskOverlay(), &QTuiTaskOverlay::focusRequested, &compositor, focusOn);
    connect(&compositor.taskOverlay(), &QTuiTaskOverlay::messageRequested, &compositor, focusOn);
    connect(&inputMonitor, &QAgentInputMonitor::agentCycleRequested, &compositor, [&](int direction) {
        if (compositor.taskOverlay().mode() != QTuiTaskOverlay::Mode::Hidden)
            return;
        if (!focus.enabled())
            return;
        tasks.refresh();
        clearSuggestion();
        const QString next = QSocAgentFocus::cycle(focus.target(), tasks.listAll(), direction);
        if (next.isEmpty())
            focus.leave();
        else
            focus.enter(next);
        compositor.render();
    });
    QTimer focusTimer;
    connect(&focusTimer, &QTimer::timeout, &compositor, [&] {
        if (focus.refresh())
            compositor.render();
    });
    focusTimer.start(500);
    const auto detachTasks = qScopeGuard([&] { compositor.taskOverlay().setRegistry(nullptr); });
    connect(&tasks, &QSocTaskRegistry::anySourceChanged, &compositor, [&] {
        const int active = tasks.activeCount();
        statusBarWidget.setTaskCount(active);
        QList<QSocTask::Row> todoRows;
        for (const auto &item : tasks.listAll())
            if (item.row.kind == QSocTask::Kind::Todo)
                todoRows.append(item.row);
        compositor.todoList().setPlanRows(todoRows, active == 1);
        statusBarWidget.setPlanOpen(compositor.todoList().hasOpenPlan());
        compositor.invalidate();
    });
    taskTimer.setSingleShot(true);
    connect(&taskTimer, &QTimer::timeout, &tasks, [&] {
        tasks.refresh();
        taskTimer.start(1000);
    });
    taskTimer.start(0);
    connect(&inputMonitor, &QAgentInputMonitor::taskOverlayRequested, &compositor, [&] {
        auto &overlay = compositor.taskOverlay();
        if (overlay.mode() != QTuiTaskOverlay::Mode::Hidden) {
            overlay.close();
            return;
        }
        tasks.refresh(true);
        overlay.open();
    });
    inputMonitor.setExternalKeyConsumer([&](int key) {
        if (key == Qt::Key_Escape)
            return escape();
        if (interruptRequestId) {
            dismissInterrupt();
            if (key == Qt::Key_Return || key == '\r' || key == (int(Qt::CTRL) | Qt::Key_C))
                return true;
        }
        if (compositor.taskOverlay().mode() != QTuiTaskOverlay::Mode::Hidden) {
            if (key == (int(Qt::CTRL) | Qt::Key_B)
                && compositor.taskOverlay().mode() != QTuiTaskOverlay::Mode::ConfirmInterrupt) {
                compositor.taskOverlay().close();
                return true;
            }
            compositor.taskOverlay()
                .handleKey(key < 128 ? QChar::fromLatin1(char(key)).toUpper().unicode() : key, false);
            return true;
        }
        if ((key == Qt::Key_Return || key == '\r') && inputMonitor.getInputBuffer().isEmpty()
            && !ghost.isEmpty() && !inputWidget.isSearchMode() && !running && !focus.active()) {
            QTimer::singleShot(0, &inputMonitor, [&, accepted = ghost] {
                if (ghost != accepted || running || inputWidget.isSearchMode() || focus.active()
                    || !inputMonitor.getInputBuffer().isEmpty())
                    return;
                inputMonitor.insertText(accepted);
                inputMonitor.submitNow();
            });
            return true;
        }
        return false;
    });
    connect(&inputMonitor, &QAgentInputMonitor::tabPressed, &inputMonitor, [&] {
        if (completionStart >= 0) {
            completeOnReply = true;
            if (!completionRequestId)
                completionTimer.start(0);
            return;
        }
        const auto text = inputMonitor.getInputBuffer();
        if (text.isEmpty() && !ghost.isEmpty())
            inputMonitor.insertText(ghost);
        else if (inputMonitor.getCursorPos() == text.size()) {
            if (completions.commands.contains(text))
                inputMonitor.insertText(" ");
            else if (showCommands(text, true))
                compositor.invalidate();
        }
    });
    inputMonitor.start(!singleQuery);
    if (const QByteArray typeAhead = QTuiGraphics::takeTypeAhead(); !typeAhead.isEmpty())
        inputMonitor.processBytes(typeAhead.constData(), int(typeAhead.size()));
    if (!inputMonitor.isActive())
        return fail("Terminal input setup failed.");
    compositor.render();
    if (client.isConnected())
        mainLoop.exec();
    focus.leave();
    if (daemonLost)
        return fail("The daemon connection closed.");
    inputMonitor.stop();
    compositor.stop();
    if (!resumeHint.isEmpty())
        QSocConsole::out() << "\nResume this session with:\n" << resumeHint << Qt::endl;
    return true;
}
