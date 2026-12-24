// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2025 Huang Rui <vowstar@gmail.com>

#include "common/qllmservice.h"
#include "common/qllmanthropic.h"
#include "common/qllmresponses.h"
#include "common/qsocconsole.h"
#include "common/qsocproxy.h"

#include <algorithm>
#include <array>
#include <limits>
#include <utility>
#include <QDateTime>
#include <QDebug>
#include <QEventLoop>
#include <QHash>
#include <QMetaMethod>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSet>
#include <QTimer>

struct QLLMService::StreamState
{
    QPointer<QNetworkReply>     reply;
    QPointer<QTimer>            timer;
    QByteArray                  buffer;
    QByteArray                  eventData;
    QLLMResponseLimits          limits;
    qint64                      receivedBytes = 0;
    QMap<quint64, qint64>       messageArgumentBytes;
    QString                     content;
    QMap<quint64, json>         toolCalls;
    QString                     reasoning;
    QString                     reasoningField;
    QString                     finishReason;
    QString                     terminalError;
    QLLMStreamError             errorDetails;
    QString                     reasoningTail;
    qsizetype                   reasoningSinceScan = 0;
    QString                     responsesRoute;
    json                        responsesCompletion;
    quint64                     generation            = 0;
    bool                        reasoningMode         = false;
    bool                        rawChatReasoning      = false;
    bool                        hasText               = false;
    bool                        consumeScheduled      = false;
    bool                        processing            = false;
    bool                        replyFinished         = false;
    bool                        transportFailed       = false;
    bool                        sawAssistantChoice    = false;
    bool                        onlyKeepalives        = true;
    bool                        firstStreamLine       = true;
    bool                        skipStreamLf          = false;
    bool                        awaitingBufferedUsage = false;
    json                        usage                 = json::object();
    StreamOutcome               outcome               = StreamOutcome::Active;
    QLLMDiagnostics::RequestPtr observation;
    /* Set for an anthropic-messages entry; owns the reply state then. */
    std::optional<QLLMAnthropic::StreamDecoder> anthropic;
};

namespace {

constexpr qsizetype reasoningWindow   = 4096;
constexpr qsizetype reasoningStride   = 128;
constexpr qsizetype minimumRepetition = 1024;

bool repeatsReasoningTail(QStringView tail)
{
    if (tail.size() < minimumRepetition)
        return false;
    constexpr qsizetype                maxPeriod = 1024;
    std::array<quint16, maxPeriod + 1> prefix{};
    const qsizetype                    limit = qMin(maxPeriod, tail.size() / 4);
    const qsizetype                    last  = tail.size() - 1;
    qsizetype                          left  = 0;
    qsizetype                          right = 0;
    /* Z-values on the reversed tail give the matching length for each period. */
    for (qsizetype period = 1; period <= limit; ++period) {
        qsizetype matched = period < right ? qMin(right - period, qsizetype(prefix[period - left]))
                                           : 0;
        while (period + matched <= last && tail[last - matched] == tail[last - period - matched])
            ++matched;
        prefix[period] = static_cast<quint16>(matched);
        if (period + matched > right) {
            left  = period;
            right = period + matched;
        }
        const qsizetype repeats = 1 + matched / period;
        if (repeats >= 4 && period + matched >= minimumRepetition
            && std::ranges::any_of(tail.last(period), [](QChar ch) { return ch.isLetter(); }))
            return true;
    }
    return false;
}

qint64 retryAfterMs(const QByteArray &header)
{
    if (header.isEmpty())
        return -1;
    bool         ok      = false;
    const qint64 seconds = header.toLongLong(&ok);
    if (ok && seconds >= 0)
        return qMin(seconds, std::numeric_limits<qint64>::max() / 1000) * 1000;
    const auto date = QDateTime::fromString(QString::fromLatin1(header), Qt::RFC2822Date);
    return date.isValid() ? qMax<qint64>(0, QDateTime::currentDateTimeUtc().msecsTo(date)) : -1;
}

QLLMStreamFailure classifyNetworkFailure(QNetworkReply::NetworkError error, int status)
{
    if (status == 429 || status == 503 || status == 529)
        return QLLMStreamFailure::RateLimited;
    if (status == 408 || (status >= 500 && status < 600))
        return QLLMStreamFailure::Transient;
    if (status >= 400)
        return QLLMStreamFailure::Other;
    switch (error) {
    case QNetworkReply::ConnectionRefusedError:
    case QNetworkReply::RemoteHostClosedError:
    case QNetworkReply::HostNotFoundError:
    case QNetworkReply::TimeoutError:
    case QNetworkReply::TemporaryNetworkFailureError:
    case QNetworkReply::NetworkSessionFailedError:
    case QNetworkReply::ProxyConnectionClosedError:
    case QNetworkReply::ProxyTimeoutError:
        return QLLMStreamFailure::Transient;
    default:
        return QLLMStreamFailure::Other;
    }
}

/* YAML to JSON for pass-through config. Quoted scalars stay strings. */
json yamlToJson(const YAML::Node &node)
{
    if (node.IsMap()) {
        json object = json::object();
        for (const auto &entry : node) {
            object[entry.first.as<std::string>()] = yamlToJson(entry.second);
        }
        return object;
    }
    if (node.IsSequence()) {
        json array = json::array();
        for (const auto &item : node) {
            array.push_back(yamlToJson(item));
        }
        return array;
    }
    if (!node.IsScalar()) {
        return nullptr;
    }
    const std::string text = node.Scalar();
    if (node.Tag() != "!") {
        const json parsed = json::parse(text, nullptr, false);
        if (parsed.is_boolean() || parsed.is_number()) {
            return parsed;
        }
    }
    return text;
}

void applyTemplateKwargs(json &payload, const LLMModelConfig &endpoint)
{
    if (endpoint.chatTemplateKwargs.is_object() && !endpoint.chatTemplateKwargs.empty()) {
        payload["chat_template_kwargs"] = endpoint.chatTemplateKwargs;
    }
}

/* Every spelling of the `api` key lives here. */
const QList<QPair<LLMApi, QString>> &apiNames()
{
    static const QList<QPair<LLMApi, QString>> names
        = {{LLMApi::OpenAIChat, QStringLiteral("openai-chat")},
           {LLMApi::OpenAIResponses, QStringLiteral("openai-responses")},
           {LLMApi::AnthropicMessages, QStringLiteral("anthropic-messages")}};
    return names;
}

/* Echoed error bodies stop here so one bad reply cannot flood the screen. */
QString capErrorText(const QString &error)
{
    constexpr qsizetype limit = 64 * 1024;
    if (error.size() <= limit) {
        return error;
    }
    return error.left(limit) + QStringLiteral("\n[Response body truncated after 64 KiB]");
}

void applyReasoningEffort(json &payload, const QString &effort)
{
    if (!effort.isEmpty()) {
        payload["reasoning_effort"] = effort.toStdString();
        payload.erase("temperature");
    }
}

json buildOpenAIRequest(
    const json &messages, const LLMModelConfig &endpoint, double temperature, const QString &effort)
{
    json payload = {{"messages", messages}, {"temperature", temperature}, {"stream", false}};
    QLLMResponses::removeReplay(payload["messages"]);
    if (!endpoint.model.isEmpty()) {
        payload["model"] = endpoint.model.toStdString();
    }
    applyReasoningEffort(payload, effort);
    applyTemplateKwargs(payload, endpoint);
    return payload;
}

json buildOpenAIChatRequest(
    const json           &messages,
    const json           &tools,
    const LLMModelConfig &endpoint,
    double                temperature,
    const QString        &effort,
    bool                  stream)
{
    json payload = buildOpenAIRequest(messages, endpoint, temperature, effort);
    if (!tools.empty()) {
        payload["tools"] = tools;
    }
    if (endpoint.maxOutputTokens > 0) {
        payload["max_tokens"] = endpoint.maxOutputTokens;
    }
    payload["stream"] = stream;
    if (stream) {
        payload["stream_options"] = {{"include_usage", true}};
    }
    return payload;
}

json buildChatRequest(
    const LLMModelConfig         &endpoint,
    const json                   &messages,
    const json                   &tools,
    double                        temperature,
    const std::optional<QString> &requestedEffort,
    bool                          stream,
    bool                          jsonMode = false)
{
    const QString effort = endpoint.reasoning ? LLMModelConfig::normalizeEffort(
                                                    requestedEffort.value_or(endpoint.effort))
                                              : QString();
    if (const QString error = endpoint.effortError(effort); !error.isEmpty())
        return {{"error", error.toStdString()}};
    if (endpoint.api == LLMApi::OpenAIResponses)
        return QLLMResponses::buildRequest(
            messages, tools, endpoint, temperature, effort, stream, jsonMode);
    if (endpoint.api == LLMApi::AnthropicMessages) {
        QLLMAnthropic::RequestOptions options;
        options.temperature = temperature;
        options.effort      = effort;
        options.stream      = stream;
        options.jsonMode    = jsonMode;
        return QLLMAnthropic::buildRequest(messages, tools, endpoint, options);
    }
    json payload = buildOpenAIChatRequest(messages, tools, endpoint, temperature, effort, stream);
    if (jsonMode)
        payload["response_format"] = {{"type", "json_object"}};
    return payload;
}

std::optional<QString> tokenizerSetting(const QString &value)
{
    const QString keyword = value.toLower();
    if (keyword == QStringLiteral("auto") || keyword == QStringLiteral("o200k")
        || keyword == QStringLiteral("bytes")) {
        return keyword;
    }
    const QUrl url(value, QUrl::StrictMode);
    if (value.contains(QStringLiteral("://")) && url.isValid() && !url.host().isEmpty()
        && (url.scheme() == QStringLiteral("http") || url.scheme() == QStringLiteral("https"))) {
        return value;
    }
    return std::nullopt;
}

struct ResponseBuffer
{
    QByteArray         data;
    QString            error;
    QLLMResponseLimits limits;

