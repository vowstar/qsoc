// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2025 Huang Rui <vowstar@gmail.com>

#ifndef QSOCAGENT_H
#define QSOCAGENT_H

#include "agent/qsocagentconfig.h"
#include "agent/qsoccontextrestore.h"
#include "agent/qsocmemorymanager.h"
#include "agent/qsocmemoryrecall.h"
#include "agent/qsocrequestusage.h"
#include "agent/qsoctool.h"
#include "agent/qsoctoolcatalog.h"
#include "agent/qsoctoolresultstore.h"
#include "common/qllmservice.h"

class QLongTaskMonitor;
class QSocHookManager;
class QSocLoopScheduler;
class QSocAgentMailbox;

#include <atomic>
#include <functional>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <stop_token>
#include <utility>
#include <QDeadlineTimer>
#include <QElapsedTimer>
#include <QList>
#include <QMutex>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QTimer>

using json = nlohmann::json;

/**
 * @brief Verdict from the plan-mode shell safety judge
 * @details readOnly is true when the command only observes state; reason
 *          carries a short human explanation surfaced to the model when a
 *          command is blocked.
 */
struct QSocBashSafety
{
    bool    readOnly = false;
    QString reason;
};

/* Judges whether a shell command is read-only for plan mode. Injected so
 * production wires it to an isolated LLM classifier call while tests pass
 * a deterministic stub. Unset = fail-closed (treat every command as
 * mutating). */
using QSocBashSafetyJudge = std::function<QSocBashSafety(const QString &command)>;

struct QSocBashSafetyContext
{
    QPointer<QLLMService> service;
    LLMModelConfig        endpoint;
    QString               effort;
    std::stop_token       stop;
};
using QSocContextualBashSafetyJudge
    = std::function<QSocBashSafety(const QString &, const QSocBashSafetyContext &)>;

/* Reports whether the user is actively watching the terminal (terminal
 * focus, DECSET 1004). Injected so the agent can steer away from
 * blocking ask_user prompts when nobody is looking. Empty / returns true
 * = assume watching (no steering). */
using QSocUserWatchingProbe = std::function<bool()>;

/**
 * @brief Reports whether the workspace can still serve tool calls.
 * @details Returns an empty string while the workspace is usable, or a
 *          user-facing reason when it is not. A remote workspace whose
 *          link died does not recover by being asked again, so the reason
 *          ends the turn instead of going back to the model.
 */
using QSocWorkspaceHealthProbe = std::function<QString()>;

/**
 * @brief The QSocAgent class provides an AI agent for SoC design automation
 * @details Implements an agent loop that interacts with an LLM using tool calling
 *          to perform various SoC design tasks. The agent maintains conversation
 *          history and handles tool execution automatically.
 */
class QSocAgent : public QObject
{
    Q_OBJECT

public:
    enum class PersistencePoint : quint8 {
        BeforeRequest,
        BeforeTool,
        Completed,
        RetryDeferred,
        Error,
        Aborted,
    };

    using PersistenceBarrier
        = std::function<bool(PersistencePoint point, const QString &toolCallId)>;
    struct StreamRecovery
    {
        qint64 notBeforeMs = 0;
        int    compactions = 0;
        bool   corrected   = false;
        bool   outputLimit = false;
    };
    StreamRecovery streamRecovery() const;
    void           restoreStreamRecovery(StreamRecovery recovery);
    using RequestBoundaryHandler = std::function<void()>;

    /**
     * @brief Constructor
     * @param parent Parent QObject
     * @param llmService LLM service for API calls
     * @param toolRegistry Registry of available tools
     * @param config Agent configuration
     */
    explicit QSocAgent(
        QObject          *parent       = nullptr,
        QLLMService      *llmService   = nullptr,
        QSocToolRegistry *toolRegistry = nullptr,
        QSocAgentConfig   config       = QSocAgentConfig());

    /**
     * @brief Destructor
     */
    ~QSocAgent() override;

    /**
     * @brief Run the agent with a user query
     * @param userQuery The user's input query
     * @return The agent's final response
     */
    QString run(const QString &userQuery);

    /**
     * @brief Run the agent with streaming output
     * @details Connects to LLM streaming and emits contentChunk for real-time output.
     *          Returns after the agent completes (may involve multiple tool calls).
     * @param userQuery The user's input query
     */
    void runStream(const QString &userQuery);

    /**
     * @brief Resume streaming from the existing conversation tail.
     * @details Does not append another user message. The restored history
     *          must already end at a request or completed tool batch.
     */
    void resumeStream();

    void    setMailbox(QSocAgentMailbox *mailbox, const QString &identity);
    QString agentIdentity() const { return agentIdentity_; }
    QString taskPlanId() const;

    /**
     * @brief Use the session id as the main agent's peer identity.
     * @details The identity appears in the system prompt, so a resumed
     *          session keeps the same prompt. Rebinding resets the
     *          mailbox when the identity changes. Ignored by sub-agents.
     */
    void bindSessionIdentity(const QString &sessionId);

    /**
     * @brief Install a synchronous session-persistence barrier.
     * @details Returning false prevents the pending request or tool from
     *          running. An empty callback disables persistence checkpoints.
     */
    void setPersistenceBarrier(PersistenceBarrier barrier);

    /**
     * @brief Run one callback before admitting each user request.
     * @details The callback also runs for a queued user request that restarts
     *          an active run. Internal notifications do not start a request.
     */
    void setRequestBoundaryHandler(RequestBoundaryHandler handler);

    /**
     * @brief Clear the conversation history
     */
    void clearHistory();

    /**
     * @brief Queue a new user request to be processed at the next opportunity
     * @details If agent is running, the request will be injected at the next
     *          iteration checkpoint. If not running, it will be processed
     *          when run() or runStream() is called.
     * @param request The user request to queue
     * @return True when queued; false after a hard stop until the next run
     */
    bool queueRequest(const QString &request);

