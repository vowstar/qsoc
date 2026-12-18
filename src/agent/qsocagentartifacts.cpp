// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

#include "agent/qsocagent.h"
#include "common/qsocboundedcapture.h"
#include "common/qsocimageattach.h"
#include "common/qsoctokenizer.h"

#include <QMap>
#include <QSet>

#include <algorithm>
#include <utility>

namespace {
constexpr qint64 toolBatchImageBytesLimit = 16 * 1024 * 1024;
constexpr qint64 toolResultTokensLimit    = 4096;
} // namespace

void QSocAgent::unbindToolResultStore()
{
    if (compactionCommitting_) {
        return;
    }
    toolResultStore_.reset();
    ++bindingRevision_;
}

bool QSocAgent::bindToolResultStore(const QString &directory, const QString &owner, QString *error)
{
    if (compactionCommitting_) {
        if (error) {
            *error = QStringLiteral("Cannot change artifact storage during compaction commit.");
        }
        return false;
    }
    auto candidate = std::make_shared<QSocToolResultStore>(
        directory,
        owner,
        QSocToolResultStore::Limits{
            agentConfig.toolArtifactBytes,
            agentConfig.toolArtifactSessionBytes,
            agentConfig.toolArtifactPageBytes});
    if (!candidate->isBound()) {
        toolResultStore_.reset();
        ++bindingRevision_;
        if (error)
            *error = QStringLiteral("Tool result storage could not be bound to this session.");
        return false;
    }
    toolResultStore_ = std::move(candidate);
    ++bindingRevision_;
    return true;
}

json QSocAgent::artifactReferenceJson(const QSocToolResultStore::Reference &reference)
{
    return {
        {"artifact_id", reference.id.toStdString()},
        {"sha256", reference.sha256.toStdString()},
        {"captured_bytes", reference.capturedBytes},
        {"origin", reference.origin.toStdString()},
        {"completion", reference.completion.toStdString()},
        {"source_completeness", reference.sourceCompleteness.toStdString()}};
}

QList<QSocToolResultStore::Reference> QSocAgent::artifactReferences(const json &history)
{
    QList<QSocToolResultStore::Reference> references;
    if (!history.is_array())
        return references;
    QSet<QString> seen;
    for (const auto &message : history) {
        if (!message.is_object() || !message.contains("_qsoc_artifact_refs")
            || !message["_qsoc_artifact_refs"].is_array())
            continue;
        for (const auto &value : message["_qsoc_artifact_refs"]) {
            try {
                QSocToolResultStore::Reference reference;
                reference.id = QString::fromStdString(value.at("artifact_id").get<std::string>());
                reference.sha256 = QString::fromStdString(value.at("sha256").get<std::string>());
                reference.capturedBytes = value.at("captured_bytes").get<qint64>();
                reference.origin = QString::fromStdString(value.at("origin").get<std::string>());
                reference.completion = QString::fromStdString(
                    value.at("completion").get<std::string>());
                reference.sourceCompleteness = QString::fromStdString(
                    value.at("source_completeness").get<std::string>());
                const QString key = reference.id + QLatin1Char(':') + reference.sha256;
                if (!seen.contains(key)) {
                    seen.insert(key);
                    references.push_back(reference);
                }
            } catch (const json::exception &) {
                // Invalid references cannot grant access.
            }
        }
    }
    return references;
}

qint64 QSocAgent::toolResultBudgetTokens() const
{
    return std::min(toolBatchRemainingTokens(), toolResultTokensLimit);
}