    void read(QNetworkReply *reply)
    {
        if (!reply || !reply->isOpen() || !error.isEmpty()) {
            return;
        }
        const qint64 available = reply->bytesAvailable();
        if (available > limits.maxBytes - data.size()) {
            error = QStringLiteral("LLM response byte limit exceeded");
            data.clear();
            reply->abort();
            return;
        }
        data += reply->read(available);
    }
};

std::shared_ptr<ResponseBuffer> collectResponse(
    QNetworkReply *reply, const QLLMResponseLimits &limits)
{
    auto buffer    = std::make_shared<ResponseBuffer>();
    buffer->limits = limits;
    if (!limits.valid()) {
        buffer->error = QStringLiteral("Invalid LLM response limits");
    }
    if (reply) {
        reply->setReadBufferSize(64 * 1024);
        QObject::connect(reply, &QNetworkReply::readyRead, reply, [reply, buffer] {
            buffer->read(reply);
        });
    }
    return buffer;
}

struct AsyncRequestState
{
    QPointer<QNetworkReply>         reply;
    QPointer<QTimer>                timer;
    bool                            terminal = false;
    std::shared_ptr<ResponseBuffer> response;
    QLLMDiagnostics::RequestPtr     observation;
};

void observeReply(QNetworkReply *reply, const QLLMDiagnostics::RequestPtr &observation)
{
    if (!reply || !observation)
        return;
    QObject::connect(reply, &QNetworkReply::readyRead, reply, [observation] {
        observation->firstByte();
    });
    if (reply->bytesAvailable() > 0)
        observation->firstByte();
}

bool isNullableString(const json &object, const char *field)
{
    return !object.contains(field) || object[field].is_null() || object[field].is_string();
}

QString providerStreamError(const json &error)
{
    QString message;
    if (error.is_string()) {
        message = QString::fromStdString(error.get<std::string>());
    } else if (error.is_object() && error.contains("message") && error["message"].is_string()) {
        message = QString::fromStdString(error["message"].get<std::string>());
    }
    message = message.trimmed();
    return message.isEmpty() ? QStringLiteral("LLM provider returned a streaming error") : message;
}

QLLMStreamFailure classifyOpenAIError(const json &event, const json &error)
{
    const auto status = event.value("status", json());
    if (status.is_number_integer() && status >= 400 && status < 600)
        return classifyNetworkFailure(QNetworkReply::NoError, status.get<int>());
    if (!error.is_object())
        return QLLMStreamFailure::Other;
    const auto code = error.value("code", json());
    const auto type = error.value("type", json());
    if (code == "rate_limit_exceeded" || type == "rate_limit_error")
        return QLLMStreamFailure::RateLimited;
    if (code == "server_error" || type == "server_error")
        return QLLMStreamFailure::Transient;
    return QLLMStreamFailure::Other;
}

QString billingNotice(const json &error, int status = 0)
{
    const auto    code    = error.is_object() ? error.value("code", json()) : json();
    const auto    type    = error.is_object() ? error.value("type", json()) : json();
    const QString message = providerStreamError(error);
    if (code == "credit_balance_exhausted" || code == "insufficient_balance"
        || message.startsWith(QStringLiteral("You have no credits remaining"), Qt::CaseInsensitive)
        || (status == 402
            && message.contains(QStringLiteral("insufficient balance"), Qt::CaseInsensitive)))
        return QStringLiteral("Credit balance exhausted. Check provider billing.");
    if (code == "organization_spend_limit_exceeded" || code == "project_spend_limit_exceeded"
        || code == "api_key_spend_limit_exceeded" || code == "organization_usage_limit_exceeded")
        return QStringLiteral("Usage limit reached (%1). Check provider limits.")
            .arg(QString::fromStdString(code.get<std::string>()));
    if (code == "insufficient_quota" || type == "insufficient_quota")
        return QStringLiteral("Quota exhausted. Check provider billing and limits.");
    if (status == 402 || type == "billing_error" || code == "billing_error")
        return QStringLiteral("Billing error. Check provider billing.");
    return {};
}

QString httpBillingNotice(QNetworkReply *reply, const QByteArray &body)
{
    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    if (status != 402 && status != 429 && status != 400 && status != 403)
        return {};
    json payload;
    if (body.size() <= 65536
        && qllmJsonDepthAllowed(std::string_view(body.constData(), body.size()), 32))
        payload = json::parse(body.constBegin(), body.constEnd(), nullptr, false);
    return billingNotice(payload.contains("error") ? payload.at("error") : payload, status);
}

QString formatHttpTransportError(QNetworkReply *reply, const QByteArray &body, int timeoutMs)
{
    if (const QString notice = httpBillingNotice(reply, body); !notice.isEmpty()) {
        return notice;
    }
    if (reply->error() == QNetworkReply::OperationCanceledError) {
        return QStringLiteral("timed out after %1 ms").arg(timeoutMs);
    }
    const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    QString   error = httpStatus > 0
                          ? QStringLiteral("[HTTP %1] %2").arg(httpStatus).arg(reply->errorString())
                          : reply->errorString();
    if (!body.isEmpty()) {
        error += QLatin1Char('\n') + QString::fromUtf8(body);
    }
    return capErrorText(error);
}

QString finishReasonError(const json &choice, QLLMStreamFailure *failure = nullptr)
{
    const auto reason = choice.find("finish_reason");
    if (reason == choice.end())
        return {};
    if (*reason == "length") {
        if (failure)
            *failure = QLLMStreamFailure::OutputLimit;
        return QStringLiteral(
            "LLM response truncated at its token limit. "
            "Continue in this session and ask for smaller steps.");
    }
    if (*reason == "content_filter")
        return QStringLiteral("LLM response was filtered");
    if (*reason == "insufficient_system_resource" || *reason == "error" || *reason == "aborted")
        return QStringLiteral("LLM response failed: %1")
            .arg(QString::fromStdString(reason->get<std::string>()));
    return {};
}

QString validateStreamChunk(const json &chunk)
{
    if (!chunk.is_object()) {
        return QStringLiteral("root is not an object");
    }
    if (chunk.contains("usage") && !chunk["usage"].is_null() && !chunk["usage"].is_object()) {
        return QStringLiteral("usage is not an object");
    }
    if (!chunk.contains("choices")) {
        return {};
    }

    const json &choices = chunk["choices"];
    if (!choices.is_array()) {
        return QStringLiteral("choices is not an array");
    }
    if (choices.empty()) {
        return {};
    }

    const json &choice = choices.front();
    if (!choice.is_object()) {
        return QStringLiteral("choice is not an object");
    }
    if (!isNullableString(choice, "finish_reason")) {
        return QStringLiteral("finish_reason is not a string");
    }
    if (!choice.contains("delta") || choice["delta"].is_null()) {
        return {};
    }

    const json &delta = choice["delta"];
    if (!delta.is_object()) {
        return QStringLiteral("delta is not an object");
    }
    if (!isNullableString(delta, "content")) {
        return QStringLiteral("content is not a string");
    }
    if (!isNullableString(delta, "reasoning_content")) {
        return QStringLiteral("reasoning_content is not a string");
    }

    if (delta.contains("reasoning_details") && !delta["reasoning_details"].is_null()) {
        const json &details = delta["reasoning_details"];
        if (!details.is_array()) {
            return QStringLiteral("reasoning_details is not an array");
        }
        for (const json &detail : details) {
            if (!detail.is_object() || !isNullableString(detail, "text")) {
                return QStringLiteral("reasoning detail is invalid");
            }
        }
    }

    if (!delta.contains("tool_calls") || delta["tool_calls"].is_null()) {
        return {};
    }

    const json &toolCalls = delta["tool_calls"];
    if (!toolCalls.is_array()) {
        return QStringLiteral("tool_calls is not an array");
    }
    for (const json &toolCall : toolCalls) {
        if (!toolCall.is_object()) {
            return QStringLiteral("tool call is not an object");
        }
        if (!isNullableString(toolCall, "id") || !isNullableString(toolCall, "type")) {
            return QStringLiteral("tool call identifier is invalid");
        }
        if (toolCall.contains("type") && toolCall["type"].is_string()) {
            const std::string &type = toolCall["type"].get_ref<const std::string &>();
            if (!type.empty() && type != "function") {
                return QStringLiteral("tool call type is unsupported");
            }
        }
        if (toolCall.contains("index") && !toolCall["index"].is_null()) {
            const auto index = qllmStreamIndex(toolCall["index"]);
            if (!index || *index > static_cast<quint64>(std::numeric_limits<int>::max())) {
                return QStringLiteral("tool call index is out of range");
            }
        }
        if (!toolCall.contains("function") || toolCall["function"].is_null()) {
            continue;
        }
        const json &function = toolCall["function"];
        if (!function.is_object() || !isNullableString(function, "name")
            || !isNullableString(function, "arguments")) {
            return QStringLiteral("tool call function is invalid");
        }
    }
    return {};
}

struct NetworkWaitResult
{
    QPointer<QNetworkReply>         reply;
    bool                            cancelled = false;
    std::shared_ptr<ResponseBuffer> response;
};

void drainNetworkReply(QNetworkReply *reply)
{
    if (reply == nullptr) {
        return;
    }
    const QPointer<QNetworkReply> guardedReply(reply);
    const auto                    drain = [guardedReply]() {
        if (!guardedReply.isNull()) {
            guardedReply->readAll();
        }
    };
    QObject::connect(reply, &QNetworkReply::readyRead, reply, drain);
    QObject::connect(reply, &QNetworkReply::finished, reply, [guardedReply, drain]() {
        drain();
        if (!guardedReply.isNull()) {
            guardedReply->deleteLater();
        }
    });
    drain();
    if (!guardedReply.isNull() && guardedReply->isFinished()) {
        guardedReply->deleteLater();
    }
}

NetworkWaitResult waitForNetworkReply(
    QNetworkReply *reply, int timeout, std::stop_token stopToken, const QLLMResponseLimits &limits)
{
    if (reply == nullptr) {
        return {};
    }
    auto                    response = collectResponse(reply, limits);
    QPointer<QNetworkReply> guardedReply(reply);
    QEventLoop              loop;
    auto                   *timer = new QTimer(reply);
    timer->setSingleShot(true);

    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    QObject::connect(reply, &QObject::destroyed, &loop, &QEventLoop::quit);
    QObject::connect(reply, &QNetworkReply::finished, timer, &QTimer::stop);
    QObject::connect(timer, &QTimer::timeout, reply, &QNetworkReply::abort);
    QObject::connect(timer, &QTimer::timeout, &loop, &QEventLoop::quit);
    const std::stop_callback stopCallback(stopToken, [&loop]() {
        QMetaObject::invokeMethod(&loop, &QEventLoop::quit, Qt::QueuedConnection);
    });

    timer->start(timeout);
    if (!guardedReply->isFinished() && !stopToken.stop_requested()) {
        loop.exec();
    }
    const bool cancelled = stopToken.stop_requested();
    if (!cancelled && !guardedReply.isNull()) {
        timer->stop();
    }
    response->read(guardedReply.data());
    return {guardedReply, cancelled, response};
}

} // namespace

QString LLMModelConfig::normalizeEffort(const QString &value)
{
    const QString normalized = value.trimmed().toLower();
    return normalized == QStringLiteral("off") ? QString() : normalized;
}

QStringList LLMModelConfig::availableEffortLevels() const
{
    if (!reasoning)
        return {QStringLiteral("off")};
    if (!effortLevels.isEmpty())
        return effortLevels;
    QStringList   levels     = {"off", "low", "medium", "high"};
    const QString configured = normalizeEffort(effort);
    if (!configured.isEmpty() && !levels.contains(configured))
        levels.append(configured);
    return levels;
}

QString LLMModelConfig::effortError(const QString &value) const
{
    if (effortLevels.isEmpty())
        return {};
    const QString normalized = normalizeEffort(value);
    const QString level      = normalized.isEmpty() ? QStringLiteral("off") : normalized;
    if (effortLevels.contains(level))
        return {};
    return QStringLiteral("Model %1 does not support effort %2. Choose: %3.")
        .arg(id, level, effortLevels.join(QStringLiteral(", ")));
}

std::optional<LLMApi> llmApiFromName(const QString &name)
{
    for (const auto &[api, spelling] : apiNames()) {
        if (spelling == name) {
            return api;
        }
    }
    return std::nullopt;
}

QString llmApiName(LLMApi api)
{
    for (const auto &[value, spelling] : apiNames()) {
        if (value == api) {
            return spelling;
        }
    }
    return {};
}

/* Constructor and Destructor */

QLLMService::QLLMService(QObject *parent, QSocConfig *config)
    : QObject(parent)
    , networkManager(new QSocProxy::NetworkAccessManager(this))
    , config(config)
{
    loadConfigSettings();
    setupNetworkProxy();
}

QLLMService::~QLLMService()
{
    const QPointer<QLLMService> owner(this);
    const StreamStatePtr        state = currentStream;
    if (claimTerminal(state, StreamOutcome::OwnerDestroyed)) {
        stopStreamReply(owner, state);
    }
    /* Best-effort wipe of API-key buffers. detach() forces COW
     * uniqueness so we zero our own copy, not a shared one. */
    auto wipe = [](QString &str) {
        if (str.isEmpty()) {
            return;
        }
        str.detach();
        std::fill(str.begin(), str.end(), QChar(u'\0'));
        str.clear();
    };
    if (active) {
        wipe(active->key);
    }
    for (auto &model : modelConfigs) {
        wipe(model.key);
    }
}

QLLMService *QLLMService::clone(QObject *parent) const
{
    /* The constructor calls loadConfigSettings(), which re-parses the
     * endpoint + modelConfigs from the same QSocConfig. That gives the
     * clone its OWN copies of those structures (and own QNAM, own
     * streaming state). Then we align the clone with the parent's
     * currently selected model. */
    auto *child = new QLLMService(parent, config);
    if (!currentModelId.isEmpty()) {
        child->setCurrentModel(currentModelId);
    }
    return child;
}

json QLLMService::requestDiagnostics() const
{
    return diagnostics_.snapshot();
}

void QLLMService::setDiagnosticsEnabled(bool enabled)
{
    diagnostics_.setEnabled(enabled);
}

/* Configuration */

void QLLMService::setConfig(QSocConfig *config)
{
    this->config = config;
    loadConfigSettings();
}

QSocConfig *QLLMService::getConfig()
{
    return config;
}

/* Endpoint management */

void QLLMService::setModel(const LLMModelConfig &model)
{
    active = model;
    emit modelConfigurationChanged();
}

void QLLMService::clearModel()
{
    active.reset();
    emit modelConfigurationChanged();
}

bool QLLMService::hasEndpoint() const
{
    return active.has_value() && active->responseLimits.valid();
}

QStringList QLLMService::availableModels() const
{
    return modelConfigs.keys();
}

LLMModelConfig QLLMService::getModelConfig(const QString &modelId) const
{
    return modelConfigs.value(modelId, LLMModelConfig());
}

QString QLLMService::getCurrentModelId() const
{
    return currentModelId;
}

LLMModelConfig QLLMService::getCurrentModelConfig() const
{
    return active.value_or(LLMModelConfig());
}

bool QLLMService::currentSupportsImage() const
{
    return getCurrentModelConfig().acceptsImage;
}

bool QLLMService::setCurrentModel(const QString &modelId)
{
    if (!modelConfigs.contains(modelId)) {
        return false;
    }

    currentModelId = modelId;
    active         = modelConfigs[modelId];
    emit modelConfigurationChanged();
    return true;
}

/* LLM request methods */

LLMResponse QLLMService::sendRequest(
    const QString &prompt, const QString &systemPrompt, double temperature, bool jsonMode)
{
    if (!hasEndpoint()) {
        LLMResponse response;
        response.success      = false;
        response.errorMessage = active ? "Invalid LLM response limits"
                                       : "No LLM endpoint configured";
        return response;
    }

    /* Copy first: the nested wait may destroy this service. */
    const LLMModelConfig endpoint = *active;
    LLMResponse          response
        = sendRequestToEndpoint(endpoint, prompt, systemPrompt, temperature, jsonMode);
    if (!response.success) {
        QSocConsole::warn() << "Endpoint" << endpoint.name << "failed:" << response.errorMessage;
    }
    return response;
}