    /**
     * @brief Queue a model-visible background task notification.
     * @details Unlike queueRequest(), this bypasses user_prompt_submit hooks
     *          when drained during a running turn because it is system
     *          generated, not human-authored input.
     * @param notification The task notification to queue
     * @param key Non-empty: replace the queued notification with this key
     * @return True when queued; false after a hard stop until the next run
     */
    bool queueTaskNotification(const QString &notification, const QString &key = {});
    void withdrawTaskNotification(const QString &key);

    /** The model's view of a long text and the artifact holding all of it. */
    struct BoundedText
    {
        QString view;
        json    refs = json::array();
    };
    /**
     * @brief Head and tail of @p content when it exceeds the result budget.
     * @details The full text is saved as an artifact first, and the notice at
     *          the cut names it, or says why none was saved.
     */
    BoundedText boundText(
        const QString &content, const QString &completion, const QString &toolName = {});

    /**
     * @brief Append a whole message QSoC built to the history.
     * @return False while a compaction commits.
     */
    bool addContextMessage(json message);

    /** Whether a notification queued under @p key is still waiting. */
    bool hasQueuedNotification(const QString &key) const;

    /** Number of task notifications waiting in the queue. */
    int pendingNotificationCount() const;

    /**
     * @brief Consulted before each goal continuation.
     * @details Returning false ends the run instead of continuing the goal.
     */
    void setGoalContinuationGate(std::function<bool()> gate) { goalGate_ = std::move(gate); }

    /**
     * @brief Queue an internal instruction the model must always receive.
     * @details Like queueTaskNotification() it bypasses
     *          user_prompt_submit hooks, but unlike it the item counts as
     *          restartable work, so a soft-stopped run resumes to deliver
     *          it instead of leaving it in the queue. Reaches the model as
     *          a `user` message carrying the full text.
     * @param instruction The instruction to queue
     * @return True when queued; false after a hard stop until the next run
     */
    bool queueContinuation(const QString &instruction);

    /**
     * @brief Check if there are pending requests in the queue
     * @return True if there are pending requests
     */
    bool hasPendingRequests() const;

    /**
     * @brief Get the number of pending requests
     * @return Number of requests in the queue
     */
    int pendingRequestCount() const;

    /**
     * @brief Clear all pending requests
     */
    void clearPendingRequests();

    /**
     * @brief Stop the current run and discard queued input
     * @details Later queue additions are rejected until a new run starts,
     *          except on the mailbox main agent, which keeps accepting them.
     */
    void abortAndDiscardPendingRequests();

    /**
     * @brief Abort the current operation
     * @details Requests a soft stop for the current run, or cancels a
     *          compaction running outside a run.
     */
    void abort();

    /**
     * @brief Check if agent is currently running
     * @return True if agent is processing a request
     */
    bool isRunning() const;

    /**
     * @brief Manually trigger context compaction
     * @return Number of tokens saved (0 if nothing compacted)
     */
    int compact();
    int compactIfNeeded();

    enum class CompactionStatus : quint8 { Committed, NoProgress, Cancelled, Failed };
    struct CompactionCandidate
    {
        quint64            sourceRevision  = 0;
        quint64            bindingRevision = 0;
        quint64            policyRevision  = 0;
        QByteArray         sourceRequestVersion;
        json               candidateMessages = json::array();
        json               artifactRefs      = json::array();
        QSocContextRestore restoreNotice;
        qint64             beforeTokens = 0;
        qint64             afterTokens  = 0;
    };
    /* Save the candidate synchronously without entering an event loop.
     * A true return commits the snapshot; subsequent cancellation stops only future work. */
    using CompactionCommitter = std::function<bool(const CompactionCandidate &)>;
    void             setCompactionCommitter(CompactionCommitter committer);
    CompactionStatus lastCompactionStatus() const { return lastCompactionStatus_; }
    quint64          historyRevision() const { return historyRevision_; }
    void             setCandidateRestoreProvider(
        std::function<QSocContextRestore(const json &, qint64)> provider);

    /**
     * @brief Find safe message boundary that doesn't split tool_calls/tool pairs
     * @param proposedIndex Desired boundary index
     * @return Adjusted index that keeps tool_calls groups intact
     */
    int findSafeBoundary(int proposedIndex) const;

    /**
     * @brief Format messages for summary prompt
     * @param start Start index (inclusive)
     * @param end End index (exclusive)
     * @return Formatted text for LLM summarization
     */
    QString formatMessagesForSummary(int start, int end) const;

    /** @brief Same as formatMessagesForSummary over a caller-supplied history. */
    static QString formatHistoryForSummary(const json &history, int start, int end);

    /**
     * @brief Set the LLM service
     * @param llmService Pointer to the LLM service
     */
    void setLLMService(QLLMService *llmService);

    /**
     * @brief Get the LLM service this agent is wired against.
     *        Used by the spawn-agent tool to clone() the parent's
     *        service for each child so concurrent sub-agents don't
     *        share the single-flight stream invariant.
     */
    // cppcheck-suppress CastIntegerToAddressAtReturn
    QLLMService *getLLMService() const { return llmService; }

    /**
     * @brief Set the tool registry
     * @param toolRegistry Pointer to the tool registry
     */
    void setToolRegistry(QSocToolRegistry *toolRegistry);

    /**
     * @brief Get the current tool registry.
     * @return Pointer (may be nullptr if never set).
     */
    // cppcheck-suppress CastIntegerToAddressAtReturn
    QSocToolRegistry *getToolRegistry() const { return toolRegistry; }

    /**
     * @brief Set the approved plan carried into the execution phase
     * @details Single-slot string, re-injected as a system message each
     *          turn (never persisted into the history), so a new plan
     *          overwrites the old and it survives pruning/compaction for
     *          free. Empty clears the plan. The caller budget-caps the
     *          text and keeps the full copy on disk.
     * @param plan Approved plan text (already budget-capped by the caller)
     */
    void setApprovedPlan(const QString &plan);