qint64 QSocAgent::toolBatchRemainingTokens(bool reserveResults) const
{
    const auto run = activeRun_;
    if (!run || !run->toolBatchStart || !isCurrentRun(run))
        return toolResultTokensLimit;
    json              wire = wireMessages(requestSystemPrompt());
    QSet<std::string> complete;
    for (auto index = *run->toolBatchStart + 1; index < messages.size(); ++index) {
        const auto &message = messages.at(index);
        if (message.value("role", std::string()) == "tool")
            complete.insert(message.value("tool_call_id", std::string()));
    }
    qint64        pending     = 0;
    const QString placeholder = QStringLiteral(
        "Not executed because the tool batch was interrupted.");
    const auto &assistant = messages.at(*run->toolBatchStart);
    for (const auto &call : assistant.at("tool_calls")) {
        const auto id = call.value("id", std::string());
        if (!complete.contains(id)) {
            ++pending;
            wire.push_back(
                {{"role", "tool"}, {"tool_call_id", id}, {"content", placeholder.toStdString()}});
        }
    }
    auto snapshot     = run->requestSnapshot;
    snapshot.messages = std::move(wire);
    const auto used   = QSocRequestUsage::estimateRequest(snapshot);
    const auto images
        = QSocRequestUsage::estimateHistory(run->toolBatchAttachments, snapshot.counter);
    qint64 remaining = std::max(qint64(0), qint64(effectiveContextTokens()) - used);
    remaining        = std::max(qint64(0), remaining - images);
    remaining        = std::max(qint64(0), remaining - 256);
    if (reserveResults) {
        const auto extra = toolResultTokensLimit
                           - QSocRequestUsage::estimateText(placeholder, snapshot.counter);
        return std::max(qint64(0), remaining - pending * extra);
    }
    /* Share space across pending results. A short reply can use less than the admission floor. */
    if (pending > 1 && remaining > minToolResultTokens)
        return std::max(minToolResultTokens, remaining / pending);
    return remaining;
}

json QSocAgent::saveFigures(QList<AttachmentSpec> *attachments) const
{
    json refs = json::array();
    if (attachments->isEmpty() || !toolResultStore_ || !toolResultStore_->isBound()
        || toolResultStore_->isTemporary())
        return refs;
    const QString directory = toolResultStore_->directory() + QStringLiteral(".figures");
    for (auto &attachment : *attachments) {
        attachment.file = QSocImageAttach::saveFigure(
            directory, QByteArray::fromBase64(attachment.dataB64.toLatin1()), attachment.mime);
        if (attachment.file.isEmpty())
            continue;
        refs.push_back(
            {{"file", attachment.file.toStdString()},
             {"mime", attachment.mime.toStdString()},
             {"source", attachment.sourceUrl.toStdString()},
             {"width", attachment.width},
             {"height", attachment.height}});
    }
    return refs;
}

json QSocAgent::transcriptForFrontend(const json &history)
{
    json   transcript = history;
    qint64 budget     = 8 * 1024 * 1024;
    for (auto message = transcript.rbegin(); message != transcript.rend(); ++message) {
        if (!message->is_object() || !message->contains("_img_tokens"))
            continue;
        const auto content = message->find("content");
        if (content == message->end() || !content->is_array())
            continue;
        const bool backed = message->value("_qsoc_figures_backed", false);
        json       kept   = json::array();
        for (auto &part : *content) {
            if (part.value("type", std::string()) != "image_url") {
                kept.push_back(std::move(part));
                continue;
            }
            const qint64 size = qint64(part.dump().size());
            if (!backed && size <= budget) {
                budget -= size;
                kept.push_back(std::move(part));
            }
        }
        *content = std::move(kept);
    }
    return transcript;
}

