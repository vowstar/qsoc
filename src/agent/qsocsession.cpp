// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

#include "agent/qsocsession.h"
#include "common/qsocmessageauthority.h"

#include "agent/qsocprivatefile.h"
#include "common/qsocpaths.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QUuid>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <utility>

namespace {

constexpr qint64 LITE_READ_BUDGET = 64 * 1024;

QString isoNow()
{
    return QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
}

bool validRecoveryClaimId(const QString &runId)
{
    return !runId.trimmed().isEmpty();
}

QString recoveryClaimDir()
{
    const QString base = QSocPaths::dataRoot();
    return base.isEmpty() ? QString() : QDir(base).filePath(QStringLiteral("recovery-claims"));
}

QString recoveryClaimPath(const QString &runId)
{
    if (!validRecoveryClaimId(runId)) {
        return {};
    }
    const QString directory = recoveryClaimDir();
    if (directory.isEmpty()) {
        return {};
    }
    const QByteArray name
        = QCryptographicHash::hash(runId.toUtf8(), QCryptographicHash::Sha256).toHex();
    return QDir(directory).filePath(QString::fromLatin1(name) + QStringLiteral(".claim"));
}

std::optional<QByteArray> jsonLinePayload(const nlohmann::json &line)
{
    QByteArray payload;
    try {
        payload = QByteArray::fromStdString(line.dump());
    } catch (const nlohmann::json::exception &) {
        return std::nullopt;
    }
    payload.append('\n');
    return payload;
}

bool sessionPathIsRegular(const QString &filePath)
{
    const QFileInfo info(filePath);
    return info.isFile() && !info.isSymLink();
}

/* Keep a project's session data out of version control. An existing
 * .qsoc/.gitignore belongs to the user and is left alone. */
void ensureSessionIgnore(const QDir &sessions)
{
    QDir qsocDir = sessions;
    if (sessions.dirName() != QStringLiteral("sessions") || !qsocDir.cdUp()
        || qsocDir.dirName() != QStringLiteral(".qsoc")) {
        return;
    }
    QFile ignore(qsocDir.filePath(QStringLiteral(".gitignore")));
    if (ignore.exists() || QFileInfo(ignore.fileName()).isSymLink()
        || !ignore.open(QIODevice::WriteOnly | QIODevice::Text | QIODevice::NewOnly)) {
        return;
    }
    ignore.write("sessions/\nfile-history/\n");
}

/* Sessions hold conversation text and tool output: owner-only. */
bool ensureSessionDir(const QString &filePath)
{
    const QDir parent = QFileInfo(filePath).absoluteDir();
    if (!QSocPrivateFile::makeDir(parent.absolutePath())) {
        return false;
    }
    ensureSessionIgnore(parent);
    return true;
}

nlohmann::json messageEnvelope(const nlohmann::json &message)
{
    nlohmann::json line;
    line["type"] = "message";
    line["ts"]   = isoNow().toStdString();
    /* Merge user message fields directly so loaders can pass each line
     * straight through to the agent's chat array after stripping the
     * type/ts envelope. */
    for (auto it = message.begin(); it != message.end(); ++it) {
        line[it.key()] = it.value();
    }
    return line;
}

bool appendJsonLine(const QString &filePath, const nlohmann::json &line)
{
    if (!ensureSessionDir(filePath)) {
        return false;
    }

    QFile file(filePath);
    if (!file.open(QIODevice::ReadWrite | QIODevice::Append)) {
        return false;
    }
    QSocPrivateFile::restrict(file);
    const auto payload = jsonLinePayload(line);
    if (!payload.has_value()) {
        return false;
    }
    const qint64 size = file.size();
    if (size > 0) {
        if (!file.seek(size - 1)) {
            return false;
        }
        const QByteArray last = file.read(1);
        if (last.size() != 1 || !file.seek(size)) {
            return false;
        }
        if (last != QByteArrayLiteral("\n") && file.write("\n", 1) != 1) {
            return false;
        }
    }
    return file.write(*payload) == payload->size() && file.flush();
}

QString runEventName(QSocSession::RunEvent event)
{
    switch (event) {
    case QSocSession::RunEvent::Started:
        return QStringLiteral("started");
    case QSocSession::RunEvent::Checkpoint:
        return QStringLiteral("checkpoint");
    case QSocSession::RunEvent::ToolStarted:
        return QStringLiteral("tool_started");
    case QSocSession::RunEvent::Completed:
        return QStringLiteral("completed");
    case QSocSession::RunEvent::RetryDeferred:
        return QStringLiteral("retry_deferred");
    case QSocSession::RunEvent::Error:
        return QStringLiteral("error");
    case QSocSession::RunEvent::Aborted:
        return QStringLiteral("aborted");
    case QSocSession::RunEvent::Invalid:
        break;
    }
    return {};
}

std::optional<QSocSession::RunEvent> parseRunEvent(const nlohmann::json &value)
{
    if (!value.is_string()) {
        return std::nullopt;
    }
    const QString raw = QString::fromStdString(value.get<std::string>());
    if (raw == QStringLiteral("started")) {
        return QSocSession::RunEvent::Started;
    }
    if (raw == QStringLiteral("checkpoint")) {
        return QSocSession::RunEvent::Checkpoint;
    }
    if (raw == QStringLiteral("tool_started")) {
        return QSocSession::RunEvent::ToolStarted;
    }
    if (raw == QStringLiteral("completed")) {
        return QSocSession::RunEvent::Completed;
    }
    if (raw == QStringLiteral("retry_deferred")) {
        return QSocSession::RunEvent::RetryDeferred;
    }
    if (raw == QStringLiteral("error")) {
        return QSocSession::RunEvent::Error;
    }
    if (raw == QStringLiteral("aborted")) {
        return QSocSession::RunEvent::Aborted;
    }
    return std::nullopt;
}

bool validRunContext(const QSocSession::RunRecord &record)
{
    return record.contextPresent && !record.projectRoot.trimmed().isEmpty()
           && !record.workingDir.trimmed().isEmpty() && !record.modelId.trimmed().isEmpty()
           && record.remoteMode == !record.remoteName.trimmed().isEmpty()
           && (!record.remoteReadOnly || record.remoteMode)
           && (record.toolPresentation == "direct" || record.toolPresentation == "catalog"
               || record.toolPresentation == "auto");
}

bool parseRunContext(const nlohmann::json &line, QSocSession::RunRecord *record)
{
    if (!line.contains("context")) {
        record->contextPresent = false;
        return true;
    }
    const nlohmann::json &context = line["context"];
    if (!context.is_object() || !context.contains("model_id") || !context["model_id"].is_string()
        || !context.contains("effort_level") || !context["effort_level"].is_string()
        || !context.contains("plan_mode") || !context["plan_mode"].is_boolean()
        || !context.contains("remote_mode") || !context["remote_mode"].is_boolean()
        || !context.contains("remote_name") || !context["remote_name"].is_string()
        || !context.contains("project_root") || !context["project_root"].is_string()
        || !context.contains("working_dir") || !context["working_dir"].is_string()) {
        return false;
    }

    if (context.contains("remote_alias")) {
        if (!context["remote_alias"].is_string())
            return false;
        record->remoteAlias = QString::fromStdString(context["remote_alias"].get<std::string>());
    }
    if (context.contains("remote_read_only")) {
        if (!context["remote_read_only"].is_boolean()) {
            return false;
        }
        record->remoteReadOnly = context["remote_read_only"].get<bool>();
    }
    if (context.contains("tool_presentation")) {
        if (!context["tool_presentation"].is_string())
            return false;
        record->toolPresentation = QString::fromStdString(
            context["tool_presentation"].get<std::string>());
    }
    record->contextPresent = true;
    record->modelId        = QString::fromStdString(context["model_id"].get<std::string>());
    record->effortLevel    = QString::fromStdString(context["effort_level"].get<std::string>());
    record->planMode       = context["plan_mode"].get<bool>();
    record->remoteMode     = context["remote_mode"].get<bool>();
    record->remoteName     = QString::fromStdString(context["remote_name"].get<std::string>());
    record->projectRoot    = QString::fromStdString(context["project_root"].get<std::string>());
    record->workingDir     = QString::fromStdString(context["working_dir"].get<std::string>());
    return validRunContext(*record);
}

bool messageNeedsSanitize(const nlohmann::json &message)
{
    return message.is_object() && message.contains("role") && message["role"] == "assistant"
           && message.contains("content") && message["content"].is_null()
           && !message.contains("tool_calls");
}

void sanitizeLoadedMessage(nlohmann::json *message)
{
    if (messageNeedsSanitize(*message)) {
        (*message)["content"] = "";
    }
}

void trimLineEnding(QByteArray &line)
{
    while (!line.isEmpty() && (line.endsWith('\n') || line.endsWith('\r'))) {
        line.chop(1);
    }
}

bool isCandidateType(QByteArrayView line, QByteArrayView quotedType)
{
    return line.contains(quotedType) || line.contains("\\u");
}

} // namespace