    /**
     * @brief Get the active approved plan (empty when none).
     */
    QString approvedPlan() const { return approvedPlan_; }

    /**
     * @brief Install the plan-mode shell safety judge
     * @details Called at dispatch for bash while in plan mode. Unset
     *          means fail-closed (all shell blocked).
     */
    void setBashSafetyJudge(QSocBashSafetyJudge judge)
    {
        contextualBashSafetyJudge_ = {};
        bashSafetyJudge_           = std::move(judge);
    }
    static QSocBashSafety classifyBashCommand(
        const QString &command, const QSocBashSafetyContext &context);
    void setContextualBashSafetyJudge(QSocContextualBashSafetyJudge judge)
    {
        bashSafetyJudge_           = {};
        contextualBashSafetyJudge_ = std::move(judge);
    }
    const QSocContextualBashSafetyJudge &contextualBashSafetyJudge() const
    {
        return contextualBashSafetyJudge_;
    }

    /**
     * @brief Read the installed shell safety judge (may be empty).
     */
    const QSocBashSafetyJudge &bashSafetyJudge() const { return bashSafetyJudge_; }

    /**
     * @brief Install the terminal-focus probe (user-watching signal).
     * @details Consulted each turn; when it returns false the agent is
     *          steered away from non-critical ask_user prompts. Unset =
     *          assume the user is watching.
     */
    void setUserWatchingProbe(QSocUserWatchingProbe probe)
    {
        userWatchingProbe_ = std::move(probe);
    }

    /**
     * @brief Install the workspace health probe.
     * @details Consulted before and after every dispatched tool call. The
     *          pre-call check catches a shared transport replaced while the
     *          run waited for the model; the post-call check catches a call
     *          that killed its own link. A reason ends the turn before another
     *          tool can act. Unset means the workspace is assumed usable.
     */
    void setWorkspaceHealthProbe(QSocWorkspaceHealthProbe probe)
    {
        workspaceHealthProbe_ = std::move(probe);
    }

    /**
     * @brief Report whether a workspace health probe is installed.
     * @return True when a probe is set.
     */
    bool hasWorkspaceHealthProbe() const { return static_cast<bool>(workspaceHealthProbe_); }

    /**
     * @brief Run the installed workspace health probe.
     * @return Reason the workspace is unusable; empty when it is usable or
     *         when no probe is installed.
     */
    QString probeWorkspaceHealth()
    {
        return workspaceHealthProbe_ ? workspaceHealthProbe_() : QString();
    }

    /**
     * @brief Consume the reason the last run stopped, if it had one.
     * @details Empty when the user ended the run themselves. Reading it
     *          clears it, so a later user abort cannot reprint a stale
     *          reason. Deliberately separate from the `runAborted` payload,
     *          which carries the partial assistant text.
     */
    QString takeStopNotice() { return std::exchange(lastStopNotice_, QString()); }

    /**
     * @brief Set the reasoning effort level
     * @param level Model effort value; empty omits the parameter
     */
    void setEffortLevel(const QString &level);

    /**
     * @brief Set the memory manager for persistent memory injection
     * @param manager Pointer to the memory manager
     */
    void setMemoryManager(QSocMemoryManager *manager);

    /**
     * @brief Get the current memory manager.
     * @return Pointer (may be nullptr if never set).
     */
    QSocMemoryManager *getMemoryManager() const { return memoryManager; }

    /**
     * @brief Inject the host catalog so the system prompt advertises
     *        available named SSH targets and their capabilities.
     */
    void setHostCatalog(class QSocHostCatalog *catalog) { hostCatalog = catalog; }

    /**
     * @brief Inject the project goal catalog so the run loop appends
     *        an auto-continuation prompt after each turn when a goal
     *        is Active and the request queue is empty.
     */
    void setGoalCatalog(class QSocGoalCatalog *catalog);

    /**
     * @brief Set the hook manager for lifecycle event dispatch.
     * @details The agent fires user-defined hook commands at well-known
     *          lifecycle points (tool dispatch, prompt admission, session
     *          start/end). When unset, no hooks fire and the agent
     *          behaves identically to earlier releases.
     */
    void setHookManager(QSocHookManager *manager);

    /**
     * @brief Set the loop scheduler shared by `/loop` and `schedule_*` tools.
     * @details The CLI agent owns the QSocLoopScheduler instance for the
     *          life of the REPL; passing it here lets schedule tools
     *          registered on this agent reach the same in-memory job list
     *          as the REPL's `/loop` slash dispatch.
     */
    void setLoopScheduler(QSocLoopScheduler *scheduler);

    /**
     * @brief Get the current loop scheduler.
     * @return Pointer (may be nullptr in non-CLI agents).
     */
    QSocLoopScheduler *getLoopScheduler() const { return loopScheduler; }

    /**
     * @brief Set the agent configuration
     * @param config Agent configuration
     */
    void setConfig(const QSocAgentConfig &config);

    /**
     * @brief Get the current configuration
     * @return Current agent configuration
     */
    QSocAgentConfig getConfig() const;

    /**
     * @brief Get the conversation history
     * @return JSON array of messages
     */
    json getMessages() const;

    /**
     * @brief Set the conversation history
     * @param msgs JSON array of messages to restore
     */
    void setMessages(const json &msgs);

    /**
     * @brief Install the lazy producer of the post-compaction restore.
     * @details The CLI owns the read state, skills, and task source, so it
     *          supplies a closure that builds the payload from current
     *          state. The agent invokes it during compaction (only when
     *          a compaction actually fires, so no per-turn file I/O) and
     *          appends the resulting messages after the summary. Covers
     *          every compaction path: manual, auto, and overflow.
     */
    void setContextRestoreProvider(std::function<QSocContextRestore()> provider);