void QLLMService::sendRequestAsync(
    const QString                            &prompt,
    const std::function<void(LLMResponse &)> &callback,
    const QString                            &systemPrompt,
    double                                    temperature,
    bool                                      jsonMode,
    const std::optional<QString>             &reasoningEffort)
{
    if (!hasEndpoint()) {
        LLMResponse response;
        response.success      = false;
        response.errorMessage = active ? "Invalid LLM response limits"
                                       : "No LLM endpoint configured";
        if (callback) {
            callback(response);
        }
        return;
    }

    const LLMModelConfig endpoint = *active;

    QNetworkRequest request = prepareRequest(endpoint);
    json            payload
        = buildRequestPayload(prompt, systemPrompt, temperature, jsonMode, endpoint, reasoningEffort);
    if (payload.contains("error")) {
        LLMResponse response;
        response.success      = false;
        response.errorMessage = QString::fromStdString(payload.at("error").get<std::string>());
        if (callback)
            callback(response);
        return;
    }

    const auto observation = diagnostics_.begin(QLLMDiagnostics::Kind::Text, endpoint.url, payload);
    auto       failed      = qScopeGuard([&] {
        if (observation)
            observation->finish(QLLMDiagnostics::Outcome::Failed);
    });
    if (networkManager.isNull()) {
        LLMResponse response;
        response.success      = false;
        response.errorMessage = QStringLiteral("Network manager destroyed");
        if (callback) {
            callback(response);
        }
        return;
    }
    if (observation)
        observation->posted();
    QNetworkReply *reply = postRequest(endpoint, request, payload);
    if (reply == nullptr) {
        LLMResponse response;
        response.success      = false;
        response.errorMessage = QStringLiteral("Network request failed to start");
        if (callback) {
            callback(response);
        }
        return;
    }

    observeReply(reply, observation);
    failed.dismiss();

    /* Set timeout */
    auto *timer = new QTimer(reply);
    timer->setSingleShot(true);
    auto state         = std::make_shared<AsyncRequestState>();
    state->reply       = reply;
    state->timer       = timer;
    state->response    = collectResponse(reply, endpoint.responseLimits);
    state->observation = observation;
    const QPointer<QLLMService> owner(this);

    const auto complete = [owner, state, callback](LLMResponse response, bool abortReply) {
        if (state->terminal) {
            return;
        }
        state->terminal = true;
        if (state->observation) {
            state->observation->finish(
                response.success ? QLLMDiagnostics::Outcome::Completed
                : abortReply     ? QLLMDiagnostics::Outcome::TimedOut
                                 : QLLMDiagnostics::Outcome::Failed);
        }

        const QPointer<QNetworkReply> guardedReply = state->reply;
        const QPointer<QTimer>        guardedTimer = state->timer;
        state->reply.clear();
        state->timer.clear();

        if (!guardedTimer.isNull()) {
            guardedTimer->stop();
        }
        if (!guardedReply.isNull()) {
            if (abortReply) {
                guardedReply->abort();
            }
            // cppcheck-suppress identicalInnerCondition
            if (!guardedReply.isNull()) {
                guardedReply->deleteLater();
            }
        }
        if (!callback || owner.isNull()) {
            return;
        }
        QTimer::singleShot(0, [owner, callback, response]() mutable {
            if (!owner.isNull()) {
                callback(response);
            }
        });
    };

    const auto handleFinished =
        [state, complete, api = endpoint.api, route = QLLMResponses::replayRoute(endpoint)]() {
            if (state->terminal || state->reply.isNull()) {
                return;
            }
            state->response->read(state->reply.data());
            LLMResponse response = parseResponse(
                state->reply.data(),
                api,
                route,
                state->response->data,
                state->response->limits,
                state->response->error,
                state->observation);
            complete(response, false);
        };

    connect(reply, &QNetworkReply::finished, this, handleFinished);
    connect(reply, &QObject::destroyed, this, [state, complete]() {
        state->reply.clear();
        LLMResponse response;
        response.success      = false;
        response.errorMessage = QStringLiteral("Network reply destroyed");
        complete(response, false);
    });
    connect(timer, &QTimer::timeout, this, [complete]() {
        LLMResponse response;
        response.success      = false;
        response.errorMessage = QStringLiteral("Request timeout");
        complete(response, true);
    });
    timer->start(endpoint.timeout);

    if (reply->isFinished()) {
        QTimer::singleShot(0, this, handleFinished);
    }
}

/* Utility methods */

QMap<QString, QString> QLLMService::extractMappingsFromResponse(const LLMResponse &response)
{
    QMap<QString, QString> mappings;

    if (!response.success || response.content.isEmpty()) {
        return mappings;
    }

    const QString content = response.content.trimmed();

    /* Method 1: If the entire response is a JSON object */
    try {
        json jsonObj = json::parse(content.toStdString());
        if (jsonObj.is_object()) {
            for (auto it = jsonObj.begin(); it != jsonObj.end(); ++it) {
                if (it.value().is_string()) {
                    mappings[QString::fromStdString(it.key())] = QString::fromStdString(
                        it.value().get<std::string>());
                }
            }
            return mappings;
        }
    } catch (const json::parse_error &e) {
        QSocConsole::debug() << "JSON parse error in extractMappingsFromResponse (Method 1):"
                             << e.what();
    }

    /* Method 2: Extract JSON object from text */
    const QRegularExpression      jsonRegex(R"(\{[^\{\}]*\})");
    const QRegularExpressionMatch match = jsonRegex.match(content);

    if (match.hasMatch()) {
        const QString jsonString = match.captured(0);
        try {
            json mappingJson = json::parse(jsonString.toStdString());
            if (mappingJson.is_object()) {
                for (auto it = mappingJson.begin(); it != mappingJson.end(); ++it) {
                    if (it.value().is_string()) {
                        mappings[QString::fromStdString(it.key())] = QString::fromStdString(
                            it.value().get<std::string>());
                    }
                }
                return mappings;
            }
        } catch (const json::parse_error &e) {
            QSocConsole::debug() << "JSON parse error in extractMappingsFromResponse (Method 2):"
                                 << e.what();
        }
    }

    /* Method 3: Parse from text format */
    const QStringList        lines = content.split("\n");
    const QRegularExpression mappingRegex("\"(.*?)\"\\s*:\\s*\"(.*?)\"");

    for (const QString &line : lines) {
        const QRegularExpressionMatch lineMatch = mappingRegex.match(line);
        if (lineMatch.hasMatch()) {
            const QString key   = lineMatch.captured(1);
            const QString value = lineMatch.captured(2);
            mappings[key]       = value;
        }
    }

    return mappings;
}

/* Private methods */

std::optional<LLMModelConfig> QLLMService::parseModelEntry(const QString &id, const YAML::Node &node)
{
    try {
        if (!node.IsMap()) {
            QSocConsole::warn() << "Skipping model" << id << ": entry must be a mapping";
            return std::nullopt;
        }
        LLMModelConfig modelCfg;
        modelCfg.id = id;
        if (node["name"]) {
            modelCfg.name = QString::fromStdString(node["name"].as<std::string>());
        }
        if (node["model"]) {
            modelCfg.model = QString::fromStdString(node["model"].as<std::string>());
        }
        if (node["url"]) {
            modelCfg.url = QString::fromStdString(node["url"].as<std::string>());
        }
        if (node["proxy"] && !node["proxy"].IsNull()) {
            modelCfg.proxy = QString::fromStdString(node["proxy"].as<std::string>());
        }
        if (node["api"]) {
            const QString name = QString::fromStdString(node["api"].as<std::string>());
            const auto    api  = llmApiFromName(name);
            if (!api) {
                QSocConsole::warn()
                    << "Skipping model" << modelCfg.id << ": unknown api" << name
                    << "(expected openai-chat, openai-responses or anthropic-messages)";
                return std::nullopt;
            }
            modelCfg.api = *api;
        }
        if (node["key"]) {
            modelCfg.key = QString::fromStdString(node["key"].as<std::string>());
        }
        if (node["auth_header"]) {
            modelCfg.authHeader = QString::fromStdString(node["auth_header"].as<std::string>());
        }
        if (node["timeout"]) {
            modelCfg.timeout = node["timeout"].as<int>();
        }
        if (node["context"]) {
            modelCfg.contextTokens = node["context"].as<int>();
        }
        if (node["max_output_tokens"]) {
            modelCfg.maxOutputTokens = node["max_output_tokens"].as<int>();
        }
        if (const auto limits = node["response_limits"]; limits) {
            try {
                if (!limits.IsMap()) {
                    modelCfg.responseLimits.maxBytes = 0;
                } else {
                    if (limits["bytes"])
                        modelCfg.responseLimits.maxBytes = limits["bytes"].as<qint64>();
                    if (limits["event_bytes"])
                        modelCfg.responseLimits.maxEventBytes = limits["event_bytes"].as<qint64>();
                    if (limits["argument_bytes"])
                        modelCfg.responseLimits.maxArgumentBytes
                            = limits["argument_bytes"].as<qint64>();
                    if (limits["tool_calls"])
                        modelCfg.responseLimits.maxToolCalls = limits["tool_calls"].as<int>();
                    if (limits["json_depth"])
                        modelCfg.responseLimits.maxJsonDepth = limits["json_depth"].as<int>();
                }
            } catch (const YAML::Exception &) {
                modelCfg.responseLimits.maxBytes = 0;
            }
            if (!modelCfg.responseLimits.valid()) {
                QSocConsole::warn() << "Model" << modelCfg.id
                                    << "has invalid response_limits; requests are disabled";
            }
        }
        if (node["effort"]) {
            modelCfg.effort = LLMModelConfig::normalizeEffort(
                QString::fromStdString(node["effort"].as<std::string>()));
            modelCfg.effortSet = true;
        }
        if (node["reasoning"]) {
            modelCfg.reasoning = node["reasoning"].as<bool>();
        }
        if (node["raw_reasoning"]) {
            modelCfg.rawReasoning = node["raw_reasoning"].as<bool>();
        }
        if (const auto levels = node["effort_levels"]; levels) {
            if (!levels.IsSequence() || levels.size() == 0) {
                QSocConsole::warn()
                    << "Skipping model" << id << ": effort_levels must be a non-empty list";
                return std::nullopt;
            }
            static const QRegularExpression effortName(QStringLiteral("^[a-z][a-z0-9_-]*$"));
            for (const auto &value : levels) {
                const QString level
                    = QString::fromStdString(value.as<std::string>()).trimmed().toLower();
                if (!effortName.match(level).hasMatch() || modelCfg.effortLevels.contains(level)
                    || (!modelCfg.reasoning && level != QStringLiteral("off"))) {
                    QSocConsole::warn() << "Skipping model" << id << ": invalid effort_levels";
                    return std::nullopt;
                }
                modelCfg.effortLevels.append(level);
            }
            if (!modelCfg.effortError(modelCfg.effort).isEmpty()) {
                QSocConsole::warn()
                    << "Skipping model" << id << ": effort must be included in effort_levels";
                return std::nullopt;
            }
        }
        if (node["chat_template_kwargs"] && node["chat_template_kwargs"].IsMap()) {
            modelCfg.chatTemplateKwargs = yamlToJson(node["chat_template_kwargs"]);
        }
        if (node["tokenizer"]) {
            const QString value
                = QString::fromStdString(node["tokenizer"].as<std::string>()).trimmed();
            if (const auto setting = tokenizerSetting(value)) {
                modelCfg.tokenizer = *setting;
            } else {
                QSocConsole::warn() << "Model" << modelCfg.id << "has invalid tokenizer" << value
                                    << "(expected auto, o200k, bytes or a URL); using auto";
            }
        }

        /* Modality block: opt-in only. Absent or non-map -> all
         * defaults (text-only). The block's keys are flat
         * because the only modality we currently route is image;
         * audio / video / pdf would extend this map. */
        if (node["modalities"] && node["modalities"].IsMap()) {
            YAML::Node mod = node["modalities"];
            if (mod["image"]) {
                modelCfg.acceptsImage = mod["image"].as<bool>();
            }
            if (mod["image_max_tokens"]) {
                modelCfg.imageMaxTokens = mod["image_max_tokens"].as<int>();
            }
            if (mod["image_max_dimension"]) {
                modelCfg.imageMaxDimension = mod["image_max_dimension"].as<int>();
            }
            if (mod["image_max_bytes"]) {
                modelCfg.imageMaxBytes = mod["image_max_bytes"].as<int>();
            }
            if (mod["image_provider_hint"]) {
                modelCfg.imageProviderHint = QString::fromStdString(
                    mod["image_provider_hint"].as<std::string>());
            }
        }

        QString    invalid;
        const QUrl url(modelCfg.url, QUrl::StrictMode);
        if (!url.isValid() || url.isRelative() || url.host().isEmpty()
            || (url.scheme() != QStringLiteral("http") && url.scheme() != QStringLiteral("https"))) {
            invalid = QStringLiteral("url must be an absolute HTTP(S) endpoint");
        } else if (modelCfg.timeout <= 0) {
            invalid = QStringLiteral("timeout must be positive");
        } else if (modelCfg.contextTokens <= 0) {
            invalid = QStringLiteral("context must be positive");
        } else if (modelCfg.maxOutputTokens < 0) {
            invalid = QStringLiteral("max_output_tokens must be zero or positive");
        } else if (!modelCfg.authHeader.isEmpty()) {
            static const QRegularExpression headerName(
                QStringLiteral(R"(\A[!#$%&'*+.^_`|~0-9A-Za-z-]+\z)"));
            if (!headerName.match(modelCfg.authHeader).hasMatch())
                invalid = QStringLiteral("auth_header must be an HTTP header name");
        }
        if (!invalid.isEmpty()) {
            QSocConsole::warn() << "Skipping model" << modelCfg.id << ":" << invalid;
            return std::nullopt;
        }
        if (modelCfg.name.isEmpty()) {
            modelCfg.name = modelCfg.id;
        }
        if (modelCfg.model.isEmpty()) {
            modelCfg.model = modelCfg.id;
        }
        return modelCfg;
    } catch (const YAML::Exception &err) {
        QSocConsole::warn() << "Failed to parse model config:" << err.what();
        return std::nullopt;
    }
}