QSocSession::QSocSession(QString sessionId, QString filePath, StorageMode storageMode)
    : sessionIdValue(std::move(sessionId))
    , filePathValue(std::move(filePath))
    , storageModeValue(storageMode)
{
    const QFileInfo info(filePathValue);
    if (storageModeValue == StorageMode::Auto) {
        storageModeValue = info.exists() || info.isSymLink() ? StorageMode::Existing
                                                             : StorageMode::Fresh;
    }
    persisted = storageModeValue == StorageMode::Existing && sessionPathIsRegular(filePathValue);
}

void QSocSession::setWriteBarrier(std::function<bool()> barrier)
{
    writeBarrier = std::move(barrier);
}

bool QSocSession::prepareWrite() const
{
    if (storageModeValue == StorageMode::Existing) {
        if (!sessionPathIsRegular(filePathValue)) {
            return false;
        }
    }
    return !writeBarrier || writeBarrier();
}

bool QSocSession::writeFreshPayload(const QByteArray &payload)
{
    if (!ensureSessionDir(filePathValue)) {
        return false;
    }
    QFile file(filePathValue);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text | QIODevice::NewOnly)) {
        return false;
    }
    QSocPrivateFile::restrict(file);
    if (file.write(payload) != payload.size() || !file.flush()) {
        return false;
    }
    file.close();
    pendingMeta.clear();
    storageModeValue = StorageMode::Existing;
    persisted        = true;
    return true;
}