    /**
     * @brief The restore applied by the most recent compaction (for the
     *        synchronous /compact render path). Empty when none applied.
     */
    QSocContextRestore takeLastContextRestore();

    /**
     * @brief Estimate the number of tokens in a text with the local counter.
     */
    int estimateTokens(const QString &text) const;

    /**
     * @brief Prefix of @p text cut at a token boundary, at most @p maxTokens.
     */
    QString truncateTokens(const QString &text, qint64 maxTokens) const;

    /**
     * @brief Estimate total tokens for the next API call (system prompt +
     *        tool defs + all messages).
     */
    int estimateTotalTokens() const;

    /**
     * @brief Next request size from the last reported usage and local counts.
     */
    QSocTokenEstimate contextEstimate() const;

    /**
     * @brief Local counter of the selected model.
     */
    QSocTokenizer::Mode tokenCounter() const;

    /**
     * @brief Use the configured count endpoints again after a fallback.
     */
    void resetTokenCounting();

    /**
     * @brief Estimate tokens in the message history only.
     */
    int estimateMessagesTokens() const;

    QSocObservedUsage observedUsage() const { return requestUsage_.observed(); }

    struct SummaryUsage
    {
        QSocObservedUsage reported;
        quint64           attempts             = 0;
        quint64           missingFinishReasons = 0;
    };
    SummaryUsage summaryUsage() const
    {
        return {summaryRequestUsage_.observed(), summaryAttempts_, summaryMissingFinishReasons_};
    }

    /**
     * @brief Effective input-side context budget after subtracting the
     *        slice reserved for the assistant reply. Threshold checks
     *        should always run against this, never raw maxContextTokens.
     */
    int effectiveContextTokens() const;

    /**
     * @brief Build the full system prompt from modular sections + dynamic
     *        context (project instructions, skills, memory).
     */
    QString buildSystemPromptWithMemory(bool includeRuntime = true) const;
    void    appendVisualSystemSection(QString &prompt) const;

    /**
     * @brief The Environment lines naming the OS, arch and shell bash runs in.
     * @details One format for both modes: remote mode reports the probed
     *          host, local mode @ref localMachine.
     */
    static QString environmentShellLines(const QSocAgentConfig &config);

    /**
     * @brief The system prompt the next request sends.
     * @details The main agent keeps the prompt it built at a rebuild point
     *          (a model, workspace, project or session change, /clear, or a
     *          compaction) until the next one. A section that changes in
     *          between reaches the model as a reminder at the next turn.
     */
    QString requestSystemPrompt() const;

    bool bindToolResultStore(
        const QString &directory, const QString &owner, QString *error = nullptr);
    void                                 unbindToolResultStore();
    std::shared_ptr<QSocToolResultStore> toolResultStore() const { return toolResultStore_; }
    qint64                               toolResultBudgetTokens() const;
    void                                 stopForToolResultBudget();
    static QList<QSocToolResultStore::Reference> artifactReferences(const json &history);
    static json artifactReferenceJson(const QSocToolResultStore::Reference &reference);

    struct ForkSnapshot
    {
        QString                               identityPrompt;
        QSocAgentConfig                       config;
        json                                  messages;
        QString                               approvedPlan;
        quint64                               bindingRevision = 0;
        std::shared_ptr<QSocToolResultStore>  artifactStore;
        QList<QSocToolResultStore::Reference> artifactRefs;
    };

    ForkSnapshot captureForkSnapshot() const;
    quint64      bindingRevision() const { return bindingRevision_; }

    /**
     * @brief Append a trusted runtime reminder to the leading system message.
     *        User and tool content remain unchanged.
     */
    static void appendTurnReminder(nlohmann::json &wire, const QString &content);

    /**
     * @brief Why a tool name is rejected under the current agent config.
     * @details Single source of truth for the tool gates: fixed sub-agent
     *          ownership boundaries, plan-mode tool visibility, allowlist,
     *          denylist, and the plan-mode read-only gate. Returns a
     *          human/LLM-readable reason, or an empty string when the
     *          tool is allowed.
     */
    QString toolDenyReason(const QString &name) const;

    /**
     * @brief Test whether a tool name is permitted under the current
     *        agent config. Equivalent to toolDenyReason(name).isEmpty().
     */
    bool isToolAllowed(const QString &name) const;

    /**
     * @brief Tool definitions the LLM will actually see this turn:
     *        the registry's full list filtered by all current gates.
     */
    nlohmann::json getEffectiveToolDefinitions() const;

    /**
     * @brief Fold token usage from a child or other external source
     *        into this agent's running totals. Re-emits `tokenUsage`
     *        with the new totals so the status pill / cost view see
     *        the addition immediately.
     * @param inputTokens  Tokens to add to totalInputTokens.
     * @param outputTokens Tokens to add to totalOutputTokens.
     */
    void addExternalTokenUsage(qint64 inputTokens, qint64 outputTokens);

    /**
     * @brief How a stream error should be retried.
     * @details None: not retryable (surface to the user). Transient:
     *          timeout / network / connection blip. RateLimited: the
     *          provider pushed back (HTTP 429 / 503 / 529 / "overloaded")
     *          and we should wait longer before trying again.
     */
    enum class RetryKind : quint8 { None, Transient, RateLimited };

    /**
     * @brief Classify a stream error string into a retry category.
     * @details Dispatches on the `[HTTP <code>] ` prefix that
     *          QLLMService prepends, plus a few free-text fallbacks.
     *          Context-overflow (413 / 400-with-context-phrase) is NOT
     *          classified here; that is handled separately upstream so
     *          it routes to compaction, not a dumb retry. Static + pure
     *          for unit testing.
     */
    static RetryKind classifyRetry(const QString &error);

