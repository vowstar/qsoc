// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

#ifndef QSOCSESSION_H
#define QSOCSESSION_H

#include <QByteArray>
#include <QDateTime>
#include <QList>
#include <QMap>
#include <QPair>
#include <QString>
#include <QStringList>

#include <nlohmann/json.hpp>

#include <functional>
#include <optional>

/**
 * @brief Per-project agent session storage on disk.
 * @details A session is one append-only JSONL file under
 *          `<projectPath>/.qsoc/sessions/<sessionId>.jsonl`. Each line is a
 *          standalone JSON object with a `type` discriminator:
 *
 *            {"type":"meta","key":"created","value":"2026-04-11T10:00:00Z"}
 *            {"type":"meta","key":"first_prompt","value":"analyze the bus..."}
 *            {"type":"message","role":"user","content":"..."}
 *            {"type":"message","role":"assistant","content":"...","tool_calls":[...]}
 *            {"type":"message","role":"tool","tool_call_id":"...","content":"..."}
 *
 *          Sessions live inside the project directory so moving the project
 *          carries its history.
 */
class QSocSession
{
public:
    enum class StorageMode {
        Auto,
        Fresh,
        Existing,
    };

    enum class RunEvent {
        Invalid,
        Started,
        Checkpoint,
        ToolStarted,
        Completed,
        RetryDeferred,
        Error,
        Aborted,
    };

    struct RunRecord
    {
        QString     runId;
        RunEvent    event = RunEvent::Invalid;
        QString     input;
        QString     goalId;
        QString     toolCallId;
        QStringList startedToolCallIds;
        int         messageCount = -1;
        QString     historyDigest;
        qint64      retryNotBeforeMs    = 0;
        int         recoveryCompactions = 0;
        bool        recoveryCorrected   = false;
        bool        inputReplaySafe     = false;
        bool        contextPresent      = false;
        QString     modelId;
        QString     effortLevel;
        QString     toolPresentation = QStringLiteral("direct");
        bool        planMode         = false;
        bool        remoteMode       = false;
        bool        remoteReadOnly   = false;
        QString     remoteName;
        QString     remoteAlias; /* The name the user bound by; empty in older records. */
        QString     projectRoot;
        QString     workingDir;

        bool isRunning() const
        {
            return event == RunEvent::Started || event == RunEvent::Checkpoint
                   || event == RunEvent::ToolStarted || event == RunEvent::RetryDeferred;
        }
    };

    /**
     * @brief Lightweight metadata extracted by walking the session directory
     *        without parsing every entry. Used to render the resume picker.
     */
    struct Info
    {
        QString   id;
        QString   path;
        QDateTime createdAt;
        QDateTime lastModified;
        QString   firstPrompt;
        QString   title; /* User-assigned display name (/rename) */
        QString   branch;
        int       messageCount = 0;
    };

    /**
     * @brief Construct a session bound to a JSONL file path. The file is not
     *        created until the first durable record is appended; meta entries
     *        recorded before that point are buffered in memory and flushed
     *        together with that record, so a REPL that opens and
     *        exits without any user activity leaves no JSONL on disk.
     *        Fresh mode claims the leaf with NewOnly on its first durable
     *        record; Existing mode accepts only a regular, non-symlink leaf.
     */
    QSocSession(QString sessionId, QString filePath, StorageMode storageMode = StorageMode::Auto);

    QString id() const { return sessionIdValue; }
    QString filePath() const { return filePathValue; }

    /**
     * @brief Shell command that resumes this session from @p workingDir.
     * @details Adds `-d <projectPath>` only when the project is not
     *          @p workingDir, adds `--ssh` and `--workspace` when both remote
     *          values are set, and quotes arguments the shell would split.
     * @return Empty until the session has a record on disk.
     */
    QString resumeCommand(
        const QString &program,
        const QString &projectPath,
        const QString &workingDir,
        const QString &sshTarget    = QString(),
        const QString &sshWorkspace = QString()) const;

    /** @brief Install a guard that must succeed immediately before any disk write. */
    void setWriteBarrier(std::function<bool()> barrier);

    /** @brief Run that guard now: lock the session and bind its storage. */
    bool prepareWrite() const;

    /**
     * @brief Append a single OpenAI-style message to the session JSONL.
     * @details On the first call, any buffered meta entries are flushed
     *          ahead of the message so the on-disk order matches the call
     *          order. The message JSON is wrapped as
     *          `{"type":"message", ...message fields}` so loaders can
     *          quickly discriminate from meta entries on the same file.
     */
    bool appendMessage(const nlohmann::json &message);