bool QSocSession::appendRecord(const nlohmann::json &line)
{
    if (!persisted && storageModeValue == StorageMode::Fresh) {
        QByteArray payload;
        for (const auto &kv : std::as_const(pendingMeta)) {
            nlohmann::json metaLine;
            metaLine["type"]   = "meta";
            metaLine["ts"]     = isoNow().toStdString();
            metaLine["key"]    = kv.first.toStdString();
            metaLine["value"]  = kv.second.toStdString();
            const auto encoded = jsonLinePayload(metaLine);
            if (!encoded.has_value()) {
                return false;
            }
            payload.append(*encoded);
        }
        const auto encoded = jsonLinePayload(line);
        if (!encoded.has_value()) {
            return false;
        }
        payload.append(*encoded);
        return writeFreshPayload(payload);
    }
    if (!flushPendingMeta() || !appendJsonLine(filePathValue, line)) {
        return false;
    }
    storageModeValue = StorageMode::Existing;
    persisted        = true;
    return true;
}

bool QSocSession::flushPendingMeta()
{
    if (persisted) {
        return true;
    }
    if (pendingMeta.isEmpty()) {
        return true;
    }
    for (const auto &kv : std::as_const(pendingMeta)) {
        nlohmann::json metaLine;
        metaLine["type"]  = "meta";
        metaLine["ts"]    = isoNow().toStdString();
        metaLine["key"]   = kv.first.toStdString();
        metaLine["value"] = kv.second.toStdString();
        if (!appendJsonLine(filePathValue, metaLine)) {
            return false;
        }
    }
    pendingMeta.clear();
    storageModeValue = StorageMode::Existing;
    persisted        = true;
    return true;
}

bool QSocSession::appendMessage(const nlohmann::json &message)
{
    if (!prepareWrite()) {
        return false;
    }
    return appendRecord(messageEnvelope(message));
}

bool QSocSession::appendMeta(const QString &key, const QString &value)
{
    if (!persisted) {
        if (storageModeValue == StorageMode::Existing) {
            return false;
        }
        pendingMeta.append(qMakePair(key, value));
        return true;
    }
    if (!prepareWrite()) {
        return false;
    }
    nlohmann::json line;
    line["type"]  = "meta";
    line["ts"]    = isoNow().toStdString();
    line["key"]   = key.toStdString();
    line["value"] = value.toStdString();
    return appendJsonLine(filePathValue, line);
}

bool QSocSession::replaceWithMeta(const QList<QPair<QString, QString>> &metadata)
{
    if (!prepareWrite()) {
        return false;
    }
    QByteArray payload;
    for (const auto &entry : metadata) {
        nlohmann::json line;
        line["type"]       = "meta";
        line["ts"]         = isoNow().toStdString();
        line["key"]        = entry.first.toStdString();
        line["value"]      = entry.second.toStdString();
        const auto encoded = jsonLinePayload(line);
        if (!encoded.has_value()) {
            return false;
        }
        payload.append(*encoded);
    }
    if (!persisted && storageModeValue == StorageMode::Fresh) {
        return writeFreshPayload(payload);
    }
    if (!ensureSessionDir(filePathValue)) {
        return false;
    }
    QSaveFile file(filePathValue);
    file.setDirectWriteFallback(false);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        return false;
    }
    QSocPrivateFile::restrict(file);
    if (file.write(payload) != payload.size()) {
        file.cancelWriting();
        return false;
    }
    if (!file.commit()) {
        return false;
    }
    pendingMeta.clear();
    storageModeValue = StorageMode::Existing;
    persisted        = true;
    return true;
}