    /**
     * @brief Backoff delay in milliseconds before retry attempt @p
     *        attempt (1-based). Exponential (base * 2^(attempt-1),
     *        capped) plus jitter to de-synchronize many sub-agents that
     *        hit the same rate limit at once. Rate-limited errors use a
     *        larger base than transient ones.
     */
    static int backoffDelayMs(int attempt, bool rateLimit);

signals:
    void configurationChanged();
    void toolCallStarted(const QString &callId, const QString &name, const QString &arguments);
    void toolCallFinished(
        const QString       &callId,
        const QString       &name,
        const QString       &result,
        QSocToolResultStatus status);
    void toolCallOutput(const QString &callId, const QString &text);
    /** Image admitted by a tool. @p file is its saved copy, empty when @p base64 carries it. */
    void imageAttachment(
        const QString &source,
        const QString &mime,
        const QString &base64,
        const QString &file,
        int            width,
        int            height);
    /**
     * @brief Signal emitted when a tool is called
     * @param toolName Name of the tool being called
     * @param arguments Arguments passed to the tool
     */
    void toolCalled(const QString &toolName, const QString &arguments);

    /**
     * @brief Signal emitted when a tool returns a result
     * @param toolName Name of the tool
     * @param result Result from the tool
     */
    void toolResult(const QString &toolName, const QString &result);

    /**
     * @brief Signal emitted for verbose output
     * @param message The verbose message
     */
    void verboseOutput(const QString &message);

    /**
     * @brief Signal emitted for each content chunk during streaming
     * @param chunk The content chunk
     */
    void contentChunk(const QString &chunk);

    /**
     * @brief Signal emitted when streaming run is complete
     * @param response The complete response
     */
    void runComplete(const QString &response);

    /**
     * @brief Signal emitted when an error occurs during streaming
     * @param error Error message
     */
    void runError(const QString &error);

    /**
     * @brief Signal emitted periodically during long operations
     * @param iteration Current iteration number
     * @param elapsedSeconds Total elapsed time in seconds
     */
    void heartbeat(int iteration, int elapsedSeconds);

    /**
     * @brief Signal emitted when a queued request is being processed
     * @param request The request being processed
     * @param queueSize Remaining requests in queue
     */
    void processingQueuedRequest(const QString &request, int queueSize);

    /**
     * @brief A request the user typed entered the history
     * @param request The request text after the user_prompt_submit hook
     */
    void userRequestAdded(const QString &request);

    /**
     * @brief Signal emitted when operation is aborted by user
     * @param partialResult Any partial result accumulated so far
     */
    void runAborted(const QString &partialResult);

    /**
     * @brief Signal emitted when stuck is detected (no progress for configured threshold)
     * @param iteration Current iteration number
     * @param silentSeconds Number of seconds without progress
     */
    void stuckDetected(int iteration, int silentSeconds);

    /**
     * @brief Signal emitted when retrying after a timeout or network error
     * @param attempt Current retry attempt (1-based)
     * @param maxAttempts Maximum retry attempts
     * @param error The error that triggered the retry
     */
    void retrying(int attempt, int maxAttempts, const QString &error);

    /**
     * @brief Signal emitted to report token usage statistics
     * @param inputTokens Estimated input (prompt) tokens
     * @param outputTokens Estimated output (completion) tokens
     */
    void tokenUsage(qint64 inputTokens, qint64 outputTokens);

    /**
     * @brief Signal emitted when context compaction occurs
     * @param layer Compaction layer (1=prune, 2=LLM compact)
     * @param beforeTokens Token count before compaction
     * @param afterTokens Token count after compaction
     */
    void compacting(int layer, int beforeTokens, int afterTokens);
    void summarizing(bool active);

    /**
     * @brief Signal emitted when overflow recovery committed a mechanical
     *        summary because the summary request failed
     * @param reason Why the summary request failed
     */
    void compactionFellBack(const QString &reason);

    /**
     * @brief Signal emitted once when a model's count endpoint is dropped
     * @param message One line naming the model and the reason
     */
    void tokenCountFellBack(const QString &message);

    /**
     * @brief Signal emitted after a compaction re-injects context (auto or
     *        overflow paths), so the CLI can render the restore lines. The
     *        payload is read via takeLastContextRestore(); the signal is a
     *        bare trigger so it stays queued-connection safe.
     */
    void contextRestored();

    /**
     * @brief Signal emitted for each reasoning chunk during streaming
     * @param chunk The reasoning content chunk
     */
    void reasoningChunk(const QString &chunk);

private:
    enum class RunMode : std::uint8_t { Synchronous, Streaming };

    enum class StopMode : std::uint8_t { None, Soft, Hard };

    enum class RunOutcome : std::uint8_t { Complete, RetryDeferred, Error, Aborted };

    enum class RunPhase : std::uint8_t { Active, Finishing, Terminal };

    enum class CheckpointAction : std::uint8_t { Continue, Restart, Terminal };

    enum class IterationResult : std::uint8_t {
        Continue,
        Complete,
        Error,
        RestartPreparation,
        Stopped
    };

    struct ActiveRun
    {
        quint64                             epoch             = 0;
        quint64                             requestGeneration = 0;
        QSocRequestSnapshot                 requestSnapshot;
        StreamRecovery                      recovery;
        QDeadlineTimer                      summaryRetry;
        int                                 transportRetries = 0;
        qsizetype                           responseStart    = 0;
        qint64                              responseTokens   = 0;
        RunMode                             mode             = RunMode::Synchronous;
        std::atomic<StopMode>               stop{StopMode::None};
        std::stop_source                    stopSource;
        QString                             stopError;
        QPointer<QLLMService>               llm;
        QPointer<QSocToolRegistry>          tools;
        QMetaObject::Connection             llmDestroyedConnection;
        std::optional<json::size_type>      toolBatchStart;
        std::optional<QString>              executingToolCallId;
        std::optional<QSocToolResultStatus> executingToolStatus;
        bool                                toolDeferred = false;
        std::optional<QString>              deferredToolResult;
        QSocToolDispatchView                deferredToolDispatch;
        json                                toolBatchAttachments = json::array();
        RunPhase                            phase                = RunPhase::Active;
    };