QMap<QString, LLMModelConfig> QLLMService::parseModels(
    const YAML::Node &models, QStringList &warnings)
{
    QMap<QString, LLMModelConfig> entries;
    if (!models.IsDefined() || !models.IsMap()) {
        return entries;
    }
    QHash<QString, int> counts;
    for (const auto &item : models) {
        const auto id = QString::fromStdString(item.first.as<std::string>(""));
        if (id.isEmpty()) {
            continue;
        }
        const int count = ++counts[id];
        if (count == 2) {
            entries.remove(id);
            warnings << QStringLiteral(
                            "Duplicate llm.models key '%1'. Give each entry a unique key "
                            "and set 'model' to the shared model name.")
                            .arg(id);
        }
        if (count > 1) {
            continue;
        }
        if (const auto entry = parseModelEntry(id, item.second)) {
            entries.insert(id, *entry);
        }
    }
    return entries;
}

void QLLMService::loadConfigSettings()
{
    active.reset();
    modelConfigs.clear();
    modelWarnings_.clear();
    defaultModelId.clear();
    currentModelId.clear();

    if (!config) {
        return;
    }

    modelConfigs = parseModels(config->getYamlNode("llm.models"), modelWarnings_);
    for (const auto &warning : std::as_const(modelWarnings_)) {
        QSocConsole::warn() << warning;
    }

    /* Select default model */
    defaultModelId = config->getValue("llm.model");
    visionModelId  = config->getValue("llm.vision_model");

    if (!defaultModelId.isEmpty() && modelConfigs.contains(defaultModelId)) {
        /* Use model registry */
        setCurrentModel(defaultModelId);
    } else if (defaultModelId.isEmpty() && modelWarnings_.isEmpty() && !modelConfigs.isEmpty()) {
        setCurrentModel(modelConfigs.firstKey());
    } else if (!defaultModelId.isEmpty()) {
        QSocConsole::warn() << "Configured llm.model is unavailable:" << defaultModelId
                            << "; select a valid entry with /model";
    }
}

void QLLMService::setupNetworkProxy()
{
    if (!networkManager) {
        return;
    }
    QSocProxy::apply(networkManager, QSocProxy::fromLegacyConfig(config));
}

QNetworkReply *QLLMService::postRequest(
    const LLMModelConfig &endpoint, const QNetworkRequest &request, const json &payload)
{
    const auto proxy = QSocProxy::resolve(endpoint.proxy, QSocProxy::fromLegacyConfig(config));
    QSocProxy::NetworkAccessManager *manager = nullptr;
    const auto                       managers
        = findChildren<QNetworkAccessManager *>(QString(), Qt::FindDirectChildrenOnly);
    for (auto *candidate : managers) {
        auto *configured = dynamic_cast<QSocProxy::NetworkAccessManager *>(candidate);
        if (configured != nullptr && configured->configuration() == proxy) {
            manager = configured;
            break;
        }
    }
    /* Qt may connect queued replies later, so each manager keeps its proxy. */
    if (manager == nullptr) {
        manager = new QSocProxy::NetworkAccessManager(this);
        QSocProxy::apply(manager, proxy);
    }
    return manager->post(request, QByteArray::fromStdString(payload.dump()));
}

QNetworkRequest QLLMService::prepareRequest(const LLMModelConfig &endpoint) const
{
    QNetworkRequest request{QUrl(endpoint.url)};
    /* Qt may read from a closed TLS socket while retiring an HTTP/2 connection. */
    request.setAttribute(QNetworkRequest::Http2AllowedAttribute, false);
    request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    if (endpoint.api == LLMApi::AnthropicMessages) {
        request.setRawHeader("anthropic-version", QLLMAnthropic::apiVersion);
        if (QLLMAnthropic::supportsBlockBinding(endpoint))
            request.setRawHeader("anthropic-beta", "thinking-binding-controls-2026-08-01");
    }

    /* Auth header dispatch: empty or "Authorization" sends the
     * "Bearer <key>" pattern; any other value sends the bare key
     * under that header. */
    if (!endpoint.key.isEmpty()) {
        const bool isBearer = endpoint.authHeader.isEmpty()
                              || endpoint.authHeader.compare("Authorization", Qt::CaseInsensitive)
                                     == 0;
        if (isBearer) {
            request.setRawHeader("Authorization", ("Bearer " + endpoint.key).toUtf8());
        } else {
            request.setRawHeader(endpoint.authHeader.toUtf8(), endpoint.key.toUtf8());
        }
    }

    return request;
}

json QLLMService::buildRequestPayload(
    const QString                &prompt,
    const QString                &systemPrompt,
    double                        temperature,
    bool                          jsonMode,
    const LLMModelConfig         &endpoint,
    const std::optional<QString> &reasoningEffort)
{
    /* Build messages array (OpenAI Chat Completions format) */
    json messages = json::array();

    /* Add system message */
    if (!systemPrompt.isEmpty()) {
        json systemMessage;
        systemMessage["role"]    = "system";
        systemMessage["content"] = systemPrompt.toStdString();
        messages.push_back(systemMessage);
    }

    /* Add user message */
    json userMessage;
    userMessage["role"]    = "user";
    userMessage["content"] = prompt.toStdString();
    messages.push_back(userMessage);

    return buildChatRequest(
        endpoint, messages, json::array(), temperature, reasoningEffort, false, jsonMode);
}

LLMResponse QLLMService::parseResponse(
    QNetworkReply                     *reply,
    LLMApi                             api,
    const QString                     &replayRoute,
    const QByteArray                  &responseData,
    const QLLMResponseLimits          &limits,
    const QString                     &limitError,
    const QLLMDiagnostics::RequestPtr &observation)
{
    LLMResponse response;
    response.success = false;
    if (!limitError.isEmpty()) {
        response.errorMessage = limitError;
        return response;
    }
    if (!qllmJsonDepthAllowed(
            std::string_view(responseData.constData(), responseData.size()), limits.maxJsonDepth)) {
        response.errorMessage = QStringLiteral("LLM response JSON depth limit exceeded");
        return response;
    }

    if (reply->error() != QNetworkReply::NoError) {
        response.success      = false;
        response.errorMessage = httpBillingNotice(reply, responseData);
        if (response.errorMessage.isEmpty())
            response.errorMessage = reply->errorString();
        QSocConsole::warn() << "LLM API request failed:" << response.errorMessage;
        return response;
    }

    try {
        json       jsonResponse = json::parse(responseData.toStdString());
        const auto usage        = jsonResponse.find("usage");
        if (observation && usage != jsonResponse.end())
            observation->usage(*usage, api == LLMApi::AnthropicMessages);
        if (api != LLMApi::OpenAIChat) {
            jsonResponse = api == LLMApi::OpenAIResponses
                               ? QLLMResponses::toChatResponse(jsonResponse, replayRoute)
                               : QLLMAnthropic::toChatResponse(jsonResponse);
            if (jsonResponse.contains("error")) {
                response.success      = false;
                response.errorMessage = QString::fromStdString(
                    jsonResponse["error"].get<std::string>());
                return response;
            }
        }
        if (api == LLMApi::OpenAIResponses
            && !extractAssistantMessage(jsonResponse, nullptr, &response.errorMessage, limits))
            return response;
        response.success  = true;
        response.jsonData = jsonResponse;

        /* Parse OpenAI Chat Completions format */
        if (jsonResponse.contains("choices") && jsonResponse["choices"].is_array()
            && !jsonResponse["choices"].empty()) {
            const json &choice = jsonResponse["choices"][0];
            if (const auto error = finishReasonError(choice); !error.isEmpty())
                return {false, {}, {}, error};
            const bool hasContent = choice.is_object() && choice.contains("message")
                                    && choice["message"].is_object()
                                    && choice["message"].contains("content");
            if (hasContent && choice["message"]["content"].is_string()) {
                response.content = QString::fromStdString(
                    choice["message"]["content"].get<std::string>());
            } else if (hasContent && !choice["message"]["content"].is_null()) {
                response.success      = false;
                response.errorMessage = QStringLiteral(
                    "JSON parse error: message content is not a string");
                return response;
            } else if (choice.is_object() && choice.contains("text") && choice["text"].is_string()) {
                /* Handle streaming response format */
                response.content = QString::fromStdString(choice["text"].get<std::string>());
            } else if (choice.is_object() && choice.contains("text") && !choice["text"].is_null()) {
                response.success      = false;
                response.errorMessage = QStringLiteral("JSON parse error: text is not a string");
                return response;
            }
        }

        /* If content is empty but we have valid JSON, return formatted JSON */
        if (api != LLMApi::OpenAIResponses && response.content.isEmpty() && !jsonResponse.empty()) {
            response.content = QString::fromStdString(jsonResponse.dump(2));
        }

    } catch (const json::exception &e) {
        response.success      = false;
        response.errorMessage = QString("JSON parse error: %1").arg(e.what());
        QSocConsole::warn() << "JSON parse error:" << e.what();
        QSocConsole::warn() << "Raw response:" << responseData;
    }

    return response;
}

bool QLLMService::sameOrigin(const QUrl &left, const QUrl &right)
{
    const auto port = [](const QUrl &url) {
        return url.port(
            url.scheme().compare(QStringLiteral("https"), Qt::CaseInsensitive) == 0 ? 443 : 80);
    };
    return left.scheme().compare(right.scheme(), Qt::CaseInsensitive) == 0
           && left.host().compare(right.host(), Qt::CaseInsensitive) == 0
           && port(left) == port(right);
}

QString QLLMService::countUrl(const LLMModelConfig &endpoint)
{
    if (endpoint.tokenizer.contains(QStringLiteral("://"))) {
        return endpoint.tokenizer;
    }
    if (endpoint.tokenizer == QStringLiteral("auto") && endpoint.api != LLMApi::OpenAIChat
        && !endpoint.url.isEmpty()) {
        QUrl url(endpoint.url);
        url.setPath(
            url.path()
            + (endpoint.api == LLMApi::OpenAIResponses ? QStringLiteral("/input_tokens")
                                                       : QStringLiteral("/count_tokens")));
        return url.toString();
    }
    return {};
}

std::optional<qint64> QLLMService::countTokens(
    const LLMModelConfig &endpoint,
    const json           &messages,
    const json           &tools,
    const QString        &effort,
    std::stop_token       stopToken,
    QString              *error)
{
    if (!endpoint.responseLimits.valid()) {
        *error = QStringLiteral("Invalid LLM response limits");
        return std::nullopt;
    }
    if (const QString invalid = endpoint.effortError(endpoint.reasoning ? effort : QString());
        !invalid.isEmpty()) {
        *error = invalid;
        return std::nullopt;
    }
    const QUrl target(countUrl(endpoint));
    if (!target.isValid() || target.host().isEmpty()) {
        *error = QStringLiteral("no count endpoint");
        return std::nullopt;
    }
    const bool      anthropic = endpoint.api == LLMApi::AnthropicMessages;
    QNetworkRequest request   = sameOrigin(target, QUrl(endpoint.url)) ? prepareRequest(endpoint)
                                                                       : QNetworkRequest();
    request.setUrl(target);
    request.setAttribute(QNetworkRequest::Http2AllowedAttribute, false);
    request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    json body = json::object();
    if (anthropic) {
        request.setRawHeader("anthropic-version", QLLMAnthropic::apiVersion);
        const json whole = buildChatRequest(endpoint, messages, tools, 0.2, effort, false);
        if (whole.contains("error")) {
            *error = QString::fromStdString(whole.at("error").get<std::string>());
            return std::nullopt;
        }
        for (const char *field :
             {"model", "system", "messages", "tools", "tool_choice", "thinking", "output_config"}) {
            if (whole.contains(field)) {
                body[field] = whole.at(field);
            }
        }
    } else if (endpoint.api == LLMApi::OpenAIResponses) {
        json history = messages;
        if (!sameOrigin(target, QUrl(endpoint.url)))
            QLLMResponses::removeReplay(history);
        json whole = buildChatRequest(endpoint, history, tools, 0.2, effort, false);
        if (whole.contains("error")) {
            *error = QString::fromStdString(whole.at("error").get<std::string>());
            return std::nullopt;
        }
        for (const char *field : {"model", "input", "tools", "reasoning"})
            if (whole.contains(field))
                body[field] = std::move(whole.at(field));
    } else {
        body = {{"messages", messages}, {"add_generation_prompt", true}};
        QLLMResponses::removeReplay(body["messages"]);
        if (!endpoint.model.isEmpty()) {
            body["model"] = endpoint.model.toStdString();
        }
        if (!tools.empty()) {
            body["tools"] = tools;
        }
    }
    if (endpoint.api == LLMApi::OpenAIChat && endpoint.chatTemplateKwargs.is_object()
        && !endpoint.chatTemplateKwargs.empty()) {
        body["chat_template_kwargs"] = endpoint.chatTemplateKwargs;
    }
    if (networkManager.isNull()) {
        *error = QStringLiteral("network manager destroyed");
        return std::nullopt;
    }
    const QPointer<QLLMService> owner(this);
    const int               timeout = endpoint.timeout > 0 ? qMin(endpoint.timeout, 10000) : 10000;
    QNetworkReply          *networkReply = postRequest(endpoint, request, body);
    const NetworkWaitResult wait
        = waitForNetworkReply(networkReply, timeout, stopToken, endpoint.responseLimits);
    QPointer<QNetworkReply> reply = wait.reply;
    if (wait.cancelled || stopToken.stop_requested()) {
        drainNetworkReply(reply.data());
        *error = QStringLiteral("cancelled");
        return std::nullopt;
    }
    if (owner.isNull() || reply.isNull()) {
        *error = QStringLiteral("request destroyed");
        return std::nullopt;
    }
    const auto finish = qScopeGuard([&reply] { reply->deleteLater(); });
    if (reply->error() != QNetworkReply::NoError) {
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (reply->error() == QNetworkReply::OperationCanceledError) {
            *error = QStringLiteral("timed out after %1 ms").arg(timeout);
        } else {
            *error = status > 0 ? QStringLiteral("HTTP %1").arg(status) : reply->errorString();
        }
        return std::nullopt;
    }
    if (!wait.response->error.isEmpty()) {
        *error = wait.response->error;
        return std::nullopt;
    }
    try {
        if (!qllmJsonDepthAllowed(
                wait.response->data.toStdString(), endpoint.responseLimits.maxJsonDepth)) {
            *error = QStringLiteral("LLM response JSON depth limit exceeded");
            return std::nullopt;
        }
        const json response = json::parse(wait.response->data.toStdString());
        const auto count    = response.find(
            endpoint.api == LLMApi::OpenAIChat ? "count" : "input_tokens");
        if (count != response.end() && count->is_number_integer() && count->get<qint64>() >= 0) {
            return count->get<qint64>();
        }
    } catch (const json::exception &) {
        /* Reported below as a malformed response. */
    }
    *error = QStringLiteral("response has no token count");
    return std::nullopt;
}