bool QSocSession::appendRun(const RunRecord &record)
{
    const QString event = runEventName(record.event);
    if (record.runId.trimmed().isEmpty() || event.isEmpty()
        || (record.event == RunEvent::Started && !record.contextPresent)
        || (record.event == RunEvent::Started && record.messageCount < 0)
        || (record.event == RunEvent::Started && record.historyDigest.trimmed().isEmpty())
        || (record.event == RunEvent::RetryDeferred && record.historyDigest.trimmed().isEmpty())
        || (record.contextPresent && !validRunContext(record))
        || (record.event == RunEvent::ToolStarted && record.toolCallId.trimmed().isEmpty())) {
        return false;
    }
    if (!prepareWrite()) {
        return false;
    }

    nlohmann::json line;
    line["type"]   = "run";
    line["ts"]     = isoNow().toStdString();
    line["run_id"] = record.runId.toStdString();
    line["event"]  = event.toStdString();
    if (record.event == RunEvent::Started || !record.input.isEmpty()) {
        line["input"] = record.input.toStdString();
    }
    if (record.event == RunEvent::Started || !record.goalId.isEmpty()) {
        line["goal_id"] = record.goalId.toStdString();
    }
    if (record.event == RunEvent::Started) {
        line["message_count"]     = record.messageCount;
        line["history_digest"]    = record.historyDigest.toStdString();
        line["input_replay_safe"] = record.inputReplaySafe;
    }
    if (record.event == RunEvent::RetryDeferred) {
        line["history_digest"] = record.historyDigest.toStdString();
    }
    if (record.retryNotBeforeMs > 0 || record.recoveryCompactions > 0 || record.recoveryCorrected) {
        line["recovery"]
            = {{"not_before_ms", record.retryNotBeforeMs},
               {"compactions", record.recoveryCompactions},
               {"corrected", record.recoveryCorrected}};
    }
    if (record.contextPresent) {
        line["context"] = {
            {"model_id", record.modelId.toStdString()},
            {"effort_level", record.effortLevel.toStdString()},
            {"tool_presentation", record.toolPresentation.toStdString()},
            {"plan_mode", record.planMode},
            {"remote_mode", record.remoteMode},
            {"remote_read_only", record.remoteReadOnly},
            {"remote_name", record.remoteName.toStdString()},
            {"remote_alias", record.remoteAlias.toStdString()},
            {"project_root", record.projectRoot.toStdString()},
            {"working_dir", record.workingDir.toStdString()},
        };
    }
    if (!record.toolCallId.isEmpty()) {
        line["tool_call_id"] = record.toolCallId.toStdString();
    }
    return appendRecord(line);
}

bool QSocSession::appendSnapshot(const nlohmann::json &messages)
{
    if (!messages.is_array() || !prepareWrite()) {
        return false;
    }
    nlohmann::json line;
    line["type"]     = "snapshot";
    line["ts"]       = isoNow().toStdString();
    line["messages"] = messages;
    return appendRecord(line);
}

bool QSocSession::rewriteMessages(const nlohmann::json &messages)
{
    const bool emptyRewrite = !messages.is_array() || messages.empty();

    /* /clear on a still-empty session is a no-op: nothing on disk to
     * truncate, and creating a zero-message file would leave the same
     * orphan the lazy-persist path is trying to avoid. */
    if (!persisted && emptyRewrite) {
        pendingMeta.clear();
        return true;
    }
    if (!prepareWrite()) {
        return false;
    }

    QByteArray payload;
    if (messages.is_array()) {
        for (const auto &msg : messages) {
            const auto encoded = jsonLinePayload(messageEnvelope(msg));
            if (!encoded.has_value()) {
                return false;
            }
            payload.append(*encoded);
        }
    }
    if (!persisted && storageModeValue == StorageMode::Fresh) {
        return writeFreshPayload(payload);
    }

    if (!ensureSessionDir(filePathValue)) {
        return false;
    }

    QSaveFile file(filePathValue);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        return false;
    }
    QSocPrivateFile::restrict(file);
    if (file.write(payload) != payload.size()) {
        file.cancelWriting();
        return false;
    }
    if (!file.commit()) {
        return false;
    }
    storageModeValue = StorageMode::Existing;
    persisted        = true;
    pendingMeta.clear();
    return true;
}

QString QSocSession::readMeta(const QString &filePath, const QString &key)
{
    return readMetas(filePath, {key}).value(key);
}

QMap<QString, QString> QSocSession::readMetas(const QString &filePath, const QStringList &keys)
{
    QMap<QString, QString> out;
    if (keys.isEmpty() || !sessionPathIsRegular(filePath)) {
        return out;
    }
    QFile file(filePath);
    if (!file.exists() || !file.open(QIODevice::ReadOnly)) {
        return out;
    }
    QSet<QString> wanted(keys.begin(), keys.end());
    while (!file.atEnd()) {
        QByteArray line = file.readLine();
        trimLineEnding(line);
        if (line.isEmpty() || !isCandidateType(line, "\"meta\"")) {
            continue;
        }
        try {
            const nlohmann::json doc = nlohmann::json::parse(line.cbegin(), line.cend());
            if (!doc.is_object() || doc.value("type", std::string()) != "meta"
                || !doc.contains("value")) {
                continue;
            }
            const QString key = QString::fromStdString(doc.value("key", std::string()));
            if (wanted.contains(key)) {
                /* Latest line wins; keep scanning to the end. */
                out[key] = QString::fromStdString(doc["value"].get<std::string>());
            }
        } catch (...) {
            continue;
        }
    }
    file.close();
    return out;
}

