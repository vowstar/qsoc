// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2025 Huang Rui <vowstar@gmail.com>

#ifndef QLLMSERVICE_H
#define QLLMSERVICE_H

#include "common/qsocproxy.h"

#include "common/qllmdiagnostics.h"
#include "common/qllmresponselimits.h"
#include "common/qsocconfig.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <stop_token>
#include <QByteArray>
#include <QMap>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QStringList>
#include <QUrl>

using json = nlohmann::json;

enum class QLLMStreamFailure : std::uint8_t {
    Other,
    Transient,
    RateLimited,
    Billing,
    ThinkingLoop,
    EmptyResponse,
    OutputLimit,
    IncompleteToolCall
};

struct QLLMStreamError
{
    QLLMStreamFailure kind         = QLLMStreamFailure::Other;
    qint64            retryAfterMs = -1;
    json              usage        = nullptr;
    bool              outputLimit  = false;

    bool incompleteReply() const
    {
        return kind == QLLMStreamFailure::OutputLimit
               || kind == QLLMStreamFailure::IncompleteToolCall;
    }

    bool hitOutputLimit() const { return outputLimit || kind == QLLMStreamFailure::OutputLimit; }
};

/**
 * @brief Wire API of a model entry, chosen by its `api` key.
 */
enum class LLMApi : std::uint8_t {
    OpenAIChat,        /* "openai-chat": Chat Completions, the default */
    AnthropicMessages, /* "anthropic-messages": Messages */
    OpenAIResponses    /* "openai-responses": Responses */
};

/**
 * @brief Read an `api` value.
 * @param name Config spelling.
 * @return The API, or nothing for an unknown spelling.
 */
std::optional<LLMApi> llmApiFromName(const QString &name);

/** @brief Config spelling of an API. */
QString llmApiName(LLMApi api);

/**
 * @brief One entry of llm.models: where requests go and how the model behaves
 */
struct LLMModelConfig
{
    QString id;    /* Config key; the handle users select */
    QString name;  /* Display name (defaults to id) */
    QString model; /* Name sent on the wire (defaults to id) */
    QString url;   /* Endpoint URL of the selected API */
    QString proxy; /* Empty / system inherits the global proxy; none connects directly. */
    LLMApi  api = LLMApi::OpenAIChat;
    QString key; /* API key (empty = no auth) */
    /* Auth header name. Empty or "Authorization" sends "Bearer <key>";
     * any other value sends the bare key under that header name. */
    QString            authHeader;
    int                timeout         = 120000; /* Request timeout ms */
    int                contextTokens   = 128000; /* Context window size */
    int                maxOutputTokens = 0;      /* Max output tokens (0 = API default) */
    QLLMResponseLimits responseLimits;
    QString            effort;            /* Default effort; empty omits the parameter */
    QStringList        effortLevels;      /* Empty keeps legacy, unrestricted requests */
    bool               effortSet = false; /* The entry names an effort, even an empty one */
    bool               reasoning = true;  /* False: the model cannot reason, effort is never sent */
    bool               rawReasoning = false; /* Chat endpoint exposes raw reasoning deltas. */
    /* Sent as chat_template_kwargs on openai-chat requests when not empty. */
    nlohmann::json chatTemplateKwargs = nlohmann::json::object();
    /* Prompt token counter: auto, o200k, bytes, or a count endpoint URL */
    QString tokenizer = QStringLiteral("auto");

    /* Multimodal capability flags. Default text-only so a misconfigured
     * model never receives an image content block it cannot parse: the
     * silent-drop failure mode (DeepSeek-chat, Qwen text-only) is
     * indistinguishable from a model that simply ignored the image, and
     * masking it as success would burn the user's token budget for no
     * answer. Opt-in only. */
    bool acceptsImage      = false;
    int  imageMaxTokens    = 5000; /* Hard reject when client estimate exceeds this */
    int  imageMaxDimension = 1568; /* Resize short edge to this before encoding */
    int  imageMaxBytes     = 0;    /* On-wire byte cap. 0 = no byte limit. */
    /* Provider hint for the token-cost formula; the request payload
     * still uses the OpenAI-compatible image_url shape regardless. */
    QString imageProviderHint;

    static QString normalizeEffort(const QString &value);
    QStringList    availableEffortLevels() const;
    QString        effortError(const QString &value) const;
};

/**
 * @brief The LLMResponse struct
 * @details This struct holds the result of an LLM request
 */
struct LLMResponse
{
    bool    success;      /* Whether the request was successful */
    QString content;      /* Text content returned by the LLM */
    json    jsonData;     /* Parsed JSON response if available */
    QString errorMessage; /* Error message if the request failed */
};

/**
 * @brief The QLLMService class provides a unified interface for LLM API services
 * @details Callers speak the OpenAI Chat Completions format. The selected protocol handles
 *          request and response conversion at the network boundary.
 */