    using ActiveRunPtr = std::shared_ptr<ActiveRun>;

    /* Approved plan carried into the execution phase (plan mode). Single
     * slot: pinned into the message history exactly once. */
    QString                              approvedPlan_;
    std::shared_ptr<QSocToolResultStore> toolResultStore_;
    BoundedText                          boundTextToBudget(
        const QString &content, const QString &completion, const QString &toolName, qint64 budget);
    void appendBoundedToolMessage(
        const QString &id, const QString &content, const QString &state, const QString &toolName);

    /* System prompt frozen between rebuild points, and the key that ends it. */
    QString systemSnapshot_;
    QString systemSnapshotKey_;
    QString systemRebuildKey() const;
    void    refreshSystemSnapshot(bool rebuild);

    /* Memory recall is rebuilt once per user turn and sent as a reminder. */
    QString     recallBlock_;
    QStringList recallNames_;
    /* Plan-mode shell safety judge (empty = fail-closed). */
    QSocBashSafetyJudge           bashSafetyJudge_;
    QSocContextualBashSafetyJudge contextualBashSafetyJudge_;
    /* Terminal-focus probe (empty = assume the user is watching). */
    QSocUserWatchingProbe userWatchingProbe_;
    /* Workspace liveness probe (empty = assume usable). */
    QSocWorkspaceHealthProbe workspaceHealthProbe_;
    /* Per-request state reset, including transport retry and interrupt state. */
    RequestBoundaryHandler requestBoundaryHandler_;
    /* Reason the last run stopped; consumed by takeStopNotice(). */
    QString lastStopNotice_;

    QPointer<QLLMService>           llmService;
    QPointer<QSocToolRegistry>      toolRegistry;
    QSocMemoryManager              *memoryManager = nullptr;
    QSocHookManager                *hookManager   = nullptr;
    QSocLoopScheduler              *loopScheduler = nullptr;
    class QSocHostCatalog          *hostCatalog   = nullptr;
    QPointer<class QSocGoalCatalog> goalCatalog;
    std::function<bool()>           goalGate_;
    /* Re-entry guard for the goal-continuation hook. Atomic so the
     * sync run() and async runStream() paths cannot race. Mirrors
     * codex's continuation_lock semaphore. */
    std::atomic<bool>  goalContinuationInFlight{false};
    PersistenceBarrier persistenceBarrier_;

    /* Per-stream-iteration accounting state. Snapshot at the start
     * of each runStream() so each iteration's token + elapsed delta
     * can be charged against the active goal's budget. */
    int             streamPrevTokensEstimate = 0;
    QElapsedTimer   streamIterationTimer;
    QSocAgentConfig agentConfig;
    quint64         bindingRevision_ = 1;
    json            messages;

    ActiveRunPtr   activeRun_;
    StreamRecovery restoredStreamRecovery_;
    quint64        nextRunEpoch_ = 0;

    /* Post-compaction context restore. contextRestoreProvider_ is a lazy
     * builder installed by the CLI and invoked during compaction;
     * lastApplied_ keeps the produced payload for the synchronous /compact
     * render path. */
    std::function<QSocContextRestore(const json &, qint64)> contextRestoreProvider_;
    CompactionCommitter                                     compactionCommitter_;
    CompactionStatus   lastCompactionStatus_      = CompactionStatus::NoProgress;
    quint64            historyRevision_           = 0;
    quint64            policyRevision_            = 0;
    quint64            historyAccountingRevision_ = 0;
    bool               compactionInFlight_        = false;
    bool               compactionCommitting_      = false;
    QByteArray         lastNoProgressVersion_;
    QSocContextRestore lastApplied_;
    /* Cancels a compaction started while no run is active. */
    std::stop_source maintenanceStop_;

    /* Streaming state */
    bool    isStreaming     = false;
    int     streamIteration = 0;
    QString streamFinalContent;
    /* Timing state */
    QTimer       *heartbeatTimer = nullptr;
    QTimer       *retryTimer     = nullptr;
    QElapsedTimer runElapsedTimer;

    /* Per-iteration stall + wall-clock watchdog. Reborn at every
     * processStreamIteration() so each LLM round trip is measured
     * independently. nullptr between iterations or when no run is in
     * flight. */
    QLongTaskMonitor *streamMonitor = nullptr;

    struct QueuedRequest
    {
        /* User items pass through user_prompt_submit; the other two are
         * agent generated and bypass it. Notification items alone are not
         * restartable work, so they never revive a soft-stopped run. */
        enum class Kind : quint8 { User, Notification, Continuation };

        QString text;
        Kind    kind = Kind::User;
        QString key;
    };

    /* Request queue for dynamic input during execution */
    QPointer<QSocAgentMailbox> mailbox_;
    QString                    agentIdentity_;
    QList<QueuedRequest>       requestQueue;
    mutable QMutex             queueMutex;
    bool                       rejectQueuedRequests_ = false; /* guarded by queueMutex */

    QSocRequestUsage    requestUsage_;
    QSocRequestUsage    summaryRequestUsage_;
    quint64             summaryAttempts_             = 0;
    quint64             summaryMissingFinishReasons_ = 0;
    QSocRequestSnapshot requestSnapshot(
        const json &wire, const json &tools, const QLLMService *service) const;
    bool                  requestExceeds(const QSocRequestSnapshot &request, qint64 threshold);
    std::optional<qint64> countOnServer(const QSocRequestSnapshot &request);
    void                  checkServerCount();
    void                  dropServerCount(const QString &modelId, const QString &reason);
    QSet<QString>         serverCountDropped_;
    json                  wireMessages(const QString &systemPrompt) const;

    /* Token tracking */
    std::atomic<qint64> totalInputTokens{0};
    std::atomic<qint64> totalOutputTokens{0};