nlohmann::json QSocSession::loadMessages(const QString &filePath)
{
    nlohmann::json messages = nlohmann::json::array();
    if (!sessionPathIsRegular(filePath)) {
        return messages;
    }
    QFile file(filePath);
    if (!file.exists() || !file.open(QIODevice::ReadOnly)) {
        return messages;
    }

    QList<qint64> snapshotOffsets;
    while (!file.atEnd()) {
        const qint64     offset = file.pos();
        const QByteArray line   = file.readLine();
        if (isCandidateType(line, "\"snapshot\"")) {
            snapshotOffsets.append(offset);
        }
    }

    qint64 resumeOffset = 0;
    int    probeMisses  = 0;
    for (auto it = snapshotOffsets.crbegin(); it != snapshotOffsets.crend(); ++it) {
        if (!file.seek(*it)) {
            continue;
        }
        QByteArray line = file.readLine();
        trimLineEnding(line);
        if (line.isEmpty()) {
            continue;
        }
        try {
            nlohmann::json doc = nlohmann::json::parse(line.cbegin(), line.cend());
            if (doc.is_object() && doc.value("type", std::string()) == "snapshot"
                && doc.contains("messages") && doc["messages"].is_array()) {
                messages = std::move(doc["messages"]);
                for (auto &message : messages) {
                    sanitizeLoadedMessage(&message);
                }
                resumeOffset = file.pos();
                break;
            }
        } catch (...) {
            /* Ignore malformed or non-snapshot candidates. */
        }
        if (++probeMisses >= 16) {
            break;
        }
    }

    if (!file.seek(resumeOffset)) {
        file.close();
        return messages;
    }
    while (!file.atEnd()) {
        QByteArray line = file.readLine();
        trimLineEnding(line);
        if (line.isEmpty()
            || (!isCandidateType(line, "\"message\"") && !isCandidateType(line, "\"snapshot\""))) {
            continue;
        }
        try {
            nlohmann::json doc = nlohmann::json::parse(line.cbegin(), line.cend());
            if (!doc.is_object() || !doc.contains("type") || !doc["type"].is_string()) {
                continue;
            }
            const std::string &type = doc["type"].get_ref<const std::string &>();
            if (type == "snapshot") {
                if (!doc.contains("messages") || !doc["messages"].is_array()) {
                    continue;
                }
                messages = std::move(doc["messages"]);
                for (auto &message : messages) {
                    sanitizeLoadedMessage(&message);
                }
                continue;
            }
            if (type != "message") {
                continue;
            }
            /* Strip envelope keys before handing to the agent. */
            doc.erase("type");
            doc.erase("ts");
            sanitizeLoadedMessage(&doc);
            messages.push_back(std::move(doc));
        } catch (...) {
            /* Skip malformed lines, including a torn final write. */
            continue;
        }
    }
    file.close();
    return messages;
}

QString QSocSession::historyDigest(const nlohmann::json &messages)
{
    if (!messages.is_array()) {
        return {};
    }
    try {
        QCryptographicHash hash(QCryptographicHash::Sha256);
        hash.addData(QByteArrayView("[", 1));
        bool first = true;
        for (const auto &message : messages) {
            if (!first) {
                hash.addData(QByteArrayView(",", 1));
            }
            first = false;
            std::string dumped;
            if (messageNeedsSanitize(message)) {
                nlohmann::json copy = message;
                sanitizeLoadedMessage(&copy);
                dumped = copy.dump();
            } else {
                dumped = message.dump();
            }
            hash.addData(QByteArrayView(dumped.data(), static_cast<qsizetype>(dumped.size())));
        }
        hash.addData(QByteArrayView("]", 1));
        return QString::fromLatin1(hash.result().toHex());
    } catch (const nlohmann::json::exception &) {
        return {};
    }
}

bool QSocSession::createRecoveryClaim(const QString &runId)
{
    const QString path = recoveryClaimPath(runId);
    if (path.isEmpty()) {
        return false;
    }
    if (!QSocPrivateFile::makeDir(QFileInfo(path).absolutePath())) {
        return false;
    }

    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        return false;
    }
    QSocPrivateFile::restrict(file);
    const QByteArray content = runId.toUtf8();
    if (file.write(content) != content.size()) {
        file.cancelWriting();
        return false;
    }
    return file.commit();
}

bool QSocSession::hasRecoveryClaim(const QString &runId)
{
    const QString   path = recoveryClaimPath(runId);
    const QFileInfo info(path);
    if (path.isEmpty() || !info.isFile() || info.isSymLink()) {
        return false;
    }
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return false;
    }
    return file.readAll() == runId.toUtf8();
}