class QLLMService : public QObject
{
    Q_OBJECT

public:
    /**
     * @brief Constructor for QLLMService
     * @param parent Parent object
     * @param config Configuration manager, can be nullptr
     */
    explicit QLLMService(QObject *parent = nullptr, QSocConfig *config = nullptr);

    /**
     * @brief Destructor for QLLMService
     * @details Aborts any in-flight stream and best-effort wipes
     *          API-key buffers (detach + zero + clear) before they
     *          leave process memory. Buffers are only ours: the
     *          source QSocConfig still holds its own copies.
     */
    ~QLLMService() override;

    /**
     * @brief Build an independent copy of this service.
     * @details Returns a fresh QLLMService rooted at @p parent that
     *          shares the same `QSocConfig` (re-parses endpoints +
     *          model registry from it) and is positioned on the
     *          same `currentModelId` as `this`. Streaming state is
     *          NOT carried over: each clone has its own QNAM and
     *          streaming request state, so two clones can stream
     *          concurrently without trampling each other's
     *          single-flight invariant.
     */
    QLLMService *clone(QObject *parent = nullptr) const;

    /**
     * @brief Parse one llm.models entry
     * @param id The entry's key
     * @param node The entry's mapping
     * @return The entry, or nothing when it is unusable (a warning is printed)
     */
    static std::optional<LLMModelConfig> parseModelEntry(const QString &id, const YAML::Node &node);
    static QMap<QString, LLMModelConfig> parseModels(const YAML::Node &models, QStringList &warnings);
    const QStringList &modelWarnings() const { return modelWarnings_; }

    json requestDiagnostics() const;
    void setDiagnosticsEnabled(bool enabled);

    /**
     * @brief Send a cancellable chat completion request
     * @param messages Conversation history
     * @param tools Tool definitions
     * @param temperature Temperature parameter (0.0-1.0)
     * @param stopToken Cancellation scoped to the calling operation
     * @return Validated response, or an error object
     */
    json sendChatCompletion(
        const json                   &messages,
        const json                   &tools,
        double                        temperature,
        std::stop_token               stopToken,
        const std::optional<QString> &reasoningEffort = std::nullopt);

    /** @brief Send with a captured endpoint without changing the selected model. */
    json sendChatCompletionTo(
        LLMModelConfig                endpoint,
        const json                   &messages,
        const json                   &tools,
        double                        temperature,
        std::stop_token               stopToken,
        const std::optional<QString> &reasoningEffort);

    /**
     * @brief Count endpoint of a model entry, empty when it has none.
     * @details A tokenizer URL, or `url` + `/count_tokens` for `auto` on the
     *          Messages API, or `url` + `/input_tokens` for Responses.
     */
    static QString countUrl(const LLMModelConfig &endpoint);

    /**
     * @brief Count the prompt tokens of a request at the entry's count endpoint.
     * @details Sends the vLLM /tokenize chat body, or the Messages
     *          count_tokens body on the Messages API. The API key goes only
     *          to a URL with the same scheme, host and port as the chat URL.
     * @return Token count, or nullopt with @p error set
     */
    std::optional<qint64> countTokens(
        const LLMModelConfig &endpoint,
        const json           &messages,
        const json           &tools,
        const QString        &effort,
        std::stop_token       stopToken,
        QString              *error);

    /** @brief Whether two URLs share scheme, host and port. */
    static bool sameOrigin(const QUrl &left, const QUrl &right);

public slots:
    /* Configuration */

    /**
     * @brief Set the configuration manager
     * @param config Configuration manager, can be nullptr
     */
    void setConfig(QSocConfig *config);

    /**
     * @brief Get the configuration manager
     * @return Pointer to the current configuration manager
     */
    QSocConfig *getConfig();

    /* Endpoint management */

    /**
     * @brief Use a model entry directly, bypassing the registry
     * @param model The entry every request goes to
     */
    void setModel(const LLMModelConfig &model);

    /**
     * @brief Drop the active model; requests fail until one is set again
     */
    void clearModel();

    /**
     * @brief Check if an endpoint is configured
     * @return True if an endpoint is available
     */
    bool hasEndpoint() const;

    /* Model registry */

    /**
     * @brief Get list of available model IDs from config
     * @return List of model IDs
     */
    QStringList availableModels() const;

    /**
     * @brief Get configuration for a specific model
     * @param modelId Model ID
     * @return Model config (empty id if not found)
     */
    LLMModelConfig getModelConfig(const QString &modelId) const;

    /**
     * @brief Get the currently active model ID
     * @return Current model ID
     */
    QString getCurrentModelId() const;

    /**
     * @brief Get the full config of the currently active model.
     * @details Includes direct setModel overrides. Empty when no model is active.
     */
    LLMModelConfig getCurrentModelConfig() const;