QString QSocAgent::queueToolAttachments(const QList<AttachmentSpec> &allAttachments)
{
    QList<AttachmentSpec> attachments;
    for (const auto &attachment : allAttachments)
        if (!attachment.displayOnly)
            attachments.append(attachment);
    const auto run = activeRun_;
    if (attachments.isEmpty() || !run || !run->toolBatchStart || !isCurrentRun(run))
        return {};
    qint64 imageBytes = 0;
    for (const auto &message : run->toolBatchAttachments)
        for (const auto &part : message.at("content"))
            if (part.value("type", std::string()) == "image_url")
                imageBytes += part.at("image_url").at("url").get_ref<const std::string &>().size();
    qint64       remaining = toolBatchRemainingTokens(true);
    json         content  = json::array({{{"type", "text"}, {"text", "Tool attachment payload:"}}});
    const qint64 envelope = QSocRequestUsage::estimateMessages(
        json::array({{{"role", "user"}, {"content", content}}}),
        run->requestSnapshot.imageTokens,
        run->requestSnapshot.counter);
    remaining                         = std::max(qint64(0), remaining - envelope);
    qint64                imageTokens = 0;
    QMap<QString, qint64> rejected;
    QString               firstSource;
    for (const auto &attachment : attachments) {
        QString reason;
        const qint64 cost = std::max(qint64(attachment.estTokens), run->requestSnapshot.imageTokens);
        json source = {{"source", attachment.sourceUrl.left(512).toStdString()}};
        for (const auto &[key, value] :
             {std::pair{"source_id", attachment.sourceId},
              std::pair{"view_id", attachment.viewId},
              std::pair{"image_id", attachment.imageId},
              std::pair{"source_sha256", attachment.sourceSha256}})
            if (!value.isEmpty())
                source[key] = value.left(256).toStdString();
        source["width"]  = attachment.width;
        source["height"] = attachment.height;
        if (attachment.sourceWidth > 0 && attachment.sourceHeight > 0) {
            source["source_width"]  = attachment.sourceWidth;
            source["source_height"] = attachment.sourceHeight;
        }
        source["preserve_source"] = attachment.preserveSource;
        const QString label       = QStringLiteral("Image source: ")
                                    + QString::fromStdString(source.dump());
        const qint64  labelTokens
            = QSocRequestUsage::estimateText(label, run->requestSnapshot.counter);
        const qint64 availableBytes = toolBatchImageBytesLimit - imageBytes;
        QByteArray   mime;
        QByteArray   data;
        qint64       bytes = 0;
        if (attachment.estTokens <= 0)
            reason = QStringLiteral("unknown token cost");
        else if (cost > remaining || labelTokens > remaining - cost)
            reason = QStringLiteral("remaining context budget");
        else if (attachment.mime.size() > 256 || attachment.dataB64.size() > availableBytes)
            reason = QStringLiteral("batch encoded byte limit");
        else {
            mime  = attachment.mime.toUtf8();
            data  = attachment.dataB64.toUtf8();
            bytes = 13 + mime.size() + data.size();
            if (bytes > availableBytes)
                reason = QStringLiteral("batch encoded byte limit");
        }
        if (!reason.isEmpty()) {
            ++rejected[reason];
            if (firstSource.isEmpty())
                firstSource = attachment.sourceUrl.left(512);
            continue;
        }
        const QByteArray url = QByteArrayLiteral("data:") + mime + QByteArrayLiteral(";base64,")
                               + data;
        content.push_back({{"type", "text"}, {"text", label.toStdString()}});
        json image = {{"url", url.toStdString()}};
        if (attachment.preserveSource)
            image["detail"] = "high";
        content.push_back({{"type", "image_url"}, {"image_url", std::move(image)}});
        remaining -= cost + labelTokens;
        imageTokens += cost;
        imageBytes += bytes;
    }
    if (imageTokens > 0) {
        json message
            = {{"role", "user"}, {"content", std::move(content)}, {"_img_tokens", imageTokens}};
        if (std::all_of(attachments.cbegin(), attachments.cend(), [](const AttachmentSpec &spec) {
                return !spec.file.isEmpty();
            }))
            message["_qsoc_figures_backed"] = true;
        run->toolBatchAttachments.push_back(std::move(message));
    }
    if (rejected.isEmpty())
        return {};
    QStringList reasons;
    for (auto it = rejected.cbegin(); it != rejected.cend(); ++it)
        reasons.push_back(QStringLiteral("%1: %2").arg(it.key()).arg(it.value()));
    const QString source = firstSource.isEmpty()
                               ? QString()
                               : QStringLiteral(" First tool-reported source: %1.").arg(firstSource);
    return QStringLiteral(
               "[Image attachments omitted (%1).%2 These images were not queued for the model. "
               "A saved preview does not imply model delivery. Read the source again only if "
               "needed and still accessible.]\n")
        .arg(reasons.join(QStringLiteral(", ")), source);
}