bool QSocSession::removeRecoveryClaim(const QString &runId)
{
    const QString path = recoveryClaimPath(runId);
    return !path.isEmpty() && QFileInfo::exists(path) && QFile::remove(path);
}

std::optional<QSocSession::RunRecord> QSocSession::latestRun(const QString &filePath)
{
    std::optional<RunRecord> current;
    if (!sessionPathIsRegular(filePath)) {
        return current;
    }
    QFile file(filePath);
    if (!file.exists() || !file.open(QIODevice::ReadOnly)) {
        return current;
    }

    while (!file.atEnd()) {
        QByteArray rawLine = file.readLine();
        trimLineEnding(rawLine);
        if (rawLine.isEmpty()) {
            continue;
        }
        nlohmann::json line;
        try {
            line = nlohmann::json::parse(rawLine.cbegin(), rawLine.cend());
        } catch (const nlohmann::json::exception &) {
            if (current.has_value()) {
                RunRecord invalid;
                invalid.runId = current->runId;
                invalid.event = RunEvent::Invalid;
                current       = invalid;
            }
            continue;
        }
        if (!line.is_object() || !line.contains("type") || !line["type"].is_string()) {
            if (current.has_value()) {
                RunRecord invalid;
                invalid.runId = current->runId;
                invalid.event = RunEvent::Invalid;
                current       = invalid;
            }
            continue;
        }
        if (line["type"].get_ref<const std::string &>() != "run") {
            continue;
        }

        RunRecord invalid;
        invalid.event = RunEvent::Invalid;
        if (!line.contains("run_id") || !line["run_id"].is_string() || !line.contains("event")) {
            current = invalid;
            continue;
        }
        const QString runId = QString::fromStdString(line["run_id"].get<std::string>());
        const auto    event = parseRunEvent(line["event"]);
        invalid.runId       = runId;
        if (runId.trimmed().isEmpty() || !event.has_value()) {
            current = invalid;
            continue;
        }

        if (*event == RunEvent::Started) {
            RunRecord started;
            started.runId = runId;
            started.event = *event;
            if (line.contains("input") && line["input"].is_string()) {
                started.input = QString::fromStdString(line["input"].get<std::string>());
            } else if (line.contains("input")) {
                current = invalid;
                continue;
            }
            if (line.contains("goal_id") && line["goal_id"].is_string()) {
                started.goalId = QString::fromStdString(line["goal_id"].get<std::string>());
            } else if (line.contains("goal_id")) {
                current = invalid;
                continue;
            }
            if (line.contains("message_count")) {
                const nlohmann::json &count = line["message_count"];
                if (count.is_number_unsigned()) {
                    const auto value = count.get<std::uint64_t>();
                    if (value > static_cast<std::uint64_t>(std::numeric_limits<int>::max())) {
                        current = invalid;
                        continue;
                    }
                    started.messageCount = static_cast<int>(value);
                } else if (count.is_number_integer()) {
                    const auto value = count.get<std::int64_t>();
                    if (value < 0 || value > std::numeric_limits<int>::max()) {
                        current = invalid;
                        continue;
                    }
                    started.messageCount = static_cast<int>(value);
                } else {
                    current = invalid;
                    continue;
                }
            }
            if (line.contains("history_digest") && line["history_digest"].is_string()) {
                started.historyDigest = QString::fromStdString(
                    line["history_digest"].get<std::string>());
                if (started.historyDigest.trimmed().isEmpty()) {
                    current = invalid;
                    continue;
                }
            } else if (line.contains("history_digest")) {
                current = invalid;
                continue;
            }
            if (line.contains("input_replay_safe")) {
                if (!line["input_replay_safe"].is_boolean()) {
                    current = invalid;
                    continue;
                }
                started.inputReplaySafe = line["input_replay_safe"].get<bool>();
            }
            if (!parseRunContext(line, &started)) {
                current = invalid;
                continue;
            }
            current = started;
            continue;
        }

        if (!current.has_value() || current->event == RunEvent::Invalid || current->runId != runId) {
            current = invalid;
            continue;
        }
        if (line.contains("context") && !parseRunContext(line, &*current)) {
            current = invalid;
            continue;
        }
        if (line.contains("input")) {
            if (!line["input"].is_string()) {
                current = invalid;
                continue;
            }
            current->input = QString::fromStdString(line["input"].get<std::string>());
        }
        if (line.contains("goal_id")) {
            if (!line["goal_id"].is_string()) {
                current = invalid;
                continue;
            }
            current->goalId = QString::fromStdString(line["goal_id"].get<std::string>());
        }
        current->event = *event;
        current->toolCallId.clear();
        current->retryNotBeforeMs    = 0;
        current->recoveryCompactions = 0;
        current->recoveryCorrected   = false;
        if (const auto recovery = line.find("recovery"); recovery != line.end()) {
            if (!recovery->is_object() || !recovery->contains("not_before_ms")
                || !recovery->at("not_before_ms").is_number_integer()
                || !recovery->contains("compactions")
                || !recovery->at("compactions").is_number_integer()
                || !recovery->contains("corrected") || !recovery->at("corrected").is_boolean()) {
                current = invalid;
                continue;
            }
            const qint64 notBefore   = recovery->at("not_before_ms").get<qint64>();
            const qint64 compactions = recovery->at("compactions").get<qint64>();
            if (notBefore < 0 || compactions < 0 || compactions > std::numeric_limits<int>::max()) {
                current = invalid;
                continue;
            }
            current->retryNotBeforeMs    = notBefore;
            current->recoveryCompactions = static_cast<int>(compactions);
            current->recoveryCorrected   = recovery->at("corrected").get<bool>();
        }
        if (*event == RunEvent::RetryDeferred) {
            if (!line.contains("history_digest") || !line["history_digest"].is_string()) {
                current = invalid;
                continue;
            }
            current->historyDigest = QString::fromStdString(
                line["history_digest"].get<std::string>());
        }
        if (*event == RunEvent::Checkpoint || *event == RunEvent::RetryDeferred) {
            current->startedToolCallIds.clear();
        }
        if (*event == RunEvent::ToolStarted) {
            if (!line.contains("tool_call_id") || !line["tool_call_id"].is_string()) {
                current = invalid;
                continue;
            }
            current->toolCallId = QString::fromStdString(line["tool_call_id"].get<std::string>());
            if (current->toolCallId.trimmed().isEmpty()) {
                current = invalid;
            } else if (!current->startedToolCallIds.contains(current->toolCallId)) {
                current->startedToolCallIds.append(current->toolCallId);
            }
        }
    }
    return current;
}