    /**
     * @brief Whether the currently active model accepts image inputs.
     * @details Reads the modalities.image flag from the model registry.
     *          False for any model whose config did not opt in. Tools
     *          (web_fetch, file_attach, ...) consult this before
     *          inlining base64 image data so a text-only model never
     *          receives a content block it would silently drop.
     */
    bool currentSupportsImage() const;

    /** @brief Key of the `llm.models` entry that describes images, empty when unset. */
    QString visionModel() const { return visionModelId; }

    /**
     * @brief Switch to a different model, updating the active endpoint
     * @param modelId Model ID from the models registry
     * @return True if model found and switched, false otherwise
     */
    bool setCurrentModel(const QString &modelId);

    /* LLM request methods */

    /**
     * @brief Send a synchronous request to an LLM
     * @param prompt User prompt content
     * @param systemPrompt System prompt to guide AI role and behavior
     * @param temperature Temperature parameter (0.0-1.0)
     * @param jsonMode Whether to request JSON format output from the LLM
     * @return LLM response result
     */
    LLMResponse sendRequest(
        const QString &prompt,
        const QString &systemPrompt
        = "You are a helpful assistant that provides accurate and informative responses.",
        double temperature = 0.2,
        bool   jsonMode    = false);

    /**
     * @brief Send an asynchronous request to an LLM
     * @param prompt User prompt content
     * @param callback Callback function to handle the response
     * @param systemPrompt System prompt to guide AI role and behavior
     * @param temperature Temperature parameter (0.0-1.0)
     * @param jsonMode Whether to request JSON format output from the LLM
     */
    void sendRequestAsync(
        const QString                            &prompt,
        const std::function<void(LLMResponse &)> &callback,
        const QString                            &systemPrompt
        = "You are a helpful assistant that provides accurate and informative responses.",
        double                        temperature     = 0.2,
        bool                          jsonMode        = false,
        const std::optional<QString> &reasoningEffort = std::nullopt);

    /* Utility methods */

    /**
     * @brief Extract key-value pairs from a JSON response
     * @param response LLM response
     * @return Extracted key-value mapping
     */
    static QMap<QString, QString> extractMappingsFromResponse(const LLMResponse &response);

    /**
     * @brief Validate and extract one assistant message from a chat response.
     * @param response Provider response envelope.
     * @param message Receives the validated message when non-null.
     * @param errorMessage Receives a stable, user-facing failure reason when non-null.
     * @param limits Response size and depth bounds.
     * @param failure Receives the failure kind for a rejected reply.
     * @return True only when the envelope and every tool call are valid.
     */
    static bool extractAssistantMessage(
        const json               &response,
        json                     *message,
        QString                  *errorMessage = nullptr,
        const QLLMResponseLimits &limits       = {},
        QLLMStreamFailure        *failure      = nullptr);

    /**
     * @brief Send chat completion with tool definitions (Agent mode)
     * @details Sends a request using the OpenAI Chat Completions format with
     *          tool/function calling support. Returns the full JSON response
     *          which may contain tool_calls that need to be processed.
     * @param messages Conversation history in OpenAI format
     * @param tools Tool definitions in OpenAI format (optional)
     * @param temperature Temperature parameter (0.0-1.0)
     * @return Validated response, or an error object after all endpoints fail
     */
    json sendChatCompletion(
        const json &messages, const json &tools = json::array(), double temperature = 0.2);

    /**
     * @brief Send streaming chat completion with tool definitions (Agent mode)
     * @details Sends a request using SSE streaming. Emits signals for each chunk.
     *          Connect to streamChunk, streamToolCall, streamComplete, streamError signals.
     * @param messages Conversation history in OpenAI format
     * @param tools Tool definitions in OpenAI format (optional)
     * @param temperature Temperature parameter (0.0-1.0)
     */
    void sendChatCompletionStream(
        const json                   &messages,
        const json                   &tools           = json::array(),
        double                        temperature     = 0.2,
        const std::optional<QString> &reasoningEffort = std::nullopt);

    /**
     * @brief Abort the current streaming request
     * @details Disconnects signals, aborts the HTTP reply, and emits streamError
     */
    void abortStream();

signals:
    void modelConfigurationChanged();
    /**
     * @brief Signal emitted when a text chunk is received during streaming
     * @param chunk The text content chunk
     */
    void streamChunk(const QString &chunk);

    /**
     * @brief Signal emitted when a tool call is detected during streaming
     * @param id Tool call ID
     * @param name Function name
     * @param arguments JSON arguments (may be partial during streaming)
     */
    void streamToolCall(const QString &id, const QString &name, const QString &arguments);

    /**
     * @brief Signal emitted when streaming is complete
     * @param response The complete response JSON
     */
    void streamComplete(const json &response);