LLMResponse QLLMService::sendRequestToEndpoint(
    const LLMModelConfig &endpoint,
    const QString        &prompt,
    const QString        &systemPrompt,
    double                temperature,
    bool                  jsonMode)
{
    QNetworkRequest request = prepareRequest(endpoint);
    json payload = buildRequestPayload(prompt, systemPrompt, temperature, jsonMode, endpoint);
    if (payload.contains("error")) {
        LLMResponse response;
        response.success      = false;
        response.errorMessage = QString::fromStdString(payload.at("error").get<std::string>());
        return response;
    }

    const auto observation = diagnostics_.begin(QLLMDiagnostics::Kind::Text, endpoint.url, payload);
    auto       failed      = qScopeGuard([&] {
        if (observation)
            observation->finish(QLLMDiagnostics::Outcome::Failed);
    });
    const QPointer<QLLMService> owner(this);
    if (networkManager.isNull()) {
        LLMResponse response;
        response.success      = false;
        response.errorMessage = QStringLiteral("Network manager destroyed");
        return response;
    }
    if (observation)
        observation->posted();
    QNetworkReply *networkReply = postRequest(endpoint, request, payload);
    observeReply(networkReply, observation);
    const auto wait
        = waitForNetworkReply(networkReply, endpoint.timeout, {}, endpoint.responseLimits);
    QPointer<QNetworkReply> reply = wait.reply;

    if (owner.isNull()) {
        LLMResponse response;
        response.success      = false;
        response.errorMessage = QStringLiteral("LLM service destroyed");
        return response;
    }
    if (owner->networkManager.isNull()) {
        LLMResponse response;
        response.success      = false;
        response.errorMessage = QStringLiteral("Network manager destroyed");
        return response;
    }
    if (reply.isNull()) {
        LLMResponse response;
        response.success      = false;
        response.errorMessage = QStringLiteral("Network reply destroyed");
        return response;
    }

    LLMResponse response = parseResponse(
        reply.data(),
        endpoint.api,
        QLLMResponses::replayRoute(endpoint),
        wait.response->data,
        endpoint.responseLimits,
        wait.response->error,
        observation);
    if (observation)
        observation->finish(
            response.success ? QLLMDiagnostics::Outcome::Completed
            : wait.response->error.isEmpty()
                    && reply->error() == QNetworkReply::OperationCanceledError
                ? QLLMDiagnostics::Outcome::TimedOut
                : QLLMDiagnostics::Outcome::Failed);
    reply->deleteLater();

    return response;
}

void QLLMService::abortStream()
{
    const QPointer<QLLMService> owner(this);
    const StreamStatePtr        state = currentStream;
    if (!claimTerminal(state, StreamOutcome::Aborted)) {
        return;
    }
    stopStreamReply(owner, state);
    if (!owner.isNull()) {
        emit owner->streamError(QStringLiteral("Aborted by user"));
    }
}

void QLLMService::sendChatCompletionStream(
    const json                   &messages,
    const json                   &tools,
    double                        temperature,
    const std::optional<QString> &reasoningEffort)
{
    if (!hasEndpoint()) {
        emit streamError(
            active ? QStringLiteral("Invalid LLM response limits")
                   : QStringLiteral("No LLM endpoint configured"));
        return;
    }
    const quint64 generation = ++streamGeneration;

    /* Abort any existing stream request before starting a new one */
    const QPointer<QLLMService> owner(this);
    const StreamStatePtr        previous = currentStream;
    if (claimTerminal(previous, StreamOutcome::Superseded)) {
        stopStreamReply(owner, previous);
        if (owner.isNull()) {
            return;
        }
    }

    const LLMModelConfig endpoint = *active;
    QNetworkRequest      request  = prepareRequest(endpoint);

    const bool anthropic = endpoint.api == LLMApi::AnthropicMessages;
    const json payload
        = buildChatRequest(endpoint, messages, tools, temperature, reasoningEffort, true);
    if (payload.contains("error")) {
        emit streamError(QString::fromStdString(payload.at("error").get<std::string>()));
        return;
    }

    const auto observation
        = diagnostics_.begin(QLLMDiagnostics::Kind::Stream, endpoint.url, payload);
    auto failed = qScopeGuard([&] {
        if (observation)
            observation->finish(QLLMDiagnostics::Outcome::Failed);
    });
    if (networkManager.isNull()) {
        emit streamError(QStringLiteral("Network manager destroyed"));
        return;
    }
    if (observation)
        observation->posted();
    QNetworkReply *reply = postRequest(endpoint, request, payload);
    if (reply == nullptr) {
        emit streamError(QStringLiteral("Network request failed to start"));
        return;
    }
    observeReply(reply, observation);
    failed.dismiss();
    auto state              = std::make_shared<StreamState>();
    state->observation      = observation;
    state->reply            = reply;
    state->reasoningMode    = payload.contains("reasoning_effort") || payload.contains("thinking");
    state->rawChatReasoning = endpoint.rawReasoning && endpoint.reasoning
                              && endpoint.api == LLMApi::OpenAIChat;
    state->limits           = endpoint.responseLimits;
    reply->setReadBufferSize(64 * 1024);
    state->generation = generation;
    if (endpoint.api == LLMApi::OpenAIResponses)
        state->responsesRoute = QLLMResponses::replayRoute(endpoint);
    if (anthropic) {
        state->anthropic.emplace();
    }
    currentStream = state;

    /* Set timeout */
    auto *timer = new QTimer(reply);
    timer->setSingleShot(true);
    state->timer = timer;
    connect(timer, &QTimer::timeout, this, [this, state]() {
        const StreamStatePtr        active = state;
        const QPointer<QLLMService> owner(this);
        if (!claimTerminal(active, StreamOutcome::TimedOut)) {
            return;
        }
        stopStreamReply(owner, active);
        if (!owner.isNull()) {
            emit owner
                ->streamError(QStringLiteral("Request timeout"), {QLLMStreamFailure::Transient});
        }
    });
    timer->start(endpoint.timeout);

    /* Handle incoming data */
    connect(reply, &QNetworkReply::readyRead, this, [this, state]() {
        const StreamStatePtr        active = state;
        const QPointer<QLLMService> owner(this);
        if (!isStreamActive(owner, active)) {
            return;
        }

        /* Reset timeout timer on each data received */
        if (!active->timer.isNull()) {
            active->timer->start();
        }

        QNetworkReply *reply = active->reply.data();
        if (reply == nullptr) {
            return;
        }
        if (readStreamReply(owner, active)
            && reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() < 400)
            scheduleStreamConsumption(owner, active);
    });

    /* Handle completion */
    connect(reply, &QNetworkReply::finished, this, [this, state]() {
        const StreamStatePtr        active = state;
        const QPointer<QLLMService> owner(this);
        if (!isStreamActive(owner, active)) {
            return;
        }

        if (!active->timer.isNull()) {
            active->timer->stop();
        }
        QNetworkReply *reply = active->reply.data();
        if (reply == nullptr) {
            return;
        }
        active->replyFinished = true;

        if (reply->error() != QNetworkReply::NoError) {
            /* Prefix the HTTP status code so downstream classification can
             * dispatch on an exact code instead of fuzzy-matching the body.
             * Status 0 means the request never reached the server (DNS,
             * TLS, connection-refused, abort, etc). */
            const int httpStatus
                = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            active->terminalError = QString("[HTTP %1] ").arg(httpStatus) + reply->errorString();
            active->errorDetails.kind         = classifyNetworkFailure(reply->error(), httpStatus);
            active->errorDetails.retryAfterMs = retryAfterMs(reply->rawHeader("Retry-After"));
            if (!readStreamReply(owner, active))
                return;
            active->transportFailed = true;
            scheduleStreamConsumption(owner, active);
            return;
        }

        if (!readStreamReply(owner, active))
            return;
        if (!active->buffer.isEmpty() && !active->buffer.endsWith('\n')) {
            active->buffer += '\n';
        }
        scheduleStreamConsumption(owner, active);
    });

    connect(reply, &QObject::destroyed, this, [this, state]() {
        const StreamStatePtr        active = state;
        const QPointer<QLLMService> owner(this);
        if (!claimTerminal(active, StreamOutcome::Failed)) {
            return;
        }
        active->reply.clear();
        active->timer.clear();
        const quint64 generation = active->generation;
        QTimer::singleShot(0, [owner, generation]() {
            if (owner.isNull() || owner->streamGeneration != generation) {
                return;
            }
            emit owner->streamError(QStringLiteral("[HTTP 0] Network reply destroyed"));
        });
    });
}

bool QLLMService::claimTerminal(const StreamStatePtr &state, StreamOutcome outcome)
{
    if (!state || currentStream != state || state->outcome != StreamOutcome::Active) {
        return false;
    }
    state->outcome = outcome;
    if (state->observation) {
        state->observation->usage(
            state->anthropic ? state->anthropic->rawUsage() : state->usage,
            state->anthropic.has_value());
        QLLMDiagnostics::Outcome observed = QLLMDiagnostics::Outcome::Failed;
        switch (outcome) {
        case StreamOutcome::Completed:
            observed = QLLMDiagnostics::Outcome::Completed;
            break;
        case StreamOutcome::TimedOut:
            observed = QLLMDiagnostics::Outcome::TimedOut;
            break;
        case StreamOutcome::Aborted:
            observed = QLLMDiagnostics::Outcome::Cancelled;
            break;
        case StreamOutcome::Superseded:
            observed = QLLMDiagnostics::Outcome::Superseded;
            break;
        case StreamOutcome::OwnerDestroyed:
            observed = QLLMDiagnostics::Outcome::Destroyed;
            break;
        default:
            break;
        }
        state->observation->finish(observed);
    }
    currentStream.reset();
    return true;
}

bool QLLMService::isStreamActive(const QPointer<QLLMService> &owner, const StreamStatePtr &state)
{
    return !owner.isNull() && state && owner->currentStream == state
           && state->outcome == StreamOutcome::Active && !state->reply.isNull();
}

bool QLLMService::readStreamReply(const QPointer<QLLMService> &owner, const StreamStatePtr &state)
{
    if (!isStreamActive(owner, state))
        return false;
    auto        *reply     = state->reply.data();
    const qint64 available = reply->bytesAvailable();
    if (!state->limits.valid() || available > state->limits.maxBytes - state->receivedBytes
        || available > state->limits.maxBytes - state->buffer.size()) {
        failStream(owner, state, QStringLiteral("LLM response byte or event buffer limit exceeded"));
        return false;
    }
    if (available > 0) {
        const QByteArray chunk = reply->read(available);
        state->buffer += chunk;
        state->receivedBytes += chunk.size();
    }
    return true;
}

void QLLMService::scheduleStreamConsumption(
    const QPointer<QLLMService> &owner, const StreamStatePtr &state)
{
    if (!isStreamActive(owner, state) || state->consumeScheduled) {
        return;
    }
    state->consumeScheduled = true;
    QTimer::singleShot(0, [owner, state]() {
        state->consumeScheduled = false;
        consumeStream(owner, state);
    });
}