QSocSession::Info QSocSession::readInfo(const QString &filePath)
{
    Info info;
    info.path = filePath;

    QFileInfo fileInfo(filePath);
    if (!sessionPathIsRegular(filePath)) {
        return info;
    }

    info.id           = fileInfo.completeBaseName();
    info.lastModified = fileInfo.lastModified();

    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly)) {
        return info;
    }

    /* Walk the file once. Sessions are typically small (a few KB) so a full
     * read is cheaper than seeking around. We bail early if we exceed the
     * lite budget. Large sessions reuse the metadata that was committed
     * near the top. */
    qint64 bytesRead = 0;
    while (!file.atEnd()) {
        QByteArray line = file.readLine();
        bytesRead += line.size();
        trimLineEnding(line);
        if (line.isEmpty()) {
            continue;
        }
        try {
            nlohmann::json doc = nlohmann::json::parse(line.cbegin(), line.cend());
            if (!doc.is_object() || !doc.contains("type")) {
                continue;
            }
            const std::string type = doc["type"].get<std::string>();
            if (type == "meta" && doc.contains("key") && doc.contains("value")) {
                const QString key   = QString::fromStdString(doc["key"].get<std::string>());
                const QString value = QString::fromStdString(doc["value"].get<std::string>());
                if (key == QStringLiteral("created") && info.createdAt.isNull()) {
                    info.createdAt = QDateTime::fromString(value, Qt::ISODateWithMs);
                    if (!info.createdAt.isValid()) {
                        info.createdAt = QDateTime::fromString(value, Qt::ISODate);
                    }
                } else if (key == QStringLiteral("first_prompt") && info.firstPrompt.isEmpty()) {
                    info.firstPrompt = value;
                } else if (key == QStringLiteral("title")) {
                    /* A manual /rename always wins over an auto title. */
                    info.title = value;
                } else if (key == QStringLiteral("auto_title")) {
                    /* Generated title fills in only when no manual title is
                     * present (regardless of meta-line order). */
                    if (info.title.isEmpty()) {
                        info.title = value;
                    }
                } else if (key == QStringLiteral("branch")) {
                    info.branch = value;
                }
            } else if (type == "message") {
                info.messageCount++;
                /* Backfill first_prompt from the first user message if no
                 * explicit meta record exists. */
                if (info.firstPrompt.isEmpty() && QSocMessageAuthority::isUserRequest(doc)
                    && doc.contains("content") && doc["content"].is_string()) {
                    info.firstPrompt = QString::fromStdString(doc["content"].get<std::string>());
                }
            } else if (type == "snapshot" && doc.contains("messages") && doc["messages"].is_array()) {
                info.messageCount = static_cast<int>(doc["messages"].size());
            }
        } catch (...) {
            continue;
        }
        if (bytesRead > LITE_READ_BUDGET && info.messageCount > 0 && !info.firstPrompt.isEmpty()) {
            /* We have enough for the picker; skip the rest. */
            break;
        }
    }
    file.close();

    if (info.createdAt.isNull()) {
        info.createdAt = fileInfo.birthTime().isValid() ? fileInfo.birthTime() : info.lastModified;
    }
    return info;
}