    /* Retry tracking */
    quint64 retryEpoch_ = 0;

    /**
     * @brief Fire user_prompt_submit and react to its outcome.
     * @param[in,out] userQuery prompt about to be added to the
     *                          conversation; the hook may prepend
     *                          injected context.
     * @param[out] blockReason populated on block.
     * @return true to allow, false to drop the prompt.
     */
    bool firePromptSubmitHook(QString *userQuery, QString *blockReason);

    /**
     * @brief Build the common envelope (cwd, remote section) that every
     *        hook payload starts from. Per-event fields are added by the
     *        caller.
     */
    nlohmann::json buildHookEnvelope() const;

    /**
     * @brief Fire session_start once per agent lifetime. Fire-and-forget.
     */
    void fireSessionStartHookOnce();

    /**
     * @brief Fire stop just before runComplete is emitted. Fire-and-forget.
     */
    void fireStopHook(const QString &finalContent);

    /* Whether session_start has fired for this agent instance. */
    bool sessionStartFired = false;

    /**
     * @brief Drop tool definitions that are not allowed for the current
     *        agent.
     */
    QSocToolCatalog toolCatalog(const QSocToolRegistry *registry) const;
    nlohmann::json  presentedTools(
        const nlohmann::json &definitions, const QSocToolRegistry *registry) const;
    nlohmann::json filterAllowedTools(
        const nlohmann::json &defs, const QSocToolRegistry *registry) const;

    QString toolDenyReasonForRegistry(
        const QString &name, const QSocToolRegistry *registry, bool modeGates = true) const;
    /* Whether the tool is offered to the model. The main agent's offer
     * ignores plan mode so its tool list stays fixed; dispatch still
     * applies every gate. */
    bool isToolPresented(const QString &name, const QSocToolRegistry *registry) const;

    /**
     * @brief Append the dynamic prompt sections (environment, remote
     *        workspace, project instructions, skills, MCP servers,
     *        memory) onto the given buffer. Shared by the regular
     *        and sub-agent prompt assembly paths.
     */
    QString buildIdentitySystemPrompt() const;
    void    appendDynamicSystemSections(QString &prompt) const;
    QString remoteToolLines() const;
    QString projectInstructionsSection() const;
    void    appendRuntimeSystemSections(QString &prompt) const;

    /**
     * @brief Append a sub-agent's fixed reminders to its system message.
     */
    void injectPerTurnReminders(nlohmann::json &wire) const;

    /**
     * @brief Build the main agent's runtime reminder for a history.
     * @details At a turn start, plan mode and an away user are restated.
     *          Otherwise only what the history does not already say is
     *          sent: a plan-mode or focus change, an approved plan not yet
     *          shown, and this turn's recall when none of it remains.
     */
    std::optional<nlohmann::json> turnContextMessage(
        const nlohmann::json &history, bool turnStart, bool systemChanges = true) const;
    /* Persist turnContextMessage() for the current history. */
    void appendTurnContext(bool turnStart);
    /* Tell a plan or focus change since the last reminder on the last tool
     * result at or after @p from, so a turn need not add a user message. */
    void noteModeChange(nlohmann::json::size_type from);

    /**
     * @brief Charge the active goal's usage counters with the token
     *        delta since the previous call and the wall-clock seconds
     *        spent on this iteration. No-op when there is no catalog
     *        or no active goal. Updates @p prevTokensEstimate in place
     *        and restarts @p iterationTimer.
     */
    void accountGoalUsageForIteration(int &prevTokensEstimate, class QElapsedTimer &iterationTimer);

    /**
     * @brief When the run loop ends a turn with no pending user input
     *        and the active goal is still Active, append a
     *        continuation (or budget-limit) prompt as a user message
     *        and return true so the caller can loop again. Returns
     *        false otherwise. Atomic re-entry guard prevents two
     *        continuations from racing.
     */
    bool maybeQueueGoalContinuation(const ActiveRunPtr &run);

    /**
     * @brief When a plan-mode turn is about to end with prose instead
     *        of exit_plan_mode / ask_user, append a one-shot protocol
     *        reminder as a user message and return true so the caller
     *        loops again. Fires at most once per run and never for
     *        sub-agents (plan tools are gated off for them).
     */
    bool maybeQueuePlanModeNudge();

    /* Whether the plan-mode nudge already fired in the current run. */
    bool planNudgeUsed = false;

    /**
     * @brief Layer 1: Prune old tool outputs to reduce token usage
     * @param force Skip threshold check (for manual compact)
     * @return true if pruning saved enough tokens
     */
    enum class OverflowAction {
        None,
        Retry,
        Stopped,
    };

    int            performCompaction(bool force, bool manual);
    OverflowAction tryCompactOnContextOverflow(const ActiveRunPtr &run, const QString &error);
    /* A non-null fallbackReason turns a failed summary request into a
     * mechanical summary and receives the failure. */
    std::optional<json> summarizeHistory(
        const json &summarySource,
        const json &retainedSource,
        json       *recentTail,
        QString    *fallbackReason = nullptr);
    QSocRequestSnapshot compactionRequest(const json &history) const;
    QByteArray          compactionRequestVersion(const QSocRequestSnapshot &request) const;

    /**
     * @brief Process a single iteration of the agent loop
     * @param finalText Reply on completion or diagnostic on error
     */
    IterationResult processIteration(const ActiveRunPtr &run, QString &finalText);

    /**
     * @brief Handle tool calls from the LLM response
     * @param toolCalls JSON array of tool calls
     */
    bool handleToolCalls(const json &toolCalls, const ActiveRunPtr &run);