void QLLMService::consumeStream(const QPointer<QLLMService> &owner, const StreamStatePtr &state)
{
    if (!isStreamActive(owner, state) || state->processing) {
        return;
    }

    state->processing        = true;
    const ParseResult result = processStreamBuffer(owner, state);
    state->processing        = false;

    if (!isStreamActive(owner, state)) {
        return;
    }
    if (state->awaitingBufferedUsage) {
        failStream(owner, state, state->terminalError);
        return;
    }
    if (result == ParseResult::TransportError && state->reply) {
        const QString notice = httpBillingNotice(state->reply, state->buffer);
        if (!notice.isEmpty()) {
            state->terminalError = notice;
            state->errorDetails  = {QLLMStreamFailure::Billing, -1};
            state->buffer.clear();
        }
    }
    if (result == ParseResult::TransportError && !state->buffer.isEmpty()) {
        state->terminalError += "\n" + QString::fromUtf8(state->buffer);
        state->buffer.clear();
    }
    if (result == ParseResult::ProviderError || result == ParseResult::TransportError) {
        failStream(owner, state, state->terminalError);
        return;
    }
    if (result == ParseResult::Malformed) {
        failStream(owner, state, QStringLiteral("Malformed streaming response from LLM"));
        return;
    }
    if (result == ParseResult::Stopped || (result != ParseResult::Done && !state->replyFinished)) {
        return;
    }
    if (!state->sawAssistantChoice) {
        const auto mime = state->reply->header(QNetworkRequest::ContentTypeHeader)
                              .toString()
                              .section(';', 0, 0)
                              .trimmed();
        if (result != ParseResult::Done && state->onlyKeepalives
            && state->reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 200
            && mime.compare(QStringLiteral("text/event-stream"), Qt::CaseInsensitive) == 0)
            state->errorDetails.kind = QLLMStreamFailure::Transient;
        failStream(owner, state, QStringLiteral("Malformed streaming response from LLM"));
        return;
    }
    if (result != ParseResult::Done && state->finishReason.isEmpty()) {
        state->errorDetails.kind = QLLMStreamFailure::Transient;
        failStream(owner, state, QStringLiteral("LLM stream closed before a terminal event"));
        return;
    }

    const bool replyFinished = state->replyFinished;
    const json response      = buildStreamResponse(state);
    QString    validationError;
    if (!extractAssistantMessage(
            response, nullptr, &validationError, state->limits, &state->errorDetails.kind)) {
        failStream(owner, state, validationError);
        return;
    }
    if (detectReasoningLoop(state, {})) {
        failStream(owner, state, state->terminalError);
        return;
    }
    if (!owner->claimTerminal(state, StreamOutcome::Completed)) {
        return;
    }
    if (replyFinished) {
        stopStreamReply(owner, state);
    } else {
        drainStreamReply(owner, state);
    }
    if (!owner.isNull()) {
        emit owner->streamComplete(response);
    }
}

void QLLMService::failStream(
    const QPointer<QLLMService> &owner, const StreamStatePtr &state, const QString &error)
{
    if (owner.isNull() || !owner->claimTerminal(state, StreamOutcome::Failed)) {
        return;
    }
    if (state->errorDetails.kind == QLLMStreamFailure::OutputLimit) {
        state->errorDetails.outputLimit = true;
        if (!state->messageArgumentBytes.isEmpty()) {
            state->errorDetails.kind = QLLMStreamFailure::IncompleteToolCall;
        }
    }
    json reportedUsage = state->anthropic ? state->anthropic->rawUsage() : std::move(state->usage);
    if (reportedUsage.is_object() && !reportedUsage.empty()) {
        state->errorDetails.usage = std::move(reportedUsage);
    }
    stopStreamReply(owner, state);
    if (!owner.isNull()) {
        emit owner->streamError(capErrorText(error), std::move(state->errorDetails));
    }
}

bool QLLMService::detectReasoningLoop(const StreamStatePtr &state, const QString &delta)
{
    if (state->hasText)
        return false;
    const auto check = [&state] {
        if (!repeatsReasoningTail(state->reasoningTail))
            return false;
        state->terminalError     = QStringLiteral("Model reasoning repeated an exact cycle");
        state->errorDetails.kind = QLLMStreamFailure::ThinkingLoop;
        return true;
    };
    if (delta.isEmpty())
        return check();
    for (qsizetype offset = 0; offset < delta.size();) {
        const qsizetype count
            = qMin(reasoningStride - state->reasoningSinceScan, delta.size() - offset);
        state->reasoningTail.append(QStringView(delta).mid(offset, count));
        if (state->reasoningTail.size() > reasoningWindow)
            state->reasoningTail.remove(0, state->reasoningTail.size() - reasoningWindow);
        offset += count;
        state->reasoningSinceScan += count;
        if (state->reasoningSinceScan == reasoningStride) {
            state->reasoningSinceScan = 0;
            if (check())
                return true;
        }
    }
    return false;
}

void QLLMService::stopStreamReply(const QPointer<QLLMService> &owner, const StreamStatePtr &state)
{
    if (!state) {
        return;
    }

    QPointer<QTimer>        timer = state->timer;
    QPointer<QNetworkReply> reply = state->reply;
    state->timer.clear();
    state->reply.clear();

    if (!timer.isNull()) {
        timer->stop();
        if (!owner.isNull()) {
            QObject::disconnect(timer.data(), nullptr, owner.data(), nullptr);
        }
    }
    if (reply.isNull()) {
        return;
    }
    if (!owner.isNull()) {
        QObject::disconnect(reply.data(), nullptr, owner.data(), nullptr);
    }
    if (reply->isRunning()) {
        reply->abort();
    }
    if (!reply.isNull()) {
        reply->deleteLater();
    }
}

void QLLMService::drainStreamReply(const QPointer<QLLMService> &owner, const StreamStatePtr &state)
{
    if (!state) {
        return;
    }

    QPointer<QTimer>        timer = state->timer;
    QPointer<QNetworkReply> reply = state->reply;
    state->timer.clear();
    state->reply.clear();

    if (!timer.isNull()) {
        timer->stop();
        if (!owner.isNull()) {
            QObject::disconnect(timer.data(), nullptr, owner.data(), nullptr);
        }
    }
    if (reply.isNull()) {
        return;
    }
    if (!owner.isNull()) {
        QObject::disconnect(reply.data(), nullptr, owner.data(), nullptr);
    }
    if (!reply->isRunning()) {
        reply->deleteLater();
        return;
    }

    QObject::connect(reply.data(), &QNetworkReply::finished, reply.data(), &QObject::deleteLater);
    if (!timer.isNull()) {
        QObject::connect(timer.data(), &QTimer::timeout, reply.data(), [reply]() {
            if (reply.isNull()) {
                return;
            }
            if (reply->isRunning()) {
                reply->abort();
            }
            if (!reply.isNull()) {
                reply->deleteLater();
            }
        });
        timer->start();
    }
}

QLLMService::ParseResult QLLMService::processStreamBuffer(
    const QPointer<QLLMService> &owner, const StreamStatePtr &state)
{
    /* HTTP error bodies can themselves contain SSE data. Keep the transport status. */
    if (state->transportFailed
        && state->reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() >= 400)
        return ParseResult::TransportError;

    const auto dispatchEvent = [&]() {
        QByteArray data = std::move(state->eventData);
        state->eventData.clear();
        if (data.endsWith('\n'))
            data.chop(1);
        return data.isEmpty() ? ParseResult::NeedMore : parseStreamLine(owner, state, data);
    };
    while (true) {
        if (!isStreamActive(owner, state)) {
            return ParseResult::Stopped;
        }
        if (state->skipStreamLf && !state->buffer.isEmpty()) {
            state->skipStreamLf = false;
            if (state->buffer.front() == '\n')
                state->buffer.remove(0, 1);
        }
        const auto &buffer = state->buffer;
        const auto end = std::ranges::find_if(buffer, [](char c) { return c == '\n' || c == '\r'; });
        if (end == buffer.cend()) {
            if (state->buffer.size() > state->limits.maxEventBytes) {
                state->terminalError = QStringLiteral("LLM response event limit exceeded");
                return ParseResult::ProviderError;
            }
            if (state->transportFailed)
                return ParseResult::TransportError;
            return state->replyFinished ? dispatchEvent() : ParseResult::NeedMore;
        }

        const qsizetype lineEnd = end - buffer.cbegin();
        if (lineEnd > state->limits.maxEventBytes) {
            state->terminalError = QStringLiteral("LLM response event limit exceeded");
            return ParseResult::ProviderError;
        }
        state->skipStreamLf = state->buffer.at(lineEnd) == '\r';
        QByteArray rawLine  = state->buffer.left(lineEnd);
        state->buffer.remove(0, lineEnd + 1);
        if (state->firstStreamLine) {
            state->firstStreamLine = false;
            if (rawLine.startsWith(QByteArray::fromHex("efbbbf")))
                rawLine.remove(0, 3);
        }
        if (rawLine.isEmpty()) {
            const ParseResult result = dispatchEvent();
            if (result != ParseResult::NeedMore)
                return result;
            continue;
        }
        if (rawLine.startsWith(':'))
            continue;

        const qsizetype  separator = rawLine.indexOf(':');
        const QByteArray field     = separator < 0 ? rawLine : rawLine.left(separator);
        if (field != QByteArrayLiteral("data")) {
            if (field != "event" && field != "id" && field != "retry")
                state->onlyKeepalives = false;
            if (state->transportFailed)
                state->terminalError += "\n" + QString::fromUtf8(rawLine);
            continue;
        }

        QByteArray data = separator < 0 ? QByteArray() : rawLine.mid(separator + 1);
        if (data.startsWith(' '))
            data.remove(0, 1);
        if (data.size() > state->limits.maxEventBytes - state->eventData.size()) {
            state->terminalError = QStringLiteral("LLM response event limit exceeded");
            return ParseResult::ProviderError;
        }
        state->eventData += data;
        state->eventData += '\n';
    }
}