QList<QSocSession::Info> QSocSession::listAll(const QString &projectPath)
{
    QList<Info> result;
    QDir        dir(sessionsDir(projectPath));
    if (!dir.exists()) {
        return result;
    }
    const auto entries = dir.entryInfoList({QStringLiteral("*.jsonl")}, QDir::Files, QDir::Time);
    result.reserve(entries.size());
    for (const QFileInfo &entry : entries) {
        if (!entry.isFile() || entry.isSymLink()) {
            continue;
        }
        result.append(readInfo(entry.absoluteFilePath()));
    }
    /* Sort by lastModified descending so the most recent session is at the
     * top of the picker even if Qt's QDir::Time ordering disagrees on
     * filesystems with sub-second timestamps. */
    std::sort(result.begin(), result.end(), [](const Info &lhs, const Info &rhs) {
        return lhs.lastModified > rhs.lastModified;
    });
    return result;
}

QString QSocSession::resolveId(const QString &projectPath, const QString &idOrPrefix)
{
    if (idOrPrefix.isEmpty()) {
        return QString();
    }
    const auto sessions = listAll(projectPath);
    QString    match;
    int        hits = 0;
    for (const Info &info : sessions) {
        if (info.id == idOrPrefix) {
            return info.id; /* Exact id wins immediately. */
        }
        /* Beyond an id prefix, match a title or branch substring so a
         * session can be resumed by its human-readable name. */
        const bool byId     = info.id.startsWith(idOrPrefix, Qt::CaseInsensitive);
        const bool byTitle  = !info.title.isEmpty()
                              && info.title.contains(idOrPrefix, Qt::CaseInsensitive);
        const bool byBranch = !info.branch.isEmpty()
                              && info.branch.contains(idOrPrefix, Qt::CaseInsensitive);
        if (byId || byTitle || byBranch) {
            match = info.id;
            hits++;
        }
    }
    if (hits == 1) {
        return match;
    }
    return QString();
}

QString QSocSession::resumeCommand(
    const QString &program,
    const QString &projectPath,
    const QString &workingDir,
    const QString &sshTarget,
    const QString &sshWorkspace) const
{
    const QFileInfo file(filePathValue);
    if (!file.isFile() || file.isSymLink()) {
        return QString();
    }
    const auto quote = [](const QString &arg) {
        static const QRegularExpression plain(QStringLiteral("^[A-Za-z0-9_./:@%+=,-]+$"));
        if (plain.match(arg).hasMatch()) {
            return arg;
        }
        QString quoted = arg;
        quoted.replace(QLatin1Char('\''), QStringLiteral("'\\''"));
        return QLatin1Char('\'') + quoted + QLatin1Char('\'');
    };
    const auto canonical = [](const QString &path) {
        const QFileInfo info(path);
        const QString   resolved = info.canonicalFilePath();
        return resolved.isEmpty() ? info.absoluteFilePath() : resolved;
    };
    QStringList   parts{quote(program), QStringLiteral("agent")};
    const QString project = canonical(projectPath);
    if (project != canonical(workingDir)) {
        parts << QStringLiteral("-d") << quote(project);
    }
    if (!sshTarget.isEmpty() && !sshWorkspace.isEmpty()) {
        parts << QStringLiteral("--ssh") << quote(sshTarget) << QStringLiteral("--workspace")
              << quote(sshWorkspace);
    }
    parts << QStringLiteral("--resume") << quote(sessionIdValue);
    return parts.join(QLatin1Char(' '));
}

QSocSession::ResumeTarget QSocSession::resolveResume(
    const QString &projectPath, const QString &query, const QString &currentId)
{
    ResumeTarget target;
    if (!query.isEmpty()) {
        target.id   = resolveId(projectPath, query);
        target.kind = target.id.isEmpty()      ? ResumeTarget::Kind::NoMatch
                      : target.id == currentId ? ResumeTarget::Kind::Current
                                               : ResumeTarget::Kind::Load;
        return target;
    }
    for (const Info &info : listAll(projectPath)) {
        if (info.id != currentId) {
            target.choices.append(info);
        }
    }
    target.kind = target.choices.isEmpty() ? ResumeTarget::Kind::Empty : ResumeTarget::Kind::Pick;
    return target;
}

QString QSocSession::sessionsDir(const QString &projectPath)
{
    QString base = projectPath;
    if (base.isEmpty()) {
        base = QDir::currentPath();
    }
    return QDir(base).filePath(QStringLiteral(".qsoc/sessions"));
}

QString QSocSession::generateId()
{
    QString uuid = QUuid::createUuid().toString(QUuid::WithoutBraces);
    return uuid;
}