    /**
     * @brief Add a message to the conversation history
     * @param role The role (user, assistant, system)
     * @param content The message content
     */
    void addMessage(const QString &role, const QString &content);
    /* A user-role message the user did not type, marked by its origin. */
    void addNotificationMessage(const QString &content);
    /* Move mailbox messages into the history; true when the user's queued. */
    bool takeMailbox();
    /* A request the user typed, after the prompt hook. */
    void addUserRequest(const QString &request);

public:
    /**
     * @brief A single image attachment lifted from a tool result.
     * @details Tools that fetch images (web_fetch on an image URL) emit a
     *          structured marker the agent loop strips out and forwards
     *          here so the next LLM request can include the image as an
     *          OpenAI-compatible image_url content part.
     */
    struct AttachmentSpec
    {
        QString mime;      /* image/jpeg, image/png, image/webp */
        QString dataB64;   /* base64-encoded payload, no data: prefix */
        QString sourceUrl; /* original URL the bytes were fetched from */
        QString sourceId;
        QString viewId;
        QString imageId;
        QString sourceSha256;
        int     sourceWidth    = 0;
        int     sourceHeight   = 0;
        bool    preserveSource = false;
        int     width          = 0;
        int     height         = 0;
        int     byteSize       = 0;
        int     estTokens      = 0;
        bool    resized        = false;
        /* Shown to the user only, never sent to the model. */
        bool displayOnly = false;
        /* Saved copy in the session's figure directory. */
        QString file;
    };

    /**
     * @brief Extract image attachments from a raw tool result.
     * @param raw  Tool result possibly containing attachment markers.
     * @param out  Populated with each parsed attachment in source order.
     * @return The text-only view of @p raw (markers removed), suitable
     *         for showing to the user and for storing as the textual
     *         portion of the tool message content.
     */
    static QString extractImageAttachments(const QString &raw, QList<AttachmentSpec> *out);

    /**
     * @brief The history a frontend replays, within one IPC frame.
     * @details Images saved as figures lose their inline bytes. Other images
     *          keep them, newest first, up to a total of 8 MiB.
     */
    static json transcriptForFrontend(const json &history);

private:
    static constexpr qint64 minToolResultTokens = 256;
    qint64                  toolBatchRemainingTokens(bool reserveResults = false) const;
    QString                 queueToolAttachments(const QList<AttachmentSpec> &allAttachments);
    json                    saveFigures(QList<AttachmentSpec> *attachments) const;

    /**
     * @brief Add a tool result message to the conversation history
     * @param toolCallId  The ID of the tool call
     * @param content     Stripped tool result content (no markers)
     */
    void addToolMessage(
        const QString &toolCallId,
        const QString &content,
        const QString &state    = QString(),
        const QString &toolName = QString());

    /**
     * @brief Compress history if needed based on token count
     */
    void compressHistoryIfNeeded(const ActiveRunPtr &run);

    /**
     * @brief Rank topic-file headers against the turn query and fill
     *        recallBlock_ with the relevant memories. Synchronous (runs
     *        at turn start, before the stream begins). No-op when recall
     *        is disabled, this is a sub-agent, the query is too short, or
     *        no memory exists. Uses a cheap selector model when configured,
     *        and a fast path that skips the selector when candidates are
     *        few enough to inject wholesale.
     */
    void computeRecallForTurn(const QString &query, const ActiveRunPtr &run);

    ActiveRunPtr beginRun(RunMode mode);
    void         enterRequestBoundary();
    void         startStream(const std::optional<QString> &userQuery, bool restoredSession);
    bool         isCurrentRun(const ActiveRunPtr &run) const;
    bool runPersistenceBarrier(PersistencePoint point, const QString &toolCallId = QString());
    CheckpointAction  checkpointRun(const ActiveRunPtr &run);
    QSocTokenEstimate estimateFromSnapshot(const QString &systemPrompt, const json &tools) const;
    void              finishToolBatch(const ActiveRunPtr &run);
    bool              persistOutcome(RunOutcome outcome);
    void finishStreamRun(const ActiveRunPtr &run, RunOutcome outcome, const QString &payload);
    void finishSynchronousRun(const ActiveRunPtr &run, RunOutcome outcome);
    void requestStop(StopMode mode);
    bool hasRestartableRequests() const;
    bool isMailboxRoot() const;
    bool drainQueuedRequests(const ActiveRunPtr &run);

    /**
     * @brief Process streaming iteration
     * @details Initiates one streaming request to LLM, handles response via signals
     */
    void processStreamIteration();

    /**
     * @brief Construct, wire, and start a fresh per-iteration watchdog.
     */
    void armStreamMonitor();

    /**
     * @brief Stop and delete the current per-iteration watchdog.
     * @param cancelReason non-empty marks the teardown as a cancel
     *                    (emits the monitor's cancelled signal); empty
     *                    marks it as a normal finish (silent).
     */
    void teardownStreamMonitor(const QString &cancelReason);

    /**
     * @brief Handle streaming complete response
     * @param response Complete response from LLM
     */
    void handleStreamComplete(const json &response);

    /**
     * @brief Handle streaming chunk from LLM
     * @param chunk Content chunk
     */
    void handleStreamChunk(const QString &chunk);
    bool accountStreamChunk(const QString &chunk);

    /**
     * @brief Handle streaming error from LLM
     * @param error Error message
     */
    void handleStreamError(const QString &error, QLLMStreamError details);
    void scheduleStreamRetry(
        const ActiveRunPtr &run, const QString &error, int delayMs, int attempt, int maxAttempts);
    bool hasResponseText(const ActiveRunPtr &run) const;
    void retryStreamWithCorrection(
        const ActiveRunPtr &run,
        const QString      &error,
        bool                allowPartialText = false,
        bool                outputLimit      = false);

    /**
     * @brief Handle reasoning chunk from LLM
     * @param chunk Reasoning content chunk
     */
    void handleReasoningChunk(const QString &chunk);

    /* estimateMessagesTokens / estimateTotalTokens declared public above */

    /* buildSystemPromptWithMemory declared public above */

    /* Compaction failure tracking */
};

#endif // QSOCAGENT_H