QLLMService::ParseResult QLLMService::parseStreamLine(
    const QPointer<QLLMService> &owner, const StreamStatePtr &state, const QByteArray &line)
{
    if (!isStreamActive(owner, state)) {
        return ParseResult::Stopped;
    }
    /* Check for stream end */
    if (line == QByteArrayLiteral("[DONE]")) {
        state->onlyKeepalives = false;
        return state->responsesRoute.isEmpty() && !state->anthropic ? ParseResult::Done
                                                                    : ParseResult::NeedMore;
    }

    if (!qllmJsonDepthAllowed(
            std::string_view(line.constData(), line.size()), state->limits.maxJsonDepth)) {
        state->terminalError = QStringLiteral("LLM response JSON depth limit exceeded");
        return ParseResult::ProviderError;
    }
    json chunk;
    try {
        chunk = json::parse(line.constBegin(), line.constEnd());
    } catch (const json::exception &error) {
        QSocConsole::warn() << "Failed to parse stream chunk:" << error.what();
        return ParseResult::Malformed;
    }

    /* Only consume a usage trailer already buffered after a terminal finish reason. */
    if (state->awaitingBufferedUsage) {
        if (chunk.contains("usage") && chunk["usage"].is_object())
            state->usage = std::move(chunk["usage"]);
        return ParseResult::ProviderError;
    }
    if (state->onlyKeepalives && (!chunk.is_object() || chunk.value("type", json()) != "ping"))
        state->onlyKeepalives = false;
    const auto &payload = chunk.is_object() && chunk.value("type", json()) == "response.failed"
                                  && chunk.contains("response")
                              ? chunk.at("response")
                              : chunk;
    if (payload.is_object()
        && (payload.contains("error") || payload.value("type", json()) == "error")) {
        const QString notice = billingNotice(
            payload.contains("error") ? payload.at("error") : payload,
            payload.value("status", json()) == 402 ? 402 : 0);
        if (!notice.isEmpty()) {
            state->terminalError = notice;
            state->errorDetails  = {QLLMStreamFailure::Billing, -1};
            return ParseResult::ProviderError;
        }
    }
    if (!state->responsesRoute.isEmpty())
        return parseResponsesEvent(owner, state, chunk);
    if (state->anthropic) {
        return parseAnthropicEvent(owner, state, chunk);
    }

    if (chunk.is_object() && chunk.contains("error") && !chunk["error"].is_null()) {
        state->terminalError     = providerStreamError(chunk["error"]);
        state->errorDetails.kind = classifyOpenAIError(chunk, chunk["error"]);
        return ParseResult::ProviderError;
    }

    const QString validationError = validateStreamChunk(chunk);
    if (!validationError.isEmpty()) {
        QSocConsole::warn() << "Malformed stream chunk:" << validationError;
        return ParseResult::Malformed;
    }
    if (chunk.contains("choices") && chunk["choices"].is_array() && !chunk["choices"].empty()) {
        state->sawAssistantChoice = true;
    }

    /* Some servers (and the final include_usage chunk) carry
     * `usage` at the chunk root with an empty `choices` array.
     * Capture it before the empty-choices early-return so
     * buildStreamResponse can include the real numbers. */
    if (chunk.contains("usage") && chunk["usage"].is_object()) {
        state->usage = chunk["usage"];
    }

    if (!chunk.contains("choices") || chunk["choices"].empty()) {
        return ParseResult::NeedMore;
    }

    const json &choice     = chunk["choices"].front();
    const json  emptyDelta = json::object();
    const json &delta = choice.contains("delta") && choice["delta"].is_object() ? choice["delta"]
                                                                                : emptyDelta;

    if (const auto error = finishReasonError(choice, &state->errorDetails.kind); !error.isEmpty()) {
        if (state->errorDetails.kind == QLLMStreamFailure::OutputLimit) {
            state->errorDetails.outputLimit = true;
            if (!state->toolCalls.isEmpty()
                || (delta.contains("tool_calls") && !delta["tool_calls"].empty())) {
                state->errorDetails.kind = QLLMStreamFailure::IncompleteToolCall;
            }
        }
        state->terminalError = error;
        if (state->usage.empty() && !state->buffer.isEmpty()) {
            state->awaitingBufferedUsage = true;
            return ParseResult::NeedMore;
        }
        return ParseResult::ProviderError;
    }

    /* Servers name the reasoning delta differently. The first non-empty
     * alias wins, so a chunk carrying two aliases is shown once. The text
     * of reasoning_details is the fallback. */
    QStringList reasoningParts;
    QString     reasoningField;
    for (const char *field : {"reasoning_content", "reasoning", "reasoning_text"}) {
        const auto value = delta.find(field);
        if (value != delta.end() && value->is_string()
            && !value->get_ref<const std::string &>().empty()) {
            reasoningField = QString::fromLatin1(field);
            reasoningParts.append(QString::fromStdString(value->get<std::string>()));
            break;
        }
    }
    if (reasoningField.isEmpty() && delta.contains("reasoning_details")
        && delta["reasoning_details"].is_array()) {
        reasoningField = QStringLiteral("reasoning_content");
        for (const auto &detail : delta["reasoning_details"]) {
            if (detail.contains("text") && detail["text"].is_string()
                && !detail["text"].get_ref<const std::string &>().empty()) {
                reasoningParts.append(QString::fromStdString(detail["text"].get<std::string>()));
            }
        }
    }
    const bool    hasContent = delta.contains("content") && delta["content"].is_string();
    const QString content    = hasContent ? QString::fromStdString(
                                                delta["content"].get_ref<const std::string &>())
                                          : QString();
    state->hasText           = state->hasText || !content.trimmed().isEmpty();
    for (const QString &reasoning : reasoningParts) {
        if (state->rawChatReasoning && detectReasoningLoop(state, reasoning))
            return ParseResult::ProviderError;
        if (state->reasoningField.isEmpty()) {
            state->reasoningField = reasoningField;
        }
        state->reasoning += reasoning;
        emit owner->streamReasoningChunk(reasoning);
        if (!isStreamActive(owner, state)) {
            return ParseResult::Stopped;
        }
    }

    /* Handle content chunks */
    if (hasContent) {
        state->content += content;
        emit owner->streamChunk(content);
        if (!isStreamActive(owner, state)) {
            return ParseResult::Stopped;
        }
    }

    /* Handle tool calls */
    if (delta.contains("tool_calls") && delta["tool_calls"].is_array()) {
        for (const auto &toolCall : delta["tool_calls"]) {
            const auto    field = toolCall.find("index");
            const quint64 index = field == toolCall.end() || field->is_null()
                                      ? 0
                                      : field->get<quint64>();

            /* Initialize tool call entry if needed */
            if (!state->toolCalls.contains(index)) {
                if (state->toolCalls.size() >= state->limits.maxToolCalls) {
                    state->terminalError = QStringLiteral("LLM tool call count limit exceeded");
                    return ParseResult::ProviderError;
                }
                state->toolCalls[index]
                    = {{"id", ""},
                       {"type", "function"},
                       {"function", {{"name", ""}, {"arguments", ""}}}};
            }

            const auto mergeStableString = [](json &target, const json &fragment) {
                const std::string incoming = fragment.get<std::string>();
                if (incoming.empty()) {
                    return true;
                }
                const std::string current = target.get<std::string>();
                if (!current.empty() && current != incoming) {
                    return false;
                }
                target = incoming;
                return true;
            };

            /* Update ID if present. Some endpoints (e.g. Qwen3 streaming)
             * emit `"id": null` in continuation chunks; only copy when it
             * is a real string so accumulated values stay string-typed. */
            if (toolCall.contains("id") && toolCall["id"].is_string()) {
                if (!mergeStableString(state->toolCalls[index]["id"], toolCall["id"])) {
                    return ParseResult::Malformed;
                }
            }

            /* Update function info */
            if (toolCall.contains("function") && toolCall["function"].is_object()) {
                auto &accFunc = state->toolCalls[index]["function"];

                if (toolCall["function"].contains("name")
                    && toolCall["function"]["name"].is_string()) {
                    if (!mergeStableString(accFunc["name"], toolCall["function"]["name"])) {
                        return ParseResult::Malformed;
                    }
                }

                if (toolCall["function"].contains("arguments")
                    && toolCall["function"]["arguments"].is_string()) {
                    auto       &args = accFunc["arguments"].get_ref<std::string &>();
                    const auto &fragment
                        = toolCall["function"]["arguments"].get_ref<const std::string &>();
                    if (fragment.size()
                        > static_cast<std::size_t>(state->limits.maxArgumentBytes) - args.size()) {
                        state->terminalError = QStringLiteral("LLM tool argument limit exceeded");
                        return ParseResult::ProviderError;
                    }
                    args += fragment;
                }
            }

            if (!owner->isSignalConnected(QMetaMethod::fromSignal(&QLLMService::streamToolCall)))
                continue;

            const auto &call     = state->toolCalls[index];
            const auto &function = call["function"];
            const QString toolId = QString::fromStdString(call["id"].get_ref<const std::string &>());
            const QString funcName = QString::fromStdString(
                function["name"].get_ref<const std::string &>());
            const QString funcArgs = QString::fromStdString(
                function["arguments"].get_ref<const std::string &>());

            emit owner->streamToolCall(toolId, funcName, funcArgs);
            if (!isStreamActive(owner, state)) {
                return ParseResult::Stopped;
            }
        }
    }

    /* Preserve the finish reason, but keep reading through the usage
     * chunk and [DONE] marker that may follow it. */
    if (choice.contains("finish_reason") && choice["finish_reason"].is_string()) {
        state->finishReason = QString::fromStdString(choice["finish_reason"].get<std::string>());
    }

    return ParseResult::NeedMore;
}

QLLMService::ParseResult QLLMService::parseResponsesEvent(
    const QPointer<QLLMService> &owner, const StreamStatePtr &state, const json &event)
{
    try {
        const auto &type          = event.at("type").get_ref<const std::string &>();
        state->sawAssistantChoice = state->sawAssistantChoice || type.starts_with("response.");
        if (type == "response.completed" || type == "response.failed"
            || type == "response.incomplete") {
            const auto &response = event.at("response");
            if (response.at("status") != type.substr(9))
                return ParseResult::Malformed;
            state->responsesCompletion
                = QLLMResponses::toChatResponse(response, state->responsesRoute);
            state->usage = response.value("usage", json::object());
            if (state->responsesCompletion.contains("error")) {
                if (state->responsesCompletion.value("incomplete_reply", false))
                    state->errorDetails.kind = QLLMStreamFailure::OutputLimit;
                if (type == "response.completed" && response.at("output").is_array()
                    && response.at("output").empty())
                    state->errorDetails.kind = QLLMStreamFailure::EmptyResponse;
                if (type == "response.failed" && response.contains("error"))
                    state->errorDetails.kind = classifyOpenAIError(event, response.at("error"));
                state->terminalError = providerStreamError(state->responsesCompletion.at("error"));
                return ParseResult::ProviderError;
            }
            return ParseResult::Done;
        }
        if (type == "error") {
            const auto  nested   = event.find("error");
            const auto &error    = nested != event.end() && !nested->is_null() ? *nested : event;
            state->terminalError = providerStreamError(error);
            state->errorDetails.kind = classifyOpenAIError(event, error);
            const auto status        = event.value("status", json());
            if (state->errorDetails.kind == QLLMStreamFailure::RateLimited && status != 503
                && status != 529) {
                state->terminalError.prepend(QStringLiteral("[HTTP 429] "));
            }
            return ParseResult::ProviderError;
        }
        if (type == "response.output_text.delta" || type == "response.refusal.delta") {
            const auto text = QString::fromStdString(event.at("delta").get<std::string>());
            state->hasText  = state->hasText || !text.trimmed().isEmpty();
            emit owner->streamChunk(text);
        } else if (
            type == "response.reasoning_summary_text.delta"
            || type == "response.reasoning_text.delta") {
            const auto reasoning = QString::fromStdString(event.at("delta").get<std::string>());
            if (type == "response.reasoning_text.delta" && detectReasoningLoop(state, reasoning))
                return ParseResult::ProviderError;
            emit owner->streamReasoningChunk(reasoning);
        } else if (type == "response.output_item.added" && event.at("item").at("type") == "function_call") {
            const auto &item  = event.at("item");
            const auto  index = qllmStreamIndex(event.at("output_index"));
            if (!index)
                return ParseResult::Malformed;
            if (state->toolCalls.contains(*index)
                || state->toolCalls.size() >= state->limits.maxToolCalls)
                return ParseResult::Malformed;
            state->toolCalls.insert(*index, {{"id", item.at("call_id")}, {"name", item.at("name")}});
            state->messageArgumentBytes.insert(*index, 0);
            emit owner->streamToolCall(
                QString::fromStdString(item.at("call_id").get<std::string>()),
                QString::fromStdString(item.at("name").get<std::string>()),
                {});
        } else if (type == "response.function_call_arguments.delta") {
            const auto index = qllmStreamIndex(event.at("output_index"));
            if (!index)
                return ParseResult::Malformed;
            auto bytes = state->messageArgumentBytes.find(*index);
            if (bytes == state->messageArgumentBytes.end())
                return ParseResult::Malformed;
            const auto &part = event.at("delta").get_ref<const std::string &>();
            if (part.size()
                > static_cast<std::size_t>(state->limits.maxArgumentBytes - bytes.value())) {
                state->terminalError = QStringLiteral("LLM tool argument limit exceeded");
                return ParseResult::ProviderError;
            }
            bytes.value() += static_cast<qint64>(part.size());
            const auto &call = state->toolCalls.constFind(*index).value();
            emit        owner->streamToolCall(
                QString::fromStdString(call.at("id").get<std::string>()),
                QString::fromStdString(call.at("name").get<std::string>()),
                QString::fromStdString(part));
        }
        return isStreamActive(owner, state) ? ParseResult::NeedMore : ParseResult::Stopped;
    } catch (const json::exception &) {
        return ParseResult::Malformed;
    }
}

QLLMService::ParseResult QLLMService::parseAnthropicEvent(
    const QPointer<QLLMService> &owner, const StreamStatePtr &state, const json &event)
{
    const auto rejectLimit = [&state]() {
        state->terminalError = QStringLiteral("LLM tool call or argument limit exceeded");
        return ParseResult::ProviderError;
    };
    if (!event.is_object())
        return ParseResult::Malformed;
    try {
        const std::string type = event.value("type", std::string());
        if (type == "content_block_start") {
            const auto &block = event.at("content_block");
            if (block.value("type", std::string()) == "tool_use") {
                const auto index = qllmStreamIndex(event.at("index"));
                if (!index)
                    return ParseResult::Malformed;
                if (state->messageArgumentBytes.contains(*index)
                    || state->messageArgumentBytes.size() >= state->limits.maxToolCalls)
                    return rejectLimit();
                const auto input = block.find("input");
                if (input != block.end()
                    && input->dump().size()
                           > static_cast<std::size_t>(state->limits.maxArgumentBytes))
                    return rejectLimit();
                state->messageArgumentBytes.insert(*index, 0);
            }
        } else if (type == "content_block_delta") {
            const auto &delta = event.at("delta");
            if (delta.value("type", std::string()) == "input_json_delta") {
                const auto index = qllmStreamIndex(event.at("index"));
                if (!index)
                    return ParseResult::Malformed;
                const auto found = state->messageArgumentBytes.find(*index);
                if (found == state->messageArgumentBytes.end())
                    return ParseResult::Malformed;
                const auto &fragment = delta.at("partial_json").get_ref<const std::string &>();
                if (fragment.size()
                    > static_cast<std::size_t>(state->limits.maxArgumentBytes - found.value()))
                    return rejectLimit();
                found.value() += static_cast<qint64>(fragment.size());
            }
        }
    } catch (const json::exception &) {
        return ParseResult::Malformed;
    }
    QLLMAnthropic::StreamDecoder::Delta  delta;
    QString                              error;
    QLLMAnthropic::StreamDecoder::Status status;
    try {
        status = state->anthropic->feed(event, &delta, &error);
    } catch (const json::exception &) {
        return ParseResult::Malformed;
    }
    state->sawAssistantChoice = state->anthropic->started();
    if (status == QLLMAnthropic::StreamDecoder::Status::Error) {
        state->terminalError = error;
        return ParseResult::ProviderError;
    }
    if (status == QLLMAnthropic::StreamDecoder::Status::Malformed) {
        QSocConsole::warn() << "Malformed stream event";
        return ParseResult::Malformed;
    }
    if (!delta.reasoning.isEmpty()) {
        emit owner->streamReasoningChunk(delta.reasoning);
        if (!isStreamActive(owner, state)) {
            return ParseResult::Stopped;
        }
    }
    if (!delta.text.isEmpty()) {
        state->hasText = true;
        emit owner->streamChunk(delta.text);
        if (!isStreamActive(owner, state)) {
            return ParseResult::Stopped;
        }
    }
    if (delta.tool) {
        emit owner->streamToolCall(delta.toolId, delta.toolName, delta.toolArguments);
        if (!isStreamActive(owner, state)) {
            return ParseResult::Stopped;
        }
    }
    return status == QLLMAnthropic::StreamDecoder::Status::Done ? ParseResult::Done
                                                                : ParseResult::NeedMore;
}