    /**
     * @brief Append a metadata key/value pair. Latest wins on load.
     * @details Buffered until the first durable record is appended; the buffer
     *          is then flushed in insertion order. Calling appendMeta
     *          alone never creates the on-disk file.
     */
    bool appendMeta(const QString &key, const QString &value);

    /** @brief Atomically replace the transcript with the supplied metadata. */
    bool replaceWithMeta(const QList<QPair<QString, QString>> &metadata);

    /**
     * @brief Append one main-agent run lifecycle event.
     * @details Checkpoint records retain the input and goal binding from the
     *          matching started record when loaded.
     */
    bool appendRun(const RunRecord &record);

    /**
     * @brief Append a complete conversation snapshot without rewriting the file.
     * @details Loaders replace messages accumulated before this record, then
     *          continue applying later message records.
     */
    bool appendSnapshot(const nlohmann::json &messages);

    /**
     * @brief Replace the entire JSONL with the given message list. Used by
     *        full rewrites when the agent compacts in place.
     */
    bool rewriteMessages(const nlohmann::json &messages);

    /**
     * @brief Load a session JSONL into a flat OpenAI-style message array.
     * @return Empty array on failure or if the file does not exist.
     */
    static nlohmann::json loadMessages(const QString &filePath);

    /**
     * @brief Return a stable digest for a persisted message array.
     * @return Empty when messages is not a serializable array.
     */
    static QString historyDigest(const nlohmann::json &messages);

    /**
     * @brief Create an atomic local authorization claim for an interrupted run.
     */
    static bool createRecoveryClaim(const QString &runId);

    /**
     * @brief Return whether an exact local authorization claim exists.
     */
    static bool hasRecoveryClaim(const QString &runId);

    /**
     * @brief Remove an existing local authorization claim.
     */
    static bool removeRecoveryClaim(const QString &runId);

    /**
     * @brief Load the newest run and fold its lifecycle records.
     * @return Empty when the session predates run records. A record with
     *         RunEvent::Invalid means a parsed run record was malformed.
     */
    static std::optional<RunRecord> latestRun(const QString &filePath);

    /**
     * @brief Read the latest value of a meta key from a session JSONL.
     * @details Walks every line (latest wins) so it sees meta written after
     *          the file head, unlike readInfo(). Empty when absent.
     */
    static QString readMeta(const QString &filePath, const QString &key);

    /**
     * @brief Read several meta keys in a single file scan (latest wins).
     * @details One pass instead of one per key, for hot paths that need
     *          multiple metas at once. Absent keys are omitted from the map.
     */
    static QMap<QString, QString> readMetas(const QString &filePath, const QStringList &keys);

    /**
     * @brief Read just enough of a session file to populate Info without
     *        building the message list. Reads up to ~16 KB from the head
     *        for meta + first prompt detection, plus filesystem mtime.
     */
    static Info readInfo(const QString &filePath);

    /**
     * @brief List all sessions under <projectPath>/.qsoc/sessions/, newest
     *        first by mtime.
     */
    static QList<Info> listAll(const QString &projectPath);

    /**
     * @brief Resolve a session id (full or unique prefix) against the
     *        project's session directory.
     * @return Empty string when no unique match is found.
     */
    static QString resolveId(const QString &projectPath, const QString &idOrPrefix);

    /** @brief Outcome of a resume request, shared by --resume and /resume. */
    struct ResumeTarget
    {
        enum class Kind {
            Pick,    /* No query: choose from `choices` */
            Load,    /* Query matched `id` */
            Empty,   /* No query and no saved session other than the current one */
            NoMatch, /* Query matched no session, or more than one */
            Current, /* Query matched the active session `id` */
        };
        Kind        kind = Kind::Empty;
        QString     id;
        QList<Info> choices;
    };

    /**
     * @brief Resolve a resume query against the project's saved sessions.
     * @param query Id, unique prefix, title, or branch; empty asks for a pick.
     * @param currentId Active session, excluded from the choices.
     */
    static ResumeTarget resolveResume(
        const QString &projectPath, const QString &query, const QString &currentId = QString());

    /**
     * @brief Compute the canonical sessions directory for a project.
     */
    static QString sessionsDir(const QString &projectPath);

    /**
     * @brief Generate a fresh session id (UUID v4 without braces).
     */
    static QString generateId();

private:
    bool flushPendingMeta();
    bool appendRecord(const nlohmann::json &line);
    bool writeFreshPayload(const QByteArray &payload);

    QString                        sessionIdValue;
    QString                        filePathValue;
    QList<QPair<QString, QString>> pendingMeta; /* Flushed on first durable record */
    std::function<bool()>          writeBarrier;
    StorageMode                    storageModeValue = StorageMode::Auto;
    bool                           persisted        = false;
};

#endif // QSOCSESSION_H