    /**
     * @brief Signal emitted when a reasoning chunk is received during streaming
     * @param chunk The reasoning content chunk
     */
    void streamReasoningChunk(const QString &chunk);

    /**
     * @brief Signal emitted when an error occurs during streaming
     * @param error Error message
     */
    void streamError(const QString &error, QLLMStreamError details = {});

private:
    enum class StreamOutcome : std::uint8_t {
        Active,
        Completed,
        Failed,
        TimedOut,
        Aborted,
        Superseded,
        OwnerDestroyed
    };

    enum class ParseResult : std::uint8_t {
        NeedMore,
        Done,
        ProviderError,
        TransportError,
        Malformed,
        Stopped
    };

    struct StreamState;
    using StreamStatePtr = std::shared_ptr<StreamState>;

    QPointer<QSocProxy::NetworkAccessManager> networkManager;
    QSocConfig                               *config = nullptr;
    std::optional<LLMModelConfig>             active;
    QMap<QString, LLMModelConfig>             modelConfigs;
    QStringList                               modelWarnings_;
    QString                                   defaultModelId;
    QString                                   visionModelId;
    QString                                   currentModelId;

    /**
     * @brief Load configuration settings from config
     */
    void loadConfigSettings();

    /**
     * @brief Set up network proxy based on configuration settings
     */
    void setupNetworkProxy();

    /**
     * @brief Prepare network request for an endpoint
     * @param endpoint Endpoint to prepare request for
     * @return Configured network request
     */
    QNetworkRequest prepareRequest(const LLMModelConfig &endpoint) const;

    QNetworkReply *postRequest(
        const LLMModelConfig &endpoint, const QNetworkRequest &request, const json &payload);

    /**
     * @brief Build the request payload for one prompt
     * @param prompt User prompt content
     * @param systemPrompt System prompt content
     * @param temperature Temperature parameter
     * @param jsonMode Whether to request JSON format output
     * @param endpoint Model entry the payload is for
     * @return JSON payload for the request
     */
    static json buildRequestPayload(
        const QString                &prompt,
        const QString                &systemPrompt,
        double                        temperature,
        bool                          jsonMode,
        const LLMModelConfig         &endpoint,
        const std::optional<QString> &reasoningEffort = std::nullopt);

    /**
     * @brief Parse the API response
     * @param reply Network response
     * @param api Wire API the reply is in
     * @return Parsed LLM response struct
     */
    static LLMResponse parseResponse(
        QNetworkReply                     *reply,
        LLMApi                             api,
        const QString                     &replayRoute,
        const QByteArray                  &body,
        const QLLMResponseLimits          &limits,
        const QString                     &limitError,
        const QLLMDiagnostics::RequestPtr &observation = {});

    /**
     * @brief Send request to a specific endpoint
     * @param endpoint Endpoint to use
     * @param prompt User prompt
     * @param systemPrompt System prompt
     * @param temperature Temperature
     * @param jsonMode JSON mode flag
     * @return Response from the endpoint
     */
    LLMResponse sendRequestToEndpoint(
        const LLMModelConfig &endpoint,
        const QString        &prompt,
        const QString        &systemPrompt,
        double                temperature,
        bool                  jsonMode);

    bool        claimTerminal(const StreamStatePtr &state, StreamOutcome outcome);
    static bool isStreamActive(const QPointer<QLLMService> &owner, const StreamStatePtr &state);
    static bool readStreamReply(const QPointer<QLLMService> &owner, const StreamStatePtr &state);

    static void scheduleStreamConsumption(
        const QPointer<QLLMService> &owner, const StreamStatePtr &state);
    static void consumeStream(const QPointer<QLLMService> &owner, const StreamStatePtr &state);
    static void failStream(
        const QPointer<QLLMService> &owner, const StreamStatePtr &state, const QString &error);
    static void stopStreamReply(const QPointer<QLLMService> &owner, const StreamStatePtr &state);
    static void drainStreamReply(const QPointer<QLLMService> &owner, const StreamStatePtr &state);
    static ParseResult processStreamBuffer(
        const QPointer<QLLMService> &owner, const StreamStatePtr &state);
    static ParseResult parseStreamLine(
        const QPointer<QLLMService> &owner, const StreamStatePtr &state, const QByteArray &line);
    static ParseResult parseResponsesEvent(
        const QPointer<QLLMService> &owner, const StreamStatePtr &state, const json &event);
    static ParseResult parseAnthropicEvent(
        const QPointer<QLLMService> &owner, const StreamStatePtr &state, const json &event);
    static bool detectReasoningLoop(const StreamStatePtr &state, const QString &delta);
    static json buildStreamResponse(const StreamStatePtr &state);

    QLLMDiagnostics diagnostics_;
    StreamStatePtr  currentStream;
    quint64         streamGeneration = 0;
};

#endif // QLLMSERVICE_H