json QLLMService::buildStreamResponse(const StreamStatePtr &state)
{
    if (!state->responsesRoute.isEmpty())
        return state->responsesCompletion;
    if (state->anthropic) {
        return state->anthropic->response();
    }
    json message;
    message["role"] = "assistant";

    if (!state->content.isEmpty()) {
        message["content"] = state->content.toStdString();
    } else if (!state->toolCalls.isEmpty()) {
        /* Tool-call-only messages: content must be null, not missing. Some
         * endpoints reject the message when the key is absent entirely. */
        message["content"] = nullptr;
    } else {
        /* No content, no tool calls: use empty string instead of null.
         * Some endpoints reject null content on non-tool-call messages. */
        message["content"] = "";
    }

    /* Replay reasoning under the field the server streamed it in. DeepSeek
     * requires reasoning_content on every assistant message in thinking
     * mode, so an empty one is kept when effort was requested. */
    if (!state->reasoning.isEmpty()) {
        const std::string field = state->reasoningField.isEmpty()
                                      ? std::string("reasoning_content")
                                      : state->reasoningField.toStdString();
        message[field]          = state->reasoning.toStdString();
    } else if (state->reasoningMode) {
        message["reasoning_content"] = "";
    }

    if (!state->toolCalls.isEmpty()) {
        json toolCallsArray = json::array();
        for (auto iter = state->toolCalls.constBegin(); iter != state->toolCalls.constEnd();
             ++iter) {
            toolCallsArray.push_back(iter.value());
        }
        message["tool_calls"] = toolCallsArray;
    }

    json choice = {{"message", message}};
    if (!state->finishReason.isEmpty()) {
        choice["finish_reason"] = state->finishReason.toStdString();
    }

    json response = {{"choices", json::array({choice})}};
    if (state->usage.is_object() && !state->usage.empty()) {
        response["usage"] = state->usage;
    }
    return response;
}

bool QLLMService::extractAssistantMessage(
    const json               &response,
    json                     *message,
    QString                  *errorMessage,
    const QLLMResponseLimits &limits,
    QLLMStreamFailure        *failure)
{
    if (failure)
        *failure = QLLMStreamFailure::Other;
    const auto fail = [errorMessage](const QString &error) {
        if (errorMessage != nullptr) {
            *errorMessage = error;
        }
        return false;
    };
    if (!response.is_object()) {
        return fail(QStringLiteral("Invalid response from LLM"));
    }

    const auto providerError = response.find("error");
    if (providerError != response.end() && !providerError->is_null()) {
        if (providerError->is_string() && !providerError->get<std::string>().empty()) {
            return fail(QString::fromStdString(providerError->get<std::string>()));
        }
        if (providerError->is_object()) {
            const auto detail = providerError->find("message");
            if (detail != providerError->end() && detail->is_string()
                && !detail->get<std::string>().empty()) {
                return fail(QString::fromStdString(detail->get<std::string>()));
            }
        }
        return fail(QStringLiteral("LLM provider returned an error"));
    }

    const auto choices = response.find("choices");
    if (choices == response.end() || !choices->is_array() || choices->empty()
        || !choices->front().is_object()) {
        return fail(QStringLiteral("Invalid response from LLM"));
    }
    if (const auto error = finishReasonError(choices->front(), failure); !error.isEmpty())
        return fail(error);
    const auto assistant = choices->front().find("message");
    if (assistant == choices->front().end() || !assistant->is_object()) {
        return fail(QStringLiteral("Invalid response from LLM"));
    }

    const auto content = assistant->find("content");
    if (content != assistant->end() && !content->is_null() && !content->is_string()) {
        return fail(QStringLiteral("Invalid response from LLM"));
    }
    const auto role = assistant->find("role");
    if (role != assistant->end() && !role->is_null() && *role != "assistant")
        return fail(QStringLiteral("Invalid response from LLM"));

    bool       hasToolCalls = false;
    const auto toolCalls    = assistant->find("tool_calls");
    if (toolCalls != assistant->end() && !toolCalls->is_null()) {
        if (!toolCalls->is_array()) {
            return fail(QStringLiteral("Invalid tool call from LLM"));
        }
        if (toolCalls->size() > static_cast<std::size_t>(limits.maxToolCalls)) {
            return fail(QStringLiteral("LLM tool call count limit exceeded"));
        }
        QSet<QString> ids;
        for (const auto &call : *toolCalls) {
            if (!call.is_object()) {
                return fail(QStringLiteral("Invalid tool call from LLM"));
            }
            const auto id       = call.find("id");
            const auto type     = call.find("type");
            const auto function = call.find("function");
            if (id == call.end() || !id->is_string() || type == call.end() || !type->is_string()
                || type->get<std::string>() != "function" || function == call.end()
                || !function->is_object()) {
                return fail(QStringLiteral("Invalid tool call from LLM"));
            }
            const QString callId = QString::fromStdString(id->get<std::string>());
            if (callId.trimmed().isEmpty() || ids.contains(callId)) {
                return fail(QStringLiteral("Invalid tool call from LLM"));
            }
            ids.insert(callId);
            const auto name      = function->find("name");
            const auto arguments = function->find("arguments");
            if (name == function->end() || !name->is_string()
                || QString::fromStdString(name->get<std::string>()).trimmed().isEmpty()
                || arguments == function->end() || !arguments->is_string()) {
                return fail(QStringLiteral("Invalid tool call from LLM"));
            }
            const auto &argumentText = arguments->get_ref<const std::string &>();
            if (argumentText.size() > static_cast<std::size_t>(limits.maxArgumentBytes)
                || !qllmJsonDepthAllowed(argumentText, limits.maxJsonDepth)) {
                return fail(QStringLiteral("LLM tool argument limit exceeded"));
            }
            const auto parsed = json::parse(argumentText, nullptr, false);
            if (!parsed.is_object()) {
                if (failure && parsed.is_discarded())
                    *failure = QLLMStreamFailure::IncompleteToolCall;
                return fail(QStringLiteral("Invalid tool arguments from LLM"));
            }
            hasToolCalls = true;
        }
    }
    if (!hasToolCalls && (content == assistant->end() || content->is_null())) {
        return fail(QStringLiteral("Invalid response from LLM"));
    }
    if (message != nullptr) {
        *message = *assistant;
    }
    if (errorMessage != nullptr) {
        errorMessage->clear();
    }
    return true;
}

json QLLMService::sendChatCompletion(const json &messages, const json &tools, double temperature)
{
    return sendChatCompletion(messages, tools, temperature, {});
}

json QLLMService::sendChatCompletion(
    const json                   &messages,
    const json                   &tools,
    double                        temperature,
    std::stop_token               stopToken,
    const std::optional<QString> &reasoningEffort)
{
    if (stopToken.stop_requested()) {
        return {{"error", "Request cancelled"}};
    }
    if (!hasEndpoint()) {
        return {{"error", active ? "Invalid LLM response limits" : "No LLM endpoint configured"}};
    }

    return sendChatCompletionTo(*active, messages, tools, temperature, stopToken, reasoningEffort);
}

json QLLMService::sendChatCompletionTo(
    LLMModelConfig                endpoint,
    const json                   &messages,
    const json                   &tools,
    double                        temperature,
    std::stop_token               stopToken,
    const std::optional<QString> &reasoningEffort)
{
    if (!endpoint.responseLimits.valid())
        return {{"error", "Invalid LLM response limits"}};

    if (stopToken.stop_requested()) {
        return {{"error", "Request cancelled"}};
    }
    const QPointer<QLLMService> owner(this);

    QNetworkRequest request = prepareRequest(endpoint);

    const bool anthropic = endpoint.api == LLMApi::AnthropicMessages;
    const json payload
        = buildChatRequest(endpoint, messages, tools, temperature, reasoningEffort, false);
    if (payload.contains("error"))
        return payload;

    const auto observation = diagnostics_.begin(QLLMDiagnostics::Kind::Chat, endpoint.url, payload);
    auto       failed      = qScopeGuard([&] {
        if (observation)
            observation->finish(QLLMDiagnostics::Outcome::Failed);
    });
    if (networkManager.isNull()) {
        return {{"error", "Network manager destroyed"}};
    }
    if (observation)
        observation->posted();
    QNetworkReply *networkReply = postRequest(endpoint, request, payload);
    observeReply(networkReply, observation);
    const NetworkWaitResult wait
        = waitForNetworkReply(networkReply, endpoint.timeout, stopToken, endpoint.responseLimits);
    QPointer<QNetworkReply> reply = wait.reply;

    if (wait.cancelled || stopToken.stop_requested()) {
        if (observation)
            observation->finish(QLLMDiagnostics::Outcome::Cancelled);
        drainNetworkReply(reply.data());
        return {{"error", "Request cancelled"}};
    }

    if (owner.isNull()) {
        if (observation)
            observation->finish(QLLMDiagnostics::Outcome::Destroyed);
        return {{"error", "LLM service destroyed"}};
    }
    if (owner->networkManager.isNull()) {
        return {{"error", "Network manager destroyed"}};
    }
    if (reply.isNull()) {
        QSocConsole::warn() << "Endpoint" << endpoint.name << "failed: Network reply destroyed";
        return {{"error", "Network reply destroyed"}};
    }

    if (!wait.response->error.isEmpty()) {
        reply->deleteLater();
        return {{"error", wait.response->error.toStdString()}};
    }

    if (reply->error() != QNetworkReply::NoError) {
        /* Only the wait timer aborts a reply that was not cancelled. */
        if (observation && reply->error() == QNetworkReply::OperationCanceledError)
            observation->finish(QLLMDiagnostics::Outcome::TimedOut);
        const QString error = formatHttpTransportError(reply, wait.response->data, endpoint.timeout);
        QSocConsole::warn() << "Endpoint" << endpoint.name << "failed:" << error;
        reply->deleteLater();
        if (stopToken.stop_requested()) {
            if (observation)
                observation->finish(QLLMDiagnostics::Outcome::Cancelled);
            return {{"error", "Request cancelled"}};
        }
        return {{"error", error.toStdString()}};
    }

    const QByteArray responseData = wait.response->data;
    reply->deleteLater();
    if (!qllmJsonDepthAllowed(
            std::string_view(responseData.constData(), responseData.size()),
            endpoint.responseLimits.maxJsonDepth)) {
        return {{"error", "LLM response JSON depth limit exceeded"}};
    }

    try {
        json       response = json::parse(responseData.toStdString());
        const auto usage    = response.find("usage");
        if (observation && usage != response.end())
            observation->usage(*usage, anthropic);
        json originalUsage;
        if ((anthropic || endpoint.api == LLMApi::OpenAIResponses) && usage != response.end())
            originalUsage = *usage;
        if (anthropic)
            response = QLLMAnthropic::toChatResponse(response);
        else if (endpoint.api == LLMApi::OpenAIResponses)
            response = QLLMResponses::toChatResponse(response, QLLMResponses::replayRoute(endpoint));
        QString           validationError;
        QLLMStreamFailure failure;
        if (!extractAssistantMessage(
                response, nullptr, &validationError, endpoint.responseLimits, &failure)) {
            QSocConsole::warn() << "Endpoint" << endpoint.name
                                << "returned an invalid chat response";
            if (stopToken.stop_requested()) {
                if (observation)
                    observation->finish(QLLMDiagnostics::Outcome::Cancelled);
                return {{"error", "Request cancelled"}};
            }
            json       error          = {{"error", validationError.toStdString()}};
            const bool hitOutputLimit = failure == QLLMStreamFailure::OutputLimit
                                        || (endpoint.api == LLMApi::OpenAIResponses
                                            && response.value("incomplete_reply", false));
            if (hitOutputLimit || failure == QLLMStreamFailure::IncompleteToolCall) {
                error["incomplete_reply"] = true;
            }
            if (hitOutputLimit) {
                error["output_limit"] = true;
            }
            const json::json_pointer finish("/choices/0/finish_reason");
            if (response.contains(finish) && response.at(finish).is_string())
                error["finish_reason"] = response.at(finish);
            if (originalUsage.is_object())
                error["usage"] = std::move(originalUsage);
            else if (response.contains("usage") && response.at("usage").is_object())
                error["usage"] = std::move(response["usage"]);
            return error;
        }
        if (stopToken.stop_requested()) {
            if (observation)
                observation->finish(QLLMDiagnostics::Outcome::Cancelled);
            return {{"error", "Request cancelled"}};
        }
        if (observation)
            observation->finish(QLLMDiagnostics::Outcome::Completed);
        return response;
    } catch (const json::exception &e) {
        QSocConsole::warn() << "JSON parse error:" << e.what();
        if (stopToken.stop_requested()) {
            if (observation)
                observation->finish(QLLMDiagnostics::Outcome::Cancelled);
            return {{"error", "Request cancelled"}};
        }
        return {{"error", e.what()}};
    }
}

#include "moc_qllmservice.cpp"