QSocAgent::BoundedText QSocAgent::boundText(
    const QString &content, const QString &completion, const QString &toolName)
{
    return boundTextToBudget(content, completion, toolName, toolResultBudgetTokens());
}

QSocAgent::BoundedText QSocAgent::boundTextToBudget(
    const QString &content, const QString &completion, const QString &toolName, qint64 budget)
{
    const auto  run = activeRun_;
    BoundedText out{content};
    if (QSocRequestUsage::estimateText(content, tokenCounter()) <= budget)
        return out;
    QString                                       error;
    std::optional<QSocToolResultStore::Reference> saved;
    /* A return the store cannot hold whole is saved as its head and tail. */
    const QString stored = QSocBoundedCapture::bound(content, agentConfig.toolArtifactBytes);
    const bool    sourceTruncated = QSocBoundedCapture::isElided(stored)
                                    || (toolName == QStringLiteral("web_fetch")
                                        && content.endsWith("... (content truncated)"));
    if (toolResultStore_ && toolName != QStringLiteral("tool_output_read"))
        saved = toolResultStore_->publish(
            stored,
            completion,
            sourceTruncated ? QStringLiteral("truncated") : QStringLiteral("unknown"),
            &error,
            [run] { return !run || run->stop.load() == StopMode::None; });
    QString notice;
    if (saved) {
        out.refs.push_back(artifactReferenceJson(*saved));
        notice = QStringLiteral(
                     "\n[Middle of the output omitted; read artifact %1 (%2 bytes) with "
                     "tool_output_read.]\n")
                     .arg(saved->id)
                     .arg(saved->capturedBytes);
    } else {
        notice = QStringLiteral(
                     "\n[Middle of the output omitted. No readable artifact was saved. "
                     "Completion: %1. %2 Do not repeat side effects without checking state.]\n")
                     .arg(
                         completion,
                         error.isEmpty() ? QStringLiteral("Result storage is unavailable.") : error);
    }
    out.view = QSocTokenizer::elideMiddle(content, budget, notice, tokenCounter());
    return out;
}

bool QSocAgent::addContextMessage(json message)
{
    if (compactionCommitting_)
        return false;
    messages.push_back(std::move(message));
    ++historyRevision_;
    return true;
}

void QSocAgent::appendBoundedToolMessage(
    const QString &id, const QString &content, const QString &state, const QString &toolName)
{
    const auto    run        = activeRun_;
    const qint64  budget     = toolResultBudgetTokens();
    const auto    status     = run && run->executingToolStatus ? *run->executingToolStatus
                                                               : QSocTool::classifyResult(content);
    const QString completion = state.isEmpty() ? QSocTool::statusName(status) : state;
    BoundedText   bounded    = boundTextToBudget(content, completion, toolName, budget);
    json          message
        = {{"role", "tool"},
           {"tool_call_id", id.toStdString()},
           {"content", bounded.view.toStdString()},
           {"_qsoc_status", completion.toStdString()}};
    if (!state.isEmpty())
        message["_qsoc_tool_state"] = state.toStdString();
    if (!bounded.refs.empty())
        message["_qsoc_artifact_refs"] = std::move(bounded.refs);
    messages.push_back(std::move(message));
    if (run && run->toolBatchStart && budget < minToolResultTokens)
        stopForToolResultBudget();
}

void QSocAgent::stopForToolResultBudget()
{
    if (!activeRun_)
        return;
    activeRun_->stopError = QStringLiteral(
        "Tool batch stopped. The next result would not fit in the context. "
        "Check which tools finished and continue in this session with smaller outputs.");
    requestStop(StopMode::Hard);
}
