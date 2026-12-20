// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

#include "agent/qsocagent.h"
#include "agent/qsocagentdefinitionregistry.h"
#include "agent/qsocagentmailbox.h"
#include "agent/qsocgoal.h"
#include "agent/qsochookmanager.h"
#include "agent/qsocmemorydream.h"
#include "agent/qsocmemoryextractor.h"
#include "agent/qsocmemorymanager.h"
#include "agent/qsocsubagenttasksource.h"
#include "agent/qsoctaskeventqueue.h"
#include "agent/qsoctool.h"
#include "agent/tool/qsoctoolagent.h"
#include "agent/tool/qsoctooloutputread.h"
#include "agent/tool/qsoctoolshell.h"
#include "common/qllmservice.h"
#include "common/qlongtaskmonitor.h"
#include "common/qsocboundedcapture.h"
#include "common/qsocimageattach.h"
#include "common/qsocmessageauthority.h"
#include "qsoc_test.h"

#include <nlohmann/json.hpp>

#include <QBuffer>
#include <QElapsedTimer>
#include <QFile>
#include <QHash>
#include <QHostAddress>
#include <QImage>
#include <QJsonDocument>
#include <QJsonObject>
#include <QQueue>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTimer>
#include <QtTest>

#include <algorithm>
#include <functional>
#include <limits>
#include <set>
#include <utility>

using json = nlohmann::json;

namespace {

struct MockResponse
{
    int        statusCode = 200;
    QByteArray contentType;
    QByteArray body;
    bool       holdOpen   = false;
    QByteArray retryAfter = {};
};

json buildToolCalls(const QStringList &names)
{
    json calls = json::array();
    for (qsizetype index = 0; index < names.size(); ++index) {
        calls.push_back(
            {{"index", index},
             {"id", QStringLiteral("call_%1").arg(index).toStdString()},
             {"type", "function"},
             {"function", {{"name", names.at(index).toStdString()}, {"arguments", "{}"}}}});
    }
    return calls;
}

class MockServer final : public QObject
{
public:
    explicit MockServer(QObject *parent = nullptr)
        : QObject(parent)
    {
        connect(&server_, &QTcpServer::newConnection, this, [this]() {
            while (server_.hasPendingConnections()) {
                QTcpSocket *socket = server_.nextPendingConnection();
                buffers_.insert(socket, {});
                connect(socket, &QTcpSocket::readyRead, this, [this, socket]() {
                    consumeRequest(socket);
                });
                connect(socket, &QTcpSocket::disconnected, this, [this, socket]() {
                    buffers_.remove(socket);
                    socket->deleteLater();
                });
            }
        });
    }

    bool listen() { return server_.listen(QHostAddress::LocalHost); }

    QUrl url() const
    {
        QUrl result;
        result.setScheme(QStringLiteral("http"));
        result.setHost(server_.serverAddress().toString());
        result.setPort(server_.serverPort());
        result.setPath(QStringLiteral("/chat/completions"));
        return result;
    }

    void enqueueError(
        int               statusCode,
        const QString    &message    = QStringLiteral("temporarily unavailable"),
        const QByteArray &retryAfter = {})
    {
        const json body = {{"error", {{"message", message.toStdString()}}}};
        responses_.enqueue(
            {statusCode,
             QByteArrayLiteral("application/json"),
             QByteArray::fromStdString(body.dump()),
             false,
             retryAfter});
    }

    void enqueueDeltas(
        const QList<json> &deltas,
        const QString     &finish       = {},
        bool               done         = false,
        const QString     &secondFinish = {})
    {
        QByteArray body;
        const auto append = [&body](const json &choice) {
            const json event = {{"choices", json::array({choice})}};
            body += "data: " + QByteArray::fromStdString(event.dump()) + "\n\n";
        };
        for (const auto &delta : deltas)
            append({{"delta", delta}});
        if (!finish.isEmpty())
            append({{"delta", json::object()}, {"finish_reason", finish.toStdString()}});
        if (!secondFinish.isEmpty())
            append({{"delta", json::object()}, {"finish_reason", secondFinish.toStdString()}});
        if (done)
            body += "data: [DONE]\n\n";
        responses_.enqueue({200, QByteArrayLiteral("text/event-stream"), std::move(body)});
    }

    void enqueueStream(
        const QString &content, const json &usage = json::object(), const char *finish = "stop")
    {
        const json contentChunk = {
            {"choices", json::array({{{"delta", {{"content", content.toStdString()}}}}})}};
        const json finishChunk = {
            {"choices", json::array({{{"delta", json::object()}, {"finish_reason", finish}}})}};
        QByteArray body = QByteArrayLiteral("data: ")
                          + QByteArray::fromStdString(contentChunk.dump())
                          + QByteArrayLiteral("\n\ndata: ")
                          + QByteArray::fromStdString(finishChunk.dump())
                          + QByteArrayLiteral("\n\ndata: [DONE]\n\n");
        if (!usage.empty()) {
            const json usageChunk = {{"choices", json::array()}, {"usage", usage}};
            body.replace(
                QByteArrayLiteral("data: [DONE]"),
                QByteArrayLiteral("data: ") + QByteArray::fromStdString(usageChunk.dump())
                    + QByteArrayLiteral("\n\ndata: [DONE]"));
        }
        responses_.enqueue({200, QByteArrayLiteral("text/event-stream"), std::move(body)});
    }

    void enqueueCompletion(
        const QString &content, const json &usage = json::object(), const char *finish = nullptr)
    {
        json response = {
            {"choices",
             json::array(
                 {{{"message", {{"role", "assistant"}, {"content", content.toStdString()}}}}})},
        };
        if (finish)
            response["choices"][0]["finish_reason"] = finish;
        if (!usage.empty()) {
            response["usage"] = usage;
        }
        responses_.enqueue(
            {200,
             QByteArrayLiteral("application/json"),
             QByteArray::fromStdString(response.dump())});
    }

    void enqueueToolCall(const QString &name) { enqueueToolCalls({name}); }

    void enqueueToolCalls(const QStringList &names, const json &usage = json::object())
    {
        json chunk = {
            {"choices",
             json::array(
                 {{{"delta", {{"tool_calls", buildToolCalls(names)}}},
                   {"finish_reason", "tool_calls"}}})},
        };
        if (!usage.empty())
            chunk["usage"] = usage;
        QByteArray body = QByteArrayLiteral("data: ") + QByteArray::fromStdString(chunk.dump())
                          + QByteArrayLiteral("\n\ndata: [DONE]\n\n");
        responses_.enqueue({200, QByteArrayLiteral("text/event-stream"), std::move(body)});
    }

    void enqueueToolCompletion(const QStringList &names)
    {
        enqueueRawToolCompletion(buildToolCalls(names));
    }

    void enqueueRawToolCompletion(
        const json &calls, const json &extra = json::object(), const QString &finish = {})
    {
        json response = {
            {"choices",
             json::array(
                 {{{"message",
                    {{"role", "assistant"}, {"content", nullptr}, {"tool_calls", calls}}}}})},
        };
        response["choices"][0]["message"].update(extra);
        if (!finish.isEmpty())
            response["choices"][0]["finish_reason"] = finish.toStdString();
        responses_.enqueue(
            {200,
             QByteArrayLiteral("application/json"),
             QByteArray::fromStdString(response.dump())});
    }

    void enqueueRaw(const QByteArray &contentType, QByteArray body)
    {
        responses_.enqueue({200, contentType, std::move(body)});
    }

    void enqueueHeldRequest() { responses_.enqueue({200, {}, {}, true}); }

    void setRequestObserver(std::function<void(int)> observer)
    {
        requestObserver_ = std::move(observer);
    }

    bool releaseHeldRequest()
    {
        const json response = {
            {"choices",
             json::array({{{"message", {{"role", "assistant"}, {"content", "released"}}}}})}};
        const QByteArray     body = QByteArray::fromStdString(response.dump());
        QPointer<QTcpSocket> held;
        for (const QPointer<QTcpSocket> &socket : std::as_const(heldSockets_)) {
            if (socket.isNull() || socket->state() != QAbstractSocket::ConnectedState) {
                continue;
            }
            held = socket;
            break;
        }
        heldSockets_.clear();
        if (held.isNull()) {
            return false;
        }
        QByteArray headers = QByteArrayLiteral(
            "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: ");
        headers += QByteArray::number(body.size());
        headers += QByteArrayLiteral("\r\nConnection: close\r\n\r\n");
        held->write(headers + body);
        held->flush();
        held->disconnectFromHost();
        return true;
    }

    int requestCount() const { return requestCount_; }

    QByteArray requestBody(int index) const { return requestBodies_.value(index); }

private:
    void consumeRequest(QTcpSocket *socket)
    {
        auto it = buffers_.find(socket);
        if (it == buffers_.end()) {
            return;
        }
        it.value().append(socket->readAll());
        const qsizetype headerEnd = it.value().indexOf("\r\n\r\n");
        if (headerEnd < 0) {
            return;
        }

        qsizetype contentLength = 0;
        for (QByteArray line : it.value().left(headerEnd).split('\n')) {
            line = line.trimmed();
            if (line.toLower().startsWith("content-length:")) {
                contentLength = line.mid(sizeof("content-length:") - 1).trimmed().toLongLong();
            }
        }
        const qsizetype bodyStart = headerEnd + 4;
        if (it.value().size() < bodyStart + contentLength) {
            return;
        }

        requestBodies_.append(it.value().mid(bodyStart, contentLength));
        buffers_.erase(it);
        const int requestIndex = requestCount_++;
        if (requestObserver_) {
            requestObserver_(requestIndex);
        }
        if (responses_.isEmpty()) {
            socket->disconnectFromHost();
            return;
        }

        const MockResponse response = responses_.dequeue();
        if (response.holdOpen) {
            heldSockets_.append(socket);
            return;
        }
        const QByteArray reason = response.statusCode == 200 ? QByteArrayLiteral("OK")
                                                             : QByteArrayLiteral("Test Error");
        QByteArray headers      = QByteArrayLiteral("HTTP/1.1 ")
                                  + QByteArray::number(response.statusCode) + QByteArrayLiteral(" ")
                                  + reason + QByteArrayLiteral("\r\nContent-Type: ")
                                  + response.contentType + QByteArrayLiteral("\r\nContent-Length: ")
                                  + QByteArray::number(response.body.size())
                                  + QByteArrayLiteral("\r\nConnection: close\r\n");
        if (!response.retryAfter.isEmpty())
            headers += "Retry-After: " + response.retryAfter + "\r\n";
        headers += "\r\n";
        socket->write(headers + response.body);
        socket->flush();
        socket->disconnectFromHost();
    }

    QHash<QTcpSocket *, QByteArray> buffers_;
    QQueue<MockResponse>            responses_;
    QList<QByteArray>               requestBodies_;
    QList<QPointer<QTcpSocket>>     heldSockets_;
    QTcpServer                      server_;
    std::function<void(int)>        requestObserver_;
    int                             requestCount_ = 0;
};

QString lastUserMessage(const MockServer &server, int requestIndex)
{
    const json payload = json::parse(server.requestBody(requestIndex).toStdString());
    if (!payload.contains("messages") || !payload["messages"].is_array()) {
        return {};
    }
    for (auto it = payload["messages"].rbegin(); it != payload["messages"].rend(); ++it) {
        if (it->value("role", "") == "user" && it->contains("content")
            && (*it)["content"].is_string()) {
            return QString::fromStdString((*it)["content"].get<std::string>());
        }
    }
    return {};
}

bool requestContainsUserMessage(const MockServer &server, int requestIndex, const QString &content)
{
    const json payload = json::parse(server.requestBody(requestIndex).toStdString());
    if (!payload.contains("messages") || !payload["messages"].is_array()) {
        return false;
    }
    for (const auto &message : payload["messages"]) {
        if (message.value("role", "") == "user" && message.contains("content")
            && message["content"].is_string()
            && message["content"].get<std::string>() == content.toStdString()) {
            return true;
        }
    }
    return false;
}

bool requestAdvertisesTool(const MockServer &server, int requestIndex, const QString &name)
{
    const json payload = json::parse(server.requestBody(requestIndex).toStdString());
    if (!payload.contains("tools") || !payload["tools"].is_array()) {
        return false;
    }
    for (const auto &tool : payload["tools"]) {
        if (tool.contains("function")
            && tool["function"].value("name", std::string()) == name.toStdString()) {
            return true;
        }
    }
    return false;
}

bool toolBatchHasExactlyOneResultPerCall(const json &messages, json::size_type batchStart)
{
    if (!messages.is_array() || batchStart >= messages.size()) {
        return false;
    }
    const json &assistant = messages.at(batchStart);
    if (assistant.value("role", std::string()) != "assistant" || !assistant.contains("tool_calls")
        || !assistant["tool_calls"].is_array()) {
        return false;
    }

    QHash<QString, int> expected;
    for (const json &toolCall : assistant["tool_calls"]) {
        if (!toolCall.contains("id") || !toolCall["id"].is_string()) {
            return false;
        }
        const QString id = QString::fromStdString(toolCall["id"].get<std::string>());
        if (expected.contains(id)) {
            return false;
        }
        expected.insert(id, 1);
    }

    QHash<QString, int> actual;
    for (json::size_type index = batchStart + 1; index < messages.size(); ++index) {
        const json &message = messages.at(index);
        if (message.value("role", std::string()) != "tool") {
            continue;
        }
        if (!message.contains("tool_call_id") || !message["tool_call_id"].is_string()) {
            return false;
        }
        const QString id = QString::fromStdString(message["tool_call_id"].get<std::string>());
        actual[id]++;
    }
    return !expected.isEmpty() && actual == expected;
}

json toolCallResponse(const QString &name)
{
    return {
        {"choices",
         json::array(
             {{{"message",
                {{"role", "assistant"},
                 {"content", nullptr},
                 {"tool_calls",
                  json::array(
                      {{{"id", "call_0"},
                        {"type", "function"},
                        {"function", {{"name", name.toStdString()}, {"arguments", "{}"}}}}})}}}}})},
    };
}

QByteArray readFile(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return {};
    }
    return file.readAll();
}

class AbortCountingTool final : public QSocTool
{
public:
    QString getName() const override { return QStringLiteral("abort_counter"); }
    QString getDescription() const override { return QStringLiteral("Counts abort requests"); }
    json    getParametersSchema() const override { return json::object(); }
    QString execute(const json &) override { return {}; }
    void    abort() override { ++abortCount_; }

    int abortCount() const { return abortCount_; }

private:
    int abortCount_ = 0;
};

class BlockingTool final : public QSocTool
{
public:
    QString getName() const override { return QStringLiteral("blocking_tool"); }
    QString getDescription() const override { return QStringLiteral("Waits for cancellation"); }
    json    getParametersSchema() const override { return {{"type", "object"}}; }

    QString execute(const json &) override
    {
        ++executeCount_;
        QPointer<QSocToolCallContext> context(currentCallContext());
        if (context.isNull()) {
            return QStringLiteral("missing context");
        }

        QEventLoop loop;
        QTimer     timeout;
        timeout.setSingleShot(true);
        QObject::connect(&timeout, &QTimer::timeout, &loop, [&]() {
            timedOut_ = true;
            loop.quit();
        });
        QObject::connect(
            context,
            &QSocToolCallContext::cancellationRequested,
            &loop,
            [&]() {
                cancelled_ = true;
                loop.quit();
            },
            Qt::DirectConnection);
        if (entered_) {
            entered_();
        }
        if (context->isCancellationRequested()) {
            cancelled_ = true;
        } else {
            timeout.start(2000);
            loop.exec();
        }
        return cancelled_ ? QStringLiteral("cancelled") : QStringLiteral("timed out");
    }

    void setEntered(std::function<void()> entered) { entered_ = std::move(entered); }
    int  executeCount() const { return executeCount_; }
    bool cancelled() const { return cancelled_; }
    bool timedOut() const { return timedOut_; }

private:
    std::function<void()> entered_;
    int                   executeCount_ = 0;
    bool                  cancelled_    = false;
    bool                  timedOut_     = false;
};

class SideEffectTool final : public QSocTool
{
public:
    QString getName() const override { return QStringLiteral("side_effect_tool"); }
    QString getDescription() const override { return QStringLiteral("Records one effect"); }
    json    getParametersSchema() const override { return {{"type", "object"}}; }
    QString execute(const json &) override
    {
        ++executeCount_;
        return QStringLiteral("effect recorded");
    }

    int executeCount() const { return executeCount_; }

private:
    int executeCount_ = 0;
};

class LargeResultTool final : public QSocTool
{
public:
    QString name = QStringLiteral("bash");
    QString getName() const override { return name; }
    QString getDescription() const override { return QStringLiteral("Returns generated text"); }
    json    getParametersSchema() const override { return {{"type", "object"}}; }
    QString execute(const json &) override
    {
        ++calls;
        return value;
    }
    QString value = QStringLiteral("α中🙂 generated line\n").repeated(2000)
                    + QSocBoundedCapture::marker(4096)
                    + QStringLiteral("α中🙂 generated line\n").repeated(2000);
    int     calls = 0;
};

class AttachmentTool final : public QSocTool
{
public:
    QString getName() const override { return QStringLiteral("attachment_tool"); }
    QString getDescription() const override { return QStringLiteral("Returns a runtime image"); }
    json    getParametersSchema() const override { return {{"type", "object"}}; }
    QString execute(const json &) override
    {
        QImage image(2, 2, QImage::Format_ARGB32);
        image.fill(qRgba(0x32, 0x58, 0x6d, 0xff));
        QByteArray bytes;
        QBuffer    buffer(&bytes);
        buffer.open(QIODevice::WriteOnly);
        if (!image.save(&buffer, "PNG")) {
            return QStringLiteral("image generation failed");
        }
        const json payload = {
            {"mime", "image/png"},
            {"data", bytes.toBase64().toStdString()},
            {"source_url", "runtime://image"},
            {"width", image.width()},
            {"height", image.height()},
            {"byte_size", bytes.size()},
            {"est_tokens", 1},
            {"resized", false},
        };
        return QStringLiteral("runtime image\n")
               + QString::fromLatin1(QSocImageAttach::attachmentMarkerOpen())
               + QString::fromStdString(payload.dump())
               + QString::fromLatin1(QSocImageAttach::attachmentMarkerClose());
    }
};

class PolicyTool final : public QSocTool
{
public:
    explicit PolicyTool(bool readOnly)
        : readOnly_(readOnly)
    {}

    QString getName() const override { return QStringLiteral("policy_probe"); }
    QString getDescription() const override { return QStringLiteral("Tests registry policy"); }
    json    getParametersSchema() const override { return {{"type", "object"}}; }
    QString execute(const json &) override
    {
        ++executeCount_;
        return QStringLiteral("ok");
    }
    bool isReadOnly() const override { return readOnly_; }
    int  executeCount() const { return executeCount_; }

private:
    bool readOnly_     = false;
    int  executeCount_ = 0;
};

class DefinitionCallbackTool final : public QSocTool
{
public:
    QString getName() const override { return QStringLiteral("definition_probe"); }
    QString getDescription() const override
    {
        ++definitionCount_;
        if (definitionCallback_) {
            definitionCallback_(definitionCount_);
        }
        return QStringLiteral("Observes definition reads");
    }
    json    getParametersSchema() const override { return {{"type", "object"}}; }
    QString execute(const json &) override { return {}; }

    void setDefinitionCallback(std::function<void(int)> callback)
    {
        definitionCallback_ = std::move(callback);
    }
    int definitionCount() const { return definitionCount_; }

private:
    mutable std::function<void(int)> definitionCallback_;
    mutable int                      definitionCount_ = 0;
};

/* Points QSOC_HOME / XDG_CONFIG_HOME at a generated qsoc.yml so
 * QLLMService::clone() has a real QSocConfig to rebuild from. The
 * sub-agent spawn path clones the parent's service for every child. */
class ScopedLlmConfigHome final
{
public:
    explicit ScopedLlmConfigHome(const MockServer &server, int context = 128000, int maxOutput = 0)
        : hadQsocHome_(qEnvironmentVariableIsSet("QSOC_HOME"))
        , hadXdgHome_(qEnvironmentVariableIsSet("XDG_CONFIG_HOME"))
        , oldQsocHome_(qgetenv("QSOC_HOME"))
        , oldXdgHome_(qgetenv("XDG_CONFIG_HOME"))
    {
        if (!dir_.isValid()) {
            return;
        }
        QFile configFile(dir_.filePath(QStringLiteral("qsoc.yml")));
        if (!configFile.open(QIODevice::WriteOnly | QIODevice::Text)) {
            return;
        }
        const QByteArray yaml = QByteArrayLiteral(
                                    "llm:\n"
                                    "  model: test-model\n"
                                    "  models:\n"
                                    "    test-model:\n"
                                    "      url: ")
                                + server.url().toString().toUtf8()
                                + QByteArrayLiteral("\n      timeout: 10000\n      context: ")
                                + QByteArray::number(context)
                                + QByteArrayLiteral("\n      max_output_tokens: ")
                                + QByteArray::number(maxOutput) + QByteArrayLiteral("\n");
        valid_                = configFile.write(yaml) == yaml.size();
        configFile.close();
        qputenv("QSOC_HOME", dir_.path().toUtf8());
        qputenv("XDG_CONFIG_HOME", dir_.path().toUtf8());
    }

    ~ScopedLlmConfigHome()
    {
        if (hadQsocHome_) {
            qputenv("QSOC_HOME", oldQsocHome_);
        } else {
            qunsetenv("QSOC_HOME");
        }
        if (hadXdgHome_) {
            qputenv("XDG_CONFIG_HOME", oldXdgHome_);
        } else {
            qunsetenv("XDG_CONFIG_HOME");
        }
    }

    ScopedLlmConfigHome(const ScopedLlmConfigHome &)            = delete;
    ScopedLlmConfigHome &operator=(const ScopedLlmConfigHome &) = delete;
    ScopedLlmConfigHome(ScopedLlmConfigHome &&)                 = delete;
    ScopedLlmConfigHome &operator=(ScopedLlmConfigHome &&)      = delete;

    bool isValid() const { return valid_; }

private:
    QTemporaryDir dir_;
    bool          hadQsocHome_ = false;
    bool          hadXdgHome_  = false;
    QByteArray    oldQsocHome_;
    QByteArray    oldXdgHome_;
    bool          valid_ = false;
};

void configureService(QLLMService &service, const MockServer &server)
{
    LLMModelConfig endpoint;
    endpoint.name    = QStringLiteral("backoff-test");
    endpoint.url     = server.url().toString();
    endpoint.model   = QStringLiteral("test-model");
    endpoint.timeout = 10000;
    service.setModel(endpoint);
}

QSocAgentConfig testConfig()
{
    QSocAgentConfig config;
    config.verbose             = false;
    config.autoLoadMemory      = false;
    config.memoryRecallEnabled = false;
    config.maxTurns            = 2;
    config.maxRetries          = 1;
    return config;
}

json pruningHistory()
{
    json messages = json::array({{{"role", "user"}, {"content", "start"}}});
    for (int i = 0; i < 4; ++i) {
        const std::string id = "call_" + std::to_string(i);
        messages.push_back(
            {{"role", "assistant"},
             {"content", nullptr},
             {"tool_calls",
              json::array(
                  {{{"id", id},
                    {"type", "function"},
                    {"function", {{"name", "probe"}, {"arguments", "{}"}}}}})}});
        messages.push_back(
            {{"role", "tool"}, {"tool_call_id", id}, {"content", std::string(2000, 'x')}});
    }
    messages.push_back({{"role", "assistant"}, {"content", "done"}});
    return messages;
}

QSocAgentConfig pruningConfig()
{
    QSocAgentConfig config     = testConfig();
    config.verbose             = true;
    config.maxContextTokens    = 1000;
    config.pruneThreshold      = 0.01;
    config.pruneProtectTokens  = 1;
    config.pruneMinimumSavings = 1;
    config.compactThreshold    = 0.99;
    config.keepRecentMessages  = 100;
    return config;
}

class Test final : public QObject
{
    Q_OBJECT

private slots:
    void recallSelectorUsesExplicitOrActiveEndpoint_data()
    {
        QTest::addColumn<QString>("model");
        QTest::newRow("inherit") << QString();
        QTest::newRow("explicit") << QStringLiteral("test-model");
        QTest::newRow("unknown") << QStringLiteral("missing-model");
    }

    void recallSelectorUsesExplicitOrActiveEndpoint()
    {
        QFETCH(QString, model);
        MockServer configured;
        MockServer active;
        QVERIFY(configured.listen());
        QVERIFY(active.listen());
        ScopedLlmConfigHome configHome(configured);
        QVERIFY(configHome.isValid());
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        QSocConfig  serviceConfig;
        QLLMService service(nullptr, &serviceConfig);
        auto        endpoint = service.getCurrentModelConfig();
        endpoint.url         = active.url().toString();
        endpoint.model       = QStringLiteral("active-model");
        service.setModel(endpoint);
        QSocProjectManager project;
        project.setProjectPath(directory.path());
        QSocMemoryManager memory(nullptr, &project);
        for (int index = 0; index < 2; ++index) {
            QVERIFY(memory.writeTopicFile(
                QStringLiteral("project"),
                QStringLiteral("topic%1").arg(index),
                QStringLiteral("project"),
                QStringLiteral("Test topic"),
                QStringLiteral("Runtime memory")));
        }
        auto config                 = testConfig();
        config.effortLevel          = QStringLiteral("high");
        config.memoryRecallEnabled  = true;
        config.memoryRecallModel    = model;
        config.memoryRecallMaxFiles = 1;
        config.maxTurns             = 1;
        const bool  unknown         = model == QStringLiteral("missing-model");
        MockServer &selector        = model.isEmpty() ? active : configured;
        if (!unknown) {
            selector.enqueueCompletion(QStringLiteral("{\"selected_memories\":[]}"));
        }
        active.enqueueCompletion(QStringLiteral("Ready"));
        QSocToolRegistry registry;
        QSocAgent        agent(nullptr, &service, &registry, config);
        agent.setMemoryManager(&memory);
        QCOMPARE(agent.run(QStringLiteral("Review the interface")), QStringLiteral("Ready"));
        QCOMPARE(configured.requestCount(), !unknown && !model.isEmpty() ? 1 : 0);
        QCOMPARE(active.requestCount(), model.isEmpty() ? 2 : 1);
        if (!unknown) {
            const json body = json::parse(selector.requestBody(0).toStdString());
            QCOMPARE(
                body.at("model").get<std::string>(),
                model.isEmpty() ? std::string("active-model") : std::string("test-model"));
            QCOMPARE(body.at("reasoning_effort").get<std::string>(), std::string("high"));
        }
        QCOMPARE(service.getCurrentModelConfig().url, endpoint.url);
    }

    void cancelAfterSaveCommitsAndStopsTheRun()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueCompletion(QStringLiteral("Summary"));
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        auto             config     = testConfig();
        config.systemPromptOverride = QStringLiteral("Test");
        config.compactThreshold     = 0;
        config.keepRecentMessages   = 1;
        QSocAgent agent(nullptr, &service, &registry, config);
        json      history = json::array();
        for (int index = 0; index < 8; ++index) {
            history.push_back(
                {{"role", index % 2 ? "assistant" : "user"}, {"content", std::string(2000, 'x')}});
        }
        agent.setMessages(history);
        json       saved;
        QSignalSpy aborted(&agent, &QSocAgent::runAborted);
        QSignalSpy compacted(&agent, &QSocAgent::compacting);
        bool       quietDuringSave = false;
        agent.setCompactionCommitter([&](const QSocAgent::CompactionCandidate &candidate) {
            saved = candidate.candidateMessages;
            agent.abortAndDiscardPendingRequests();
            quietDuringSave = aborted.isEmpty() && compacted.isEmpty();
            return true;
        });
        agent.runStream(QStringLiteral("Continue"));
        QTRY_COMPARE_WITH_TIMEOUT(aborted.count(), 1, 5000);
        QVERIFY(quietDuringSave);
        QCOMPARE(compacted.count(), 1);
        QCOMPARE(server.requestCount(), 1);
        QVERIFY(agent.getMessages() == saved);
        QCOMPARE(agent.lastCompactionStatus(), QSocAgent::CompactionStatus::Committed);
    }

    void failedAutomaticSummaryDoesNotRepeat()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueError(400);
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        auto             config     = testConfig();
        config.systemPromptOverride = QStringLiteral("Test");
        config.compactThreshold     = 0;
        config.keepRecentMessages   = 1;
        QSocAgent agent(nullptr, &service, &registry, config);
        json      history = json::array();
        for (int index = 0; index < 8; ++index) {
            history.push_back(
                {{"role", index % 2 ? "assistant" : "user"}, {"content", std::string(2000, 'x')}});
        }
        agent.setMessages(history);
        QCOMPARE(agent.compactIfNeeded(), 0);
        QCOMPARE(agent.lastCompactionStatus(), QSocAgent::CompactionStatus::Failed);
        QCOMPARE(agent.compactIfNeeded(), 0);
        QCOMPARE(server.requestCount(), 1);
        QVERIFY(agent.getMessages() == history);
    }

    void failedSummaryDoesNotBlockEachToolStep()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueError(400);
        server.enqueueToolCall(QStringLiteral("side_effect_tool"));
        server.enqueueStream(QStringLiteral("done"));
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        SideEffectTool   effect;
        registry.registerTool(&effect);
        auto config                 = testConfig();
        config.systemPromptOverride = QStringLiteral("Test");
        config.compactThreshold     = 0;
        config.keepRecentMessages   = 1;
        QSocAgent agent(nullptr, &service, &registry, config);
        agent.setMessages(pruningHistory());
        QSignalSpy phases(&agent, &QSocAgent::summarizing);
        QSignalSpy completed(&agent, &QSocAgent::runComplete);
        agent.runStream(QStringLiteral("continue"));
        QTRY_COMPARE_WITH_TIMEOUT(completed.count(), 1, 5000);
        QCOMPARE(server.requestCount(), 3);
        QCOMPARE(effect.executeCount(), 1);
        QCOMPARE(phases.count(), 2);
        QCOMPARE(phases.at(0).at(0).toBool(), true);
        QCOMPARE(phases.at(1).at(0).toBool(), false);

        server.enqueueError(400);
        server.enqueueStream(QStringLiteral("done"));
        agent.runStream(QStringLiteral("next"));
        QTRY_COMPARE_WITH_TIMEOUT(completed.count(), 2, 5000);
        QCOMPARE(server.requestCount(), 5);
        QCOMPARE(phases.count(), 4);
    }

    void memoryChildrenInheritActiveEndpoint_data()
    {
        QTest::addColumn<bool>("dream");
        QTest::addColumn<QString>("model");
        QTest::newRow("extract-inherit") << false << QString();
        QTest::newRow("dream-inherit") << true << QString();
        QTest::newRow("extract-explicit") << false << QStringLiteral("test-model");
        QTest::newRow("dream-explicit") << true << QStringLiteral("test-model");
        QTest::newRow("extract-unknown") << false << QStringLiteral("missing-model");
        QTest::newRow("dream-unknown") << true << QStringLiteral("missing-model");
    }

    void memoryChildrenInheritActiveEndpoint()
    {
        QFETCH(bool, dream);
        QFETCH(QString, model);
        MockServer configured;
        MockServer active;
        QVERIFY(configured.listen());
        QVERIFY(active.listen());
        ScopedLlmConfigHome configHome(configured);
        QVERIFY(configHome.isValid());
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        QSocConfig  serviceConfig;
        QLLMService service(nullptr, &serviceConfig);
        auto        endpoint = service.getCurrentModelConfig();
        endpoint.url         = active.url().toString();
        endpoint.model       = QStringLiteral("active-model");
        service.setModel(endpoint);
        auto config                   = testConfig();
        config.effortLevel            = QStringLiteral("high");
        config.memoryExtractModel     = model;
        config.memoryDreamModel       = model;
        config.memoryDreamMinHours    = 0;
        config.memoryDreamMinSessions = 0;
        config.projectPath            = directory.path();
        QSocProjectManager project;
        project.setProjectPath(directory.path());
        QSocMemoryManager memory(nullptr, &project);
        QVERIFY(memory.writeTopicFile(
            QStringLiteral("project"),
            QStringLiteral("topic"),
            QStringLiteral("project"),
            QStringLiteral("Test topic"),
            QStringLiteral("Runtime memory")));
        QSocToolRegistry registry;
        QSocAgent        agent(nullptr, &service, &registry, config);
        agent.setMessages(
            {{{"role", "user"}, {"content", "Remember the interface"}},
             {{"role", "assistant"}, {"content", "The interface is ready"}}});
        const bool  unknown = model == QStringLiteral("missing-model");
        MockServer &chosen  = model.isEmpty() ? active : configured;
        if (!unknown) {
            chosen.enqueueStream(QStringLiteral("No changes needed."));
        }
        int        spawned = 0;
        const auto onSpawn = [&](QSocAgent *) { ++spawned; };
        if (dream) {
            QSocMemoryDream worker(&agent, &memory, &service);
            QCOMPARE(
                worker.maybeRun(directory.path(), QStringLiteral("current-session"), onSpawn).ran,
                !unknown);
        } else {
            QSocMemoryExtractor         worker(&agent, &memory, &service);
            QSocMemoryExtractor::Cursor cursor;
            QCOMPARE(worker.extract(cursor, 1, onSpawn), !unknown);
            QCOMPARE(cursor.index, unknown ? 0 : 2);
        }
        QCOMPARE(spawned, unknown ? 0 : 1);
        QCOMPARE(active.requestCount(), !unknown && model.isEmpty() ? 1 : 0);
        QCOMPARE(configured.requestCount(), !unknown && !model.isEmpty() ? 1 : 0);
        if (!unknown) {
            const json body = json::parse(chosen.requestBody(0).toStdString());
            QCOMPARE(
                body.at("model").get<std::string>(),
                model.isEmpty() ? std::string("active-model") : std::string("test-model"));
            QCOMPARE(body.at("reasoning_effort").get<std::string>(), std::string("high"));
        }
        QCOMPARE(service.getCurrentModelConfig().url, endpoint.url);
        QCOMPARE(service.getCurrentModelConfig().model, endpoint.model);
    }

    void compactionRebasesGoalEstimateWithoutResettingSpend_data()
    {
        QTest::addColumn<bool>("streaming");
        QTest::newRow("sync") << false;
        QTest::newRow("stream") << true;
    }

    void compactionRebasesGoalEstimateWithoutResettingSpend()
    {
        QFETCH(bool, streaming);
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        QSocGoalCatalog catalog;
        catalog.load(directory.path());
        QString error;
        QVERIFY(catalog.create(QStringLiteral("Complete the task"), 0, &error));
        QVERIFY(catalog.accountUsage(321, 5, &error));
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueCompletion(QStringLiteral("Summary"));
        const QString reply(400, QLatin1Char('r'));
        if (streaming) {
            server.enqueueStream(reply);
        } else {
            server.enqueueCompletion(reply);
        }
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        auto             config     = testConfig();
        config.systemPromptOverride = QStringLiteral("Follow the task.");
        config.compactThreshold     = 0;
        config.keepRecentMessages   = 1;
        config.maxTurns             = 1;
        QSocAgent agent(nullptr, &service, &registry, config);
        agent.setGoalCatalog(&catalog);
        json history = json::array();
        for (int index = 0; index < 12; ++index) {
            history.push_back(
                {{"role", index % 2 ? "assistant" : "user"}, {"content", std::string(4000, 'x')}});
        }
        agent.setMessages(history);
        qint64 spentAtCommit = -1;
        connect(&agent, &QSocAgent::compacting, &agent, [&](int, int, int) {
            spentAtCommit = catalog.current()->tokensUsed;
        });
        if (streaming) {
            agent.runStream(QStringLiteral("Continue"));
            QTRY_VERIFY_WITH_TIMEOUT(!agent.isRunning(), 10000);
        } else {
            agent.run(QStringLiteral("Continue"));
        }
        QCOMPARE(server.requestCount(), 2);
        QCOMPARE(spentAtCommit, qint64(321));
        const json response = {{{"role", "assistant"}, {"content", reply.toStdString()}}};
        QCOMPARE(
            catalog.current()->tokensUsed,
            qint64(321) + QSocRequestUsage::estimateHistory(response));
        QVERIFY(catalog.current()->secondsUsed >= 5);
    }

    void contextOverflowRetriesOnlyAfterCommit_data()
    {
        QTest::addColumn<bool>("shrinks");
        QTest::addColumn<QString>("message");
        const QString openai = QStringLiteral("maximum context length exceeded");
        QTest::newRow("committed") << true << openai;
        QTest::newRow("no-progress") << false << openai;
        for (const char *phrase :
             {"prompt is too long: 9 tokens > 8 maximum",
              "input exceeds the context window",
              "model_context_window_exceeded",
              "context window exceeds limit",
              "exceeded model token limit"}) {
            QTest::newRow(phrase) << true << QString::fromLatin1(phrase);
        }
    }

    void contextOverflowRetriesOnlyAfterCommit()
    {
        QFETCH(bool, shrinks);
        QFETCH(QString, message);
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueError(400, message);
        if (shrinks) {
            server.enqueueCompletion(QStringLiteral("Summary"));
            server.enqueueStream(QStringLiteral("Completed"));
        }
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        auto             config     = testConfig();
        config.systemPromptOverride = QStringLiteral("Follow the task.");
        config.keepRecentMessages   = 1;
        config.maxRetries           = 0;
        QSocAgent agent(nullptr, &service, &registry, config);
        json      history = json::array();
        for (int index = 0; index < (shrinks ? 8 : 2); ++index) {
            history.push_back(
                {{"role", index % 2 ? "assistant" : "user"}, {"content", std::string(2000, 'x')}});
        }
        agent.setMessages(history);
        QSignalSpy completed(&agent, &QSocAgent::runComplete);
        QSignalSpy failed(&agent, &QSocAgent::runError);
        QSignalSpy compacted(&agent, &QSocAgent::compacting);
        agent.runStream(QStringLiteral("Continue"));
        QTRY_COMPARE_WITH_TIMEOUT(completed.count() + failed.count(), 1, 10000);
        QCOMPARE(completed.count(), shrinks ? 1 : 0);
        QCOMPARE(compacted.count(), shrinks ? 1 : 0);
        QCOMPARE(server.requestCount(), shrinks ? 3 : 1);
    }

    void syncContextOverflowCompactsAndRetries_data()
    {
        QTest::addColumn<bool>("shrinks");
        QTest::newRow("committed") << true;
        QTest::newRow("no-progress") << false;
    }

    void syncContextOverflowCompactsAndRetries()
    {
        QFETCH(bool, shrinks);
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueError(400, QStringLiteral("maximum context length exceeded"));
        if (shrinks) {
            server.enqueueCompletion(QStringLiteral("Summary"));
            server.enqueueCompletion(QStringLiteral("Completed"));
        }
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        auto             config     = testConfig();
        config.systemPromptOverride = QStringLiteral("Follow the task.");
        config.keepRecentMessages   = 1;
        config.maxRetries           = 0;
        QSocAgent agent(nullptr, &service, &registry, config);
        json      history = json::array();
        for (int index = 0; index < (shrinks ? 8 : 2); ++index) {
            history.push_back(
                {{"role", index % 2 ? "assistant" : "user"}, {"content", std::string(2000, 'x')}});
        }
        agent.setMessages(history);
        QSignalSpy    compacted(&agent, &QSocAgent::compacting);
        const QString reply = agent.run(QStringLiteral("Continue"));
        if (shrinks) {
            QCOMPARE(reply, QStringLiteral("Completed"));
        } else {
            QVERIFY(reply.startsWith(QStringLiteral("Error:")));
        }
        QCOMPARE(compacted.count(), shrinks ? 1 : 0);
        QCOMPARE(server.requestCount(), shrinks ? 3 : 1);
    }

    void overflowFallsBackWhenTheSummaryFails_data()
    {
        QTest::addColumn<QString>("kind");
        QTest::newRow("http-error") << QStringLiteral("http-error");
        QTest::newRow("empty") << QStringLiteral("empty");
        QTest::newRow("tool-call") << QStringLiteral("tool-call");
        QTest::newRow("oversized") << QStringLiteral("oversized");
        QTest::newRow("timeout") << QStringLiteral("timeout");
    }

    void overflowFallsBackWhenTheSummaryFails()
    {
        QFETCH(QString, kind);
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueError(400, QStringLiteral("maximum context length exceeded"));
        if (kind == QStringLiteral("http-error")) {
            server.enqueueError(500);
        } else if (kind == QStringLiteral("empty")) {
            server.enqueueCompletion(QStringLiteral("  "));
        } else if (kind == QStringLiteral("tool-call")) {
            server.enqueueToolCompletion({QStringLiteral("probe")});
        } else if (kind == QStringLiteral("oversized")) {
            server.enqueueCompletion(QString(400000, QLatin1Char('s')));
        } else {
            server.enqueueHeldRequest();
        }
        server.enqueueStream(QStringLiteral("Completed"));
        QLLMService    service;
        LLMModelConfig endpoint;
        endpoint.name    = QStringLiteral("backoff-test");
        endpoint.url     = server.url().toString();
        endpoint.model   = QStringLiteral("test-model");
        endpoint.timeout = 1000;
        service.setModel(endpoint);
        QSocToolRegistry registry;
        auto             config     = testConfig();
        config.systemPromptOverride = QStringLiteral("Follow the task.");
        config.keepRecentMessages   = 1;
        config.maxRetries           = 0;
        QSocAgent agent(nullptr, &service, &registry, config);

        /* The request opens the turn and tool rounds follow, so the kept
         * tail starts after it. */
        const std::string request = "Rename parse_header in src/parse.cpp, keep the ABI";
        json              history = json::array({{{"role", "user"}, {"content", request}}});
        for (int index = 0; index < 6; ++index) {
            const std::string id = "call_" + std::to_string(index);
            history.push_back(
                {{"role", "assistant"},
                 {"content", nullptr},
                 {"tool_calls",
                  json::array(
                      {{{"id", id},
                        {"type", "function"},
                        {"function", {{"name", "probe"}, {"arguments", "{}"}}}}})}});
            history.push_back(
                {{"role", "tool"}, {"tool_call_id", id}, {"content", std::string(3000, 'o')}});
        }
        agent.setMessages(history);

        QSocMemoryExtractor::Cursor memory;
        memory.index = 1;
        json saved;
        agent.setCompactionCommitter([&](const QSocAgent::CompactionCandidate &candidate) {
            QSocMemoryExtractor::carryOver(
                memory, agent.getMessages(), static_cast<int>(candidate.candidateMessages.size()));
            saved = candidate.candidateMessages;
            return true;
        });
        QSignalSpy completed(&agent, &QSocAgent::runComplete);
        QSignalSpy failed(&agent, &QSocAgent::runError);
        QSignalSpy fellBack(&agent, &QSocAgent::compactionFellBack);
        agent.resumeStream();
        QTRY_COMPARE_WITH_TIMEOUT(completed.count() + failed.count(), 1, 10000);
        QCOMPARE(failed.count(), 0);
        QCOMPARE(completed.count(), 1);
        QCOMPARE(fellBack.count(), 1);
        QVERIFY(!fellBack.at(0).at(0).toString().isEmpty());
        if (kind == QStringLiteral("timeout")) {
            QVERIFY(fellBack.at(0).at(0).toString().startsWith(QStringLiteral("timed out")));
        }
        QCOMPARE(server.requestCount(), 3);

        /* The retry is smaller, keeps the request verbatim, and pairs
         * every tool result with its call. */
        QVERIFY(server.requestBody(2).size() < server.requestBody(0).size());
        const json  retry = json::parse(server.requestBody(2).toStdString());
        const json &wire  = retry.at("messages");
        QString     summary;
        for (const auto &message : wire) {
            const auto content = message.find("content");
            if (message.value("role", "") == "user" && content != message.end()
                && content->is_string()) {
                const QString text = QString::fromStdString(content->get<std::string>());
                summary = text.startsWith(QStringLiteral("[Conversation Summary]\n")) ? text
                                                                                      : summary;
            }
        }
        QVERIFY2(
            summary.contains(
                QStringLiteral("[latest user request]\n%1\n").arg(QString::fromStdString(request))),
            qPrintable(summary.left(1500)));
        std::set<std::string> open;
        for (const auto &message : wire) {
            if (message.value("role", "") == "tool") {
                QCOMPARE(open.erase(message.at("tool_call_id").get<std::string>()), size_t(1));
                continue;
            }
            QVERIFY(open.empty());
            for (const auto &call : message.value("tool_calls", json::array())) {
                open.insert(call.at("id").get<std::string>());
            }
        }
        QVERIFY(open.empty());

        /* What the summary dropped is still pending for memory, and the
         * saved snapshot is the history the turn continued from. */
        QCOMPARE(memory.pending.size(), history.size() - 1);
        QVERIFY(memory.pending.back() == history.back());
        const json final = agent.getMessages();
        QCOMPARE(final.size(), saved.size() + 1);
        QVERIFY(std::equal(saved.begin(), saved.end(), final.begin()));
        QCOMPARE(final.back().value("content", std::string()), std::string("Completed"));
    }

    void cancelDuringOverflowSummaryDoesNotFallBack()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueError(400, QStringLiteral("maximum context length exceeded"));
        server.enqueueHeldRequest();
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        auto             config     = testConfig();
        config.systemPromptOverride = QStringLiteral("Follow the task.");
        config.keepRecentMessages   = 1;
        config.maxRetries           = 0;
        QSocAgent agent(nullptr, &service, &registry, config);
        json      history = json::array();
        for (int index = 0; index < 8; ++index) {
            history.push_back(
                {{"role", index % 2 ? "assistant" : "user"}, {"content", std::string(2000, 'x')}});
        }
        agent.setMessages(history);
        server.setRequestObserver([&](int requestIndex) {
            if (requestIndex == 1) {
                agent.abortAndDiscardPendingRequests();
            }
        });
        QSignalSpy aborted(&agent, &QSocAgent::runAborted);
        QSignalSpy fellBack(&agent, &QSocAgent::compactionFellBack);
        QSignalSpy compacted(&agent, &QSocAgent::compacting);
        agent.runStream(QStringLiteral("Continue"));
        QTRY_COMPARE_WITH_TIMEOUT(aborted.count(), 1, 10000);
        QCOMPARE(fellBack.count(), 0);
        QCOMPARE(compacted.count(), 0);
        QCOMPARE(server.requestCount(), 2);
        QCOMPARE(agent.lastCompactionStatus(), QSocAgent::CompactionStatus::Cancelled);
        QVERIFY(agent.getMessages().front() == history.front());
        server.setRequestObserver({});
        QVERIFY(server.releaseHeldRequest());
    }

    void compactionBenefitUsesTheSameLocalEstimator()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueCompletion(
            QStringLiteral("Ready"), {{"prompt_tokens", 50000}, {"completion_tokens", 1}});
        server.enqueueCompletion(QString(4000, QLatin1Char('s')));
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        auto             config     = testConfig();
        config.systemPromptOverride = QStringLiteral("Follow the task.");
        config.maxContextTokens     = 1000000;
        config.keepRecentMessages   = 1;
        QSocAgent agent(nullptr, &service, &registry, config);
        json      history = json::array();
        for (int index = 0; index < 6; ++index) {
            history.push_back(
                {{"role", index % 2 ? "assistant" : "user"}, {"content", "Short message"}});
        }
        agent.setMessages(history);
        QCOMPARE(agent.run(QStringLiteral("Continue")), QStringLiteral("Ready"));
        QVERIFY(agent.estimateTotalTokens() >= 50000);
        const auto before = agent.getMessages();
        QCOMPARE(agent.compact(), 0);
        QCOMPARE(agent.lastCompactionStatus(), QSocAgent::CompactionStatus::NoProgress);
        QVERIFY(agent.getMessages() == before);
        QCOMPARE(server.requestCount(), 2);
    }

    void automaticNoProgressWaitsForChangedInput()
    {
        MockServer server;
        QVERIFY(server.listen());
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        auto             config     = testConfig();
        config.systemPromptOverride = QStringLiteral("Follow the task.");
        config.maxContextTokens     = 10000;
        config.compactThreshold     = 0;
        config.keepRecentMessages   = 1;
        QSocAgent agent(nullptr, &service, &registry, config);
        json      history = json::array();
        for (int index = 0; index < 8; ++index) {
            history.push_back(
                {{"role", index % 2 ? "assistant" : "user"}, {"content", std::string(800, 'x')}});
        }
        agent.setMessages(history);
        const QString oversized(100000, QLatin1Char('x'));
        server.enqueueCompletion(oversized);
        QCOMPARE(agent.compactIfNeeded(), 0);
        QCOMPARE(agent.lastCompactionStatus(), QSocAgent::CompactionStatus::NoProgress);
        QCOMPARE(agent.compactIfNeeded(), 0);
        QCOMPARE(server.requestCount(), 1);
        server.enqueueCompletion(oversized);
        QCOMPARE(agent.compact(), 0);
        QCOMPARE(server.requestCount(), 2);
        config.remoteWorkingDir = QStringLiteral("/workspace/changed");
        agent.setConfig(config);
        server.enqueueCompletion(oversized);
        QCOMPARE(agent.compactIfNeeded(), 0);
        QCOMPARE(server.requestCount(), 3);
        history.push_back({{"role", "user"}, {"content", "A new task detail"}});
        agent.setMessages(history);
        server.enqueueCompletion(QStringLiteral("Compact summary"));
        QVERIFY(agent.compactIfNeeded() > 0);
        QCOMPARE(server.requestCount(), 4);
        QCOMPARE(agent.lastCompactionStatus(), QSocAgent::CompactionStatus::Committed);
    }

    void abortCancelsCompactionOutsideARun_data()
    {
        QTest::addColumn<bool>("manual");
        QTest::newRow("manual") << true;
        QTest::newRow("automatic") << false;
    }

    void abortCancelsCompactionOutsideARun()
    {
        QFETCH(bool, manual);
        MockServer server;
        QVERIFY(server.listen());
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        auto             config     = testConfig();
        config.systemPromptOverride = QStringLiteral("Follow the task.");
        config.maxContextTokens     = 10000;
        config.compactThreshold     = 0;
        config.keepRecentMessages   = 1;
        QSocAgent agent(nullptr, &service, &registry, config);
        json      history = json::array();
        for (int index = 0; index < 8; ++index) {
            history.push_back(
                {{"role", index % 2 ? "assistant" : "user"}, {"content", std::string(800, 'x')}});
        }
        agent.setMessages(history);
        int commits = 0;
        agent.setCompactionCommitter([&commits](const QSocAgent::CompactionCandidate &) {
            ++commits;
            return true;
        });
        QSignalSpy compacted(&agent, &QSocAgent::compacting);
        server.setRequestObserver(
            [&agent](int) { QTimer::singleShot(50, &agent, [&agent]() { agent.abort(); }); });
        const auto run = [&agent, manual]() {
            return manual ? agent.compact() : agent.compactIfNeeded();
        };

        /* The endpoint never answers, so only the abort can end each attempt
         * before the 10 s request timeout. */
        for (int attempt = 1; attempt <= 2; ++attempt) {
            const quint64 revision = agent.historyRevision();
            server.enqueueHeldRequest();
            QElapsedTimer clock;
            clock.start();
            QCOMPARE(run(), 0);
            QVERIFY2(clock.elapsed() < 5000, "abort did not end the summary request");
            QCOMPARE(agent.lastCompactionStatus(), QSocAgent::CompactionStatus::Cancelled);
            QCOMPARE(server.requestCount(), attempt);
            QVERIFY(agent.getMessages() == history);
            /* run() reaches the agent through a captured reference. */
            // cppcheck-suppress knownConditionTrueFalse
            QCOMPARE(agent.historyRevision(), revision);
            QCOMPARE(commits, 0);
            QCOMPARE(compacted.count(), 0);
        }

        server.setRequestObserver({});
        history.push_back({{"role", "user"}, {"content", "A new task detail"}});
        agent.setMessages(history);
        server.enqueueCompletion(QStringLiteral("Compact summary"));
        QVERIFY(run() > 0);
        QCOMPARE(agent.lastCompactionStatus(), QSocAgent::CompactionStatus::Committed);
        QCOMPARE(server.requestCount(), 3);
        QCOMPARE(commits, 1);
        QCOMPARE(compacted.count(), 1);
    }

    void failedOrOversizedSummaryLeavesHistory_data()
    {
        QTest::addColumn<QString>("kind");
        QTest::newRow("empty") << QStringLiteral("empty");
        QTest::newRow("oversized") << QStringLiteral("oversized");
        QTest::newRow("error") << QStringLiteral("error");
    }

    void failedOrOversizedSummaryLeavesHistory()
    {
        QFETCH(QString, kind);
        MockServer server;
        QVERIFY(server.listen());
        QLLMService service;
        configureService(service, server);
        if (kind == QStringLiteral("error")) {
            server.enqueueError(400);
        } else {
            server.enqueueCompletion(
                kind == QStringLiteral("empty") ? QStringLiteral("  ")
                                                : QString(100000, QLatin1Char('x')));
        }
        QSocToolRegistry registry;
        auto             config     = testConfig();
        config.systemPromptOverride = QStringLiteral("Follow the task.");
        config.maxContextTokens     = 10000;
        config.keepRecentMessages   = 1;
        QSocAgent agent(nullptr, &service, &registry, config);
        json      history = json::array();
        for (int index = 0; index < 8; ++index) {
            history.push_back(
                {{"role", index % 2 ? "assistant" : "user"}, {"content", std::string(800, 'x')}});
        }
        agent.setMessages(history);
        QCOMPARE(agent.compact(), 0);
        QCOMPARE(server.requestCount(), 1);
        QVERIFY(agent.getMessages() == history);
        QCOMPARE(
            agent.lastCompactionStatus(),
            kind == QStringLiteral("oversized") ? QSocAgent::CompactionStatus::NoProgress
                                                : QSocAgent::CompactionStatus::Failed);
    }

    void bodyAndImageLimitsDoNotCompact_data()
    {
        QTest::addColumn<QString>("message");
        QTest::newRow("generic-body") << QStringLiteral("Request Entity Too Large");
        QTest::newRow("image-size") << QStringLiteral("image exceeds maximum bytes");
        QTest::newRow("unknown") << QStringLiteral("request rejected");
    }

    void bodyAndImageLimitsDoNotCompact()
    {
        QFETCH(QString, message);
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueError(413, message);
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        auto             config = testConfig();
        config.maxRetries       = 0;
        QSocAgent agent(nullptr, &service, &registry, config);
        json      history = json::array();
        for (int index = 0; index < 8; ++index) {
            history.push_back(
                {{"role", index % 2 ? "assistant" : "user"}, {"content", std::string(800, 'x')}});
        }
        agent.setMessages(history);
        QSignalSpy error(&agent, &QSocAgent::runError);
        QSignalSpy compacted(&agent, &QSocAgent::compacting);
        agent.runStream(QStringLiteral("continue"));
        QTRY_COMPARE_WITH_TIMEOUT(error.count(), 1, 5000);
        QCOMPARE(server.requestCount(), 1);
        QVERIFY(compacted.isEmpty());
        QVERIFY(agent.getMessages().size() >= history.size());
        for (size_t index = 0; index < history.size(); ++index) {
            QVERIFY(agent.getMessages()[index] == history[index]);
        }
    }

    void synchronousRequestFailureIsAnError_data()
    {
        QTest::addColumn<QString>("fault");
        QTest::newRow("proxy") << QStringLiteral("proxy");
        QTest::newRow("http") << QStringLiteral("http");
        QTest::newRow("blank") << QStringLiteral("blank");
    }

    void synchronousRequestFailureIsAnError()
    {
        QFETCH(QString, fault);
        const bool invalidProxy = fault == "proxy";
        MockServer server;
        QVERIFY(server.listen());
        if (fault == "blank")
            server.enqueueCompletion(QStringLiteral(" \n\t "));
        else
            server.enqueueError(400);
        QLLMService service;
        configureService(service, server);
        if (invalidProxy) {
            auto endpoint  = service.getCurrentModelConfig();
            endpoint.proxy = "http://";
            service.setModel(endpoint);
        }
        QSocToolRegistry registry;
        QSocAgentConfig  config = testConfig();
        config.maxTurns         = 1;
        QSocAgent  agent(nullptr, &service, &registry, config);
        QSignalSpy failed(&agent, &QSocAgent::runError);
        QSignalSpy completed(&agent, &QSocAgent::runComplete);
        const auto result = agent.run(QStringLiteral("answer once"));
        QCOMPARE(failed.size(), 1);
        QCOMPARE(completed.size(), 0);
        QCOMPARE(failed.first().first().toString(), result);
        QVERIFY(result.startsWith("Error: "));
        for (const auto &message : agent.getMessages())
            QVERIFY(message.value("role", "") != "assistant");
        QVERIFY(!agent.isRunning());
        QCOMPARE(server.requestCount(), invalidProxy ? 0 : 1);
        if (invalidProxy)
            QVERIFY(result.contains("Invalid proxy configuration:"));
        if (fault == "blank") {
            server.enqueueCompletion(QStringLiteral("complete"));
            QCOMPARE(agent.run(QStringLiteral("continue")), QStringLiteral("complete"));
        }
    }

    void synchronousAgentPreservesEffort_data()
    {
        QTest::addColumn<QString>("effort");
        QTest::newRow("off") << QString();
        QTest::newRow("high") << QStringLiteral("high");
    }

    void synchronousAgentPreservesEffort()
    {
        QFETCH(QString, effort);
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueCompletion(QStringLiteral("complete"));
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        QSocAgentConfig  config = testConfig();
        config.effortLevel      = effort;
        config.maxTurns         = 1;
        QSocAgent agent(nullptr, &service, &registry, config);
        QCOMPARE(agent.run(QStringLiteral("answer once")), QStringLiteral("complete"));
        QCOMPARE(server.requestCount(), 1);
        const json body = json::parse(server.requestBody(0).toStdString());
        QCOMPARE(body.contains("temperature"), effort.isEmpty());
        QCOMPARE(body.contains("reasoning_effort"), !effort.isEmpty());
        QVERIFY(!body.contains("reasoning"));
        if (!effort.isEmpty()) {
            QCOMPARE(body.at("reasoning_effort").get<std::string>(), effort.toStdString());
        }
    }

    void compactionUsesCapturedEndpoint_data()
    {
        QTest::addColumn<bool>("explicitModel");
        QTest::addColumn<bool>("changeWhileRunning");
        QTest::newRow("temporary-endpoint") << false << false;
        QTest::newRow("configured-summary-model") << true << false;
        QTest::newRow("temporary-endpoint-changed") << false << true;
        QTest::newRow("configured-summary-model-changed") << true << true;
    }

    void compactionUsesCapturedEndpoint()
    {
        QFETCH(bool, explicitModel);
        QFETCH(bool, changeWhileRunning);
        MockServer configuredServer;
        MockServer temporaryServer;
        MockServer nextServer;
        QVERIFY(configuredServer.listen());
        QVERIFY(temporaryServer.listen());
        QVERIFY(nextServer.listen());
        ScopedLlmConfigHome configHome(configuredServer, 4096, 512);
        QVERIFY(configHome.isValid());
        QSocConfig  serviceConfig;
        QLLMService service(nullptr, &serviceConfig);
        QVERIFY(service.hasEndpoint());
        LLMModelConfig temporary  = service.getCurrentModelConfig();
        temporary.contextTokens   = 131072;
        temporary.maxOutputTokens = 4096;
        temporary.url             = temporaryServer.url().toString();
        temporary.model           = QStringLiteral("temporary-model");
        service.setModel(temporary);
        LLMModelConfig next = temporary;
        next.url            = nextServer.url().toString();
        next.model          = QStringLiteral("next-model");
        QSocToolRegistry registry;
        QSocAgentConfig  config   = testConfig();
        config.effortLevel        = QStringLiteral("high");
        config.maxContextTokens   = 10000;
        config.keepRecentMessages = 2;
        if (explicitModel) {
            config.compactionModel = QStringLiteral("test-model");
        }
        QSocAgent agent(nullptr, &service, &registry, config);
        json      history = json::array();
        for (int i = 0; i < 8; ++i) {
            history.push_back(
                {{"role", i % 2 == 0 ? "user" : "assistant"},
                 {"content", std::string(800, static_cast<char>('a' + i))}});
        }
        agent.setMessages(history);
        MockServer &summaryServer = explicitModel ? configuredServer : temporaryServer;
        summaryServer.enqueueCompletion(QStringLiteral("captured summary"));
        bool parentUnchanged = false;
        summaryServer.setRequestObserver([&](int) {
            parentUnchanged = service.getCurrentModelConfig().model == temporary.model
                              && service.getCurrentModelConfig().url == temporary.url;
            if (changeWhileRunning) {
                service.setModel(next);
                agent.setEffortLevel(QStringLiteral("low"));
            }
        });
        const int saved = agent.compact();
        if (changeWhileRunning) {
            QCOMPARE(saved, 0);
            QCOMPARE(agent.lastCompactionStatus(), QSocAgent::CompactionStatus::Cancelled);
            QVERIFY(agent.getMessages() == history);
        } else {
            QVERIFY(saved > 0);
            QCOMPARE(agent.lastCompactionStatus(), QSocAgent::CompactionStatus::Committed);
        }
        QVERIFY(parentUnchanged);
        QCOMPARE(configuredServer.requestCount(), explicitModel ? 1 : 0);
        QCOMPARE(temporaryServer.requestCount(), explicitModel ? 0 : 1);
        const json body = json::parse(summaryServer.requestBody(0).toStdString());
        QVERIFY(body.contains("reasoning_effort"));
        QCOMPARE(
            body.at("model").get<std::string>(),
            explicitModel ? std::string("test-model") : std::string("temporary-model"));
        QCOMPARE(body.at("max_tokens").get<int>(), explicitModel ? 512 : 4096);
        QVERIFY(
            body.at("messages")
                .back()
                .at("content")
                .get<std::string>()
                .find("Keep each todo item with its id and latest status")
            != std::string::npos);
        QSocRequestSnapshot summaryRequest;
        summaryRequest.messages = body.at("messages");
        QVERIFY(
            QSocRequestUsage::estimateRequest(summaryRequest) + body.at("max_tokens").get<int>()
            <= (explicitModel ? 4096 : 131072));
        QCOMPARE(body.at("reasoning_effort").get<std::string>(), std::string("high"));
        QVERIFY(!body.contains("reasoning"));
        QVERIFY(!body.contains("temperature"));
        QCOMPARE(service.getCurrentModelConfig().url, changeWhileRunning ? next.url : temporary.url);
        QCOMPARE(
            service.getCurrentModelConfig().model,
            changeWhileRunning ? next.model : temporary.model);
        if (!changeWhileRunning) {
            QVERIFY(
                agent.getMessages().at(0).at("content").get<std::string>().find("captured summary")
                != std::string::npos);
            service.setModel(next);
        }
        nextServer.enqueueCompletion(QStringLiteral("next complete"));
        const json response = service.sendChatCompletion(json::array());
        QVERIFY(!response.contains("error"));
        QCOMPARE(nextServer.requestCount(), 1);
        const json nextBody = json::parse(nextServer.requestBody(0).toStdString());
        QCOMPARE(nextBody.at("model").get<std::string>(), std::string("next-model"));
    }

    void invalidCompactionModelDoesNotCallPrimary_data()
    {
        QTest::addColumn<int>("contextTokens");
        QTest::addColumn<bool>("hasEndpoint");
        QTest::newRow("ordinary") << 10000 << true;
        QTest::newRow("over-budget") << 100 << true;
        QTest::newRow("no-endpoint") << 10000 << false;
    }

    void invalidCompactionModelDoesNotCallPrimary()
    {
        QFETCH(int, contextTokens);
        QFETCH(bool, hasEndpoint);
        MockServer server;
        QVERIFY(server.listen());
        QLLMService service;
        if (hasEndpoint) {
            configureService(service, server);
        }
        QSocToolRegistry registry;
        QSocAgentConfig  config   = testConfig();
        config.compactionModel    = QStringLiteral("missing-model");
        config.keepRecentMessages = 1;
        config.maxContextTokens   = contextTokens;
        QSocAgent agent(nullptr, &service, &registry, config);
        json      history = json::array();
        for (int i = 0; i < 8; ++i) {
            history.push_back(
                {{"role", i % 2 == 0 ? "user" : "assistant"}, {"content", std::string(800, 'x')}});
        }
        agent.setMessages(history);
        QCOMPARE(agent.compact(), 0);
        QCOMPARE(server.requestCount(), 0);
        QVERIFY(agent.getMessages() == history);
    }

    void boundedToolReturn_data()
    {
        QTest::addColumn<bool>("streaming");
        QTest::addColumn<int>("sourceKind");
        QTest::newRow("streaming") << true << 0;
        QTest::newRow("synchronous") << false << 0;
        QTest::newRow("failed-image") << true << 2;
        QTest::newRow("escaped-page") << true << 3;
#ifdef Q_OS_UNIX
        QTest::newRow("bash-full-return") << true << 1;
#endif
    }
    void boundedToolReturn()
    {
        QFETCH(bool, streaming);
        QFETCH(int, sourceKind);
        QTemporaryDir root;
        MockServer    server;
        QVERIFY(server.listen());
        LargeResultTool tool;
        QString         captured = tool.value;
        if (sourceKind == 1) {
            QSocToolShellBash bash;
            tool.value = bash.execute(
                {{"command", "printf '%060000d' 0"},
                 {"working_directory", root.path().toStdString()},
                 {"timeout", 5000}});
            QCOMPARE(
                tool.value,
                QStringLiteral("status: ok\nexit_code: 0\n") + QString(60000, QLatin1Char('0'))
                    + QLatin1Char('\n'));
            captured = tool.value;
        } else if (sourceKind == 2) {
            /* bash relays outside text, so its output never attaches an image. */
            tool.name = QStringLiteral("generate");
            AttachmentTool attachment;
            captured   = QStringLiteral("Error: generated failure\n") + tool.value;
            tool.value = captured + attachment.execute({});
            captured   = tool.value;
        } else if (sourceKind == 3) {
            tool.value.prepend(QStringLiteral("\033[0m").repeated(8192));
            captured = tool.value;
        }
        QSocToolOutputRead reader(nullptr);
        QSocToolRegistry   registry;
        registry.registerTool(&tool);
        registry.registerTool(&reader);
        if (streaming) {
            server.enqueueToolCall(tool.getName());
            server.enqueueStream(QStringLiteral("done"));
        } else {
            server.enqueueToolCompletion({tool.getName()});
            server.enqueueCompletion(QStringLiteral("done"));
        }
        QLLMService service;
        configureService(service, server);
        QSocAgent agent(nullptr, &service, &registry, testConfig());
        QVERIFY(agent.bindToolResultStore(root.filePath("parent"), "parent"));
        if (streaming) {
            QSignalSpy completed(&agent, &QSocAgent::runComplete);
            agent.runStream("run once");
            QTRY_COMPARE_WITH_TIMEOUT(completed.count(), 1, 5000);
        } else {
            QCOMPARE(agent.run("run once"), QStringLiteral("done"));
        }
        QCOMPARE(tool.calls, 1);
        QCOMPARE(server.requestCount(), 2);
        const auto history = agent.getMessages();
        QVERIFY(toolBatchHasExactlyOneResultPerCall(history, 1));
        const auto refs = QSocAgent::artifactReferences(history);
        QCOMPARE(refs.size(), 1);
        QCOMPARE(
            refs.first().sourceCompleteness,
            sourceKind == 1 ? QStringLiteral("unknown") : QStringLiteral("truncated"));
        QCOMPARE(
            refs.first().completion,
            sourceKind == 2 ? QStringLiteral("failed") : QStringLiteral("ok"));
        if (sourceKind == 2) {
            QCOMPARE(history.size(), std::size_t(4));
            QCOMPARE(history[3]["content"], json("done"));
            for (const auto &message : history)
                QVERIFY(message["content"].is_null() || message["content"].is_string());
        }
        QVERIFY(
            QSocRequestUsage::estimateText(
                QString::fromStdString(history[2]["content"].get<std::string>()))
            <= 4096);
        const auto wire = json::parse(server.requestBody(1).toStdString());
        for (const auto &message : wire["messages"]) {
            QVERIFY(!message.contains("_qsoc_artifact_refs"));
            QVERIFY(!message.contains("_qsoc_result_bounded"));
        }
        QString restored;
        qint64  offset = 0;
        for (int pages = 0; pages < 1000; ++pages) {
            const auto result = registry.executeTool(
                "tool_output_read",
                {{"artifact_id", refs.first().id.toStdString()}, {"offset", offset}},
                &agent);
            const auto page = json::parse(result.toStdString());
            QVERIFY(QSocRequestUsage::estimateText(result) <= 4096);
            restored += QString::fromStdString(page["text"].get<std::string>());
            const auto next = page["next_offset"].get<qint64>();
            if (page["eof"].get<bool>())
                break;
            QVERIFY(next > offset);
            offset = next;
        }
        QCOMPARE(restored, captured);
        QCOMPARE(
            QDir(agent.toolResultStore()->directory()).entryList({"*.qtr"}, QDir::Files).size(), 1);
        const auto fork = agent.captureForkSnapshot();
        QSocAgent  child(nullptr, nullptr, &registry, testConfig());
        QVERIFY(child.bindToolResultStore(root.filePath("child"), "child"));
        QVERIFY(child.toolResultStore()->inherit(*fork.artifactStore, fork.artifactRefs));
        child.setMessages(fork.messages);
        const auto later = agent.toolResultStore()->publish("later", "ok");
        QVERIFY(later);
        QVERIFY(!child.toolResultStore()->read(later->id, 0, 100));
        QVERIFY(QDir(agent.toolResultStore()->directory()).removeRecursively());
        QVERIFY(child.toolResultStore()->read(refs.first().id, 0, 100));
    }
    void longBashOutputKeepsItsLastLineForTheModel()
    {
#ifndef Q_OS_UNIX
        QSKIP("The bash tool needs a POSIX shell");
#else
        QTemporaryDir root;
        MockServer    server;
        QVERIFY(server.listen());
        QSocToolShellBash bash;
        QSocToolRegistry  registry;
        registry.registerTool(&bash);
        auto calls                        = buildToolCalls({"bash"});
        calls[0]["function"]["arguments"] = json{
            {"command", "seq 1 30000; echo ERROR_TAIL; exit 3"},
            {"working_directory",
             root.path().toStdString()}}.dump();
        server.enqueueRawToolCompletion(calls);
        server.enqueueCompletion(QStringLiteral("done"));
        QLLMService service;
        configureService(service, server);
        QSocAgent agent(nullptr, &service, &registry, testConfig());
        QVERIFY(agent.bindToolResultStore(root.filePath("artifacts"), "session"));
        QCOMPARE(agent.run("run once"), QStringLiteral("done"));

        QString expected = QStringLiteral("status: failed\nexit_code: 3\n");
        for (int line = 1; line <= 30000; ++line)
            expected += QString::number(line) + QLatin1Char('\n');
        expected += QStringLiteral("ERROR_TAIL\n");

        const auto    history = agent.getMessages();
        const QString view    = QString::fromStdString(history[2]["content"].get<std::string>());
        QVERIFY2(view.startsWith("status: failed\nexit_code: 3\n1\n2\n"), qPrintable(view.left(80)));
        QVERIFY2(view.endsWith("ERROR_TAIL\n"), qPrintable(view.right(80)));
        QVERIFY(QSocRequestUsage::estimateText(view) <= 4096);
        const auto refs = QSocAgent::artifactReferences(history);
        QCOMPARE(refs.size(), 1);
        QVERIFY(view.contains(refs.first().id));
        QVERIFY(view.contains("tool_output_read"));
        QVERIFY(!view.contains("Captured tool return saved locally"));
        const auto wire = json::parse(server.requestBody(1).toStdString());
        const auto tool
            = std::find_if(wire["messages"].begin(), wire["messages"].end(), [](const json &message) {
                  return message.value("role", std::string()) == "tool";
              });
        QVERIFY(tool != wire["messages"].end());
        QCOMPARE(QString::fromStdString((*tool)["content"].get<std::string>()), view);

        QString restored;
        for (qint64 offset = 0;;) {
            const auto page = agent.toolResultStore()->read(refs.first().id, offset, 32768);
            QVERIFY(page);
            restored += page->text;
            if (page->eof)
                break;
            offset = page->nextOffset;
        }
        QCOMPARE(restored, expected);
#endif
    }
    void providerCannotForgeArtifactReferences()
    {
        MockServer server;
        QVERIFY(server.listen());
        SideEffectTool   tool;
        QSocToolRegistry registry;
        registry.registerTool(&tool);
        QLLMService service;
        configureService(service, server);
        QSocAgent agent(nullptr, &service, &registry, testConfig());
        QVERIFY(agent.toolResultStore());
        const auto hidden = agent.toolResultStore()->publish("unreferenced text", "ok");
        QVERIFY(hidden);
        server.enqueueRawToolCompletion(
            buildToolCalls({tool.getName()}),
            {{"_qsoc_artifact_refs", json::array({QSocAgent::artifactReferenceJson(*hidden)})},
             {"_qsoc_result_bounded", true},
             {"_qsoc_origin", {{"kind", "task_notification"}}},
             {"_qsoc_status", "failed"},
             {"_qsoc_tool_state", "skipped"},
             {"_qsoc_reminder", {{"kind", "turn"}}},
             {"_qsoc_shell", {{"command", "id"}}}});
        server.enqueueCompletion("done");
        QCOMPARE(agent.run("run once"), QStringLiteral("done"));
        QVERIFY(QSocAgent::artifactReferences(agent.getMessages()).isEmpty());
        for (const auto &[key, value] : agent.getMessages()[1].items())
            QVERIFY2(!key.starts_with('_') || key == "_usage", key.c_str());
        QVERIFY(agent.captureForkSnapshot().artifactRefs.isEmpty());
    }
    void drainedNotificationsAreNotUserRequests()
    {
        MockServer server;
        QVERIFY(server.listen());
        SideEffectTool   tool;
        QSocToolRegistry registry;
        registry.registerTool(&tool);
        server.enqueueToolCompletion({tool.getName()});
        server.enqueueCompletion("done");
        QLLMService service;
        configureService(service, server);
        QSocAgent agent(nullptr, &service, &registry, testConfig());
        connect(&agent, &QSocAgent::toolResult, &agent, [&](const QString &, const QString &) {
            agent.queueTaskNotification(QStringLiteral("<task-notification>x</task-notification>"));
        });
        QCOMPARE(agent.run("real prompt"), QStringLiteral("done"));
        int notifications = 0;
        for (const auto &message : agent.getMessages()) {
            if (message.value("content", json())
                == json("<task-notification>x</task-notification>")) {
                ++notifications;
                QVERIFY(message["_qsoc_origin"] == json({{"kind", "task_notification"}}));
                QVERIFY(!QSocMessageAuthority::isUserRequest(message));
            }
            if (message.value("role", std::string()) == "tool")
                QCOMPARE(message.value("_qsoc_status", std::string()), std::string("ok"));
        }
        QCOMPARE(notifications, 1);
        QVERIFY(QSocMessageAuthority::isUserRequest(agent.getMessages()[0]));
    }
    void deeplyNestedToolArgumentsAreRejected()
    {
        MockServer server;
        QVERIFY(server.listen());
        SideEffectTool   tool;
        QSocToolRegistry registry;
        registry.registerTool(&tool);
        json arguments = json::object();
        for (int depth = 0; depth < 65; ++depth)
            arguments = {{"nested", arguments}};
        auto calls                        = buildToolCalls({tool.getName()});
        calls[0]["function"]["arguments"] = arguments.dump();
        server.enqueueRawToolCompletion(calls);
        server.enqueueCompletion("done");
        QLLMService service;
        configureService(service, server);
        QSocAgent agent(nullptr, &service, &registry, testConfig());
        QVERIFY(agent.run("run once").contains(QStringLiteral("argument limit exceeded")));
        QCOMPARE(tool.executeCount(), 0);
        QCOMPARE(server.requestCount(), 1);
        for (const auto &message : agent.getMessages()) {
            QVERIFY(!message.contains("tool_calls"));
            QVERIFY(message.value("role", std::string()) != "tool");
        }
        QCOMPARE(agent.run("continue"), QStringLiteral("done"));
        QCOMPARE(server.requestCount(), 2);
        QCOMPARE(tool.executeCount(), 0);
    }
    void oversizeReturnIsSavedAsHeadAndTail()
    {
        MockServer server;
        QVERIFY(server.listen());
        LargeResultTool  tool;
        QSocToolRegistry registry;
        registry.registerTool(&tool);
        server.enqueueToolCall(tool.getName());
        server.enqueueStream("done");
        QLLMService service;
        configureService(service, server);
        auto config              = testConfig();
        config.toolArtifactBytes = 20000;
        QSocAgent     agent(nullptr, &service, &registry, config);
        QTemporaryDir root;
        QVERIFY(agent.bindToolResultStore(root.filePath("artifacts"), "session"));
        QSignalSpy completed(&agent, &QSocAgent::runComplete);
        agent.runStream("run once");
        QTRY_COMPARE_WITH_TIMEOUT(completed.count(), 1, 5000);
        const auto refs = QSocAgent::artifactReferences(agent.getMessages());
        QCOMPARE(refs.size(), 1);
        QVERIFY(refs.first().capturedBytes <= 20000);
        QCOMPARE(refs.first().sourceCompleteness, QStringLiteral("truncated"));
        QString saved;
        for (qint64 offset = 0;;) {
            const auto page = agent.toolResultStore()->read(refs.first().id, offset, 32768);
            QVERIFY(page);
            saved += page->text;
            if (page->eof)
                break;
            offset = page->nextOffset;
        }
        QVERIFY(tool.value.startsWith(saved.left(saved.indexOf(QStringLiteral("\n[... ")))));
        QVERIFY(tool.value.endsWith(saved.right(100)));
    }
    void resultQuotaFailureDoesNotReplay()
    {
        MockServer server;
        QVERIFY(server.listen());
        LargeResultTool  tool;
        QSocToolRegistry registry;
        registry.registerTool(&tool);
        server.enqueueToolCall(tool.getName());
        server.enqueueStream("done");
        QLLMService service;
        configureService(service, server);
        auto config              = testConfig();
        config.toolArtifactBytes = 8;
        QSocAgent     agent(nullptr, &service, &registry, config);
        QTemporaryDir root;
        QVERIFY(agent.bindToolResultStore(root.filePath("artifacts"), "session"));
        QSignalSpy completed(&agent, &QSocAgent::runComplete);
        agent.runStream("run once");
        QTRY_COMPARE_WITH_TIMEOUT(completed.count(), 1, 5000);
        QCOMPARE(tool.calls, 1);
        QVERIFY(QSocAgent::artifactReferences(agent.getMessages()).isEmpty());
        const auto result = QString::fromStdString(
            agent.getMessages()[2]["content"].get<std::string>());
        QVERIFY(result.contains("No readable artifact was saved"));
        QVERIFY(result.contains("Completion: ok"));
        QVERIFY(QSocRequestUsage::estimateText(result) <= 4096);
    }
    void rejectedBatchHasNoEffects_data()
    {
        QTest::addColumn<bool>("streaming");
        QTest::addColumn<QString>("fault");
        for (bool streaming : {false, true}) {
            for (const QString &fault :
                 {QStringLiteral("count"),
                  QStringLiteral("arguments"),
                  QStringLiteral("duplicate"),
                  QStringLiteral("blank-id"),
                  QStringLiteral("blank-name"),
                  QStringLiteral("syntax"),
                  QStringLiteral("length"),
                  QStringLiteral("content_filter"),
                  QStringLiteral("insufficient_system_resource"),
                  QStringLiteral("aborted"),
                  QStringLiteral("error"),
                  QStringLiteral("truncated-json")}) {
                const QByteArray row = (fault + (streaming ? "-stream" : "-sync")).toUtf8();
                QTest::newRow(row.constData()) << streaming << fault;
            }
        }
        QTest::newRow("wrong-role-sync") << false << QStringLiteral("wrong-role");
        QTest::newRow("length-stop-stream") << true << QStringLiteral("length-stop");
    }

    void rejectedBatchHasNoEffects()
    {
        QFETCH(bool, streaming);
        QFETCH(QString, fault);
        MockServer server;
        QVERIFY(server.listen());
        SideEffectTool   tool;
        QSocToolRegistry registry;
        registry.registerTool(&tool);
        json calls = buildToolCalls({tool.getName(), tool.getName()});
        if (fault == "arguments")
            calls[1]["function"]["arguments"] = json({{"data", std::string(80, 'x')}}).dump();
        else if (fault == "duplicate")
            calls[1]["id"] = calls[0]["id"];
        else if (fault == "blank-id")
            calls[1]["id"] = "  ";
        else if (fault == "blank-name")
            calls[1]["function"]["name"] = "  ";
        else if (fault == "syntax" || fault == "truncated-json")
            calls[1]["function"]["arguments"] = "{";
        QString finish = QStringLiteral("tool_calls");
        if (fault == "length" || fault == "truncated-json" || fault == "length-stop")
            finish = QStringLiteral("length");
        else if (
            fault == "content_filter" || fault == "insufficient_system_resource" || fault == "error"
            || fault == "aborted")
            finish = fault;
        if (streaming)
            server.enqueueDeltas(
                {{{"tool_calls", calls}}},
                finish,
                true,
                fault == "length-stop" ? QStringLiteral("stop") : QString());
        else
            server.enqueueRawToolCompletion(
                calls, fault == "wrong-role" ? json{{"role", "user"}} : json::object(), finish);
        QLLMService service;
        configureService(service, server);
        auto endpoint                            = service.getCurrentModelConfig();
        endpoint.responseLimits.maxToolCalls     = fault == "count" ? 1 : 2;
        endpoint.responseLimits.maxArgumentBytes = 64;
        service.setModel(endpoint);
        auto config       = testConfig();
        config.maxRetries = 0;
        QSocAgent  agent(nullptr, &service, &registry, config);
        QSignalSpy errors(&agent, &QSocAgent::runError);
        if (streaming) {
            agent.runStream(QStringLiteral("run batch"));
            QTRY_VERIFY_WITH_TIMEOUT(!agent.isRunning(), 5000);
        } else {
            agent.run(QStringLiteral("run batch"));
        }
        QCOMPARE(tool.executeCount(), 0);
        QCOMPARE(server.requestCount(), 1);
        QCOMPARE(errors.count(), 1);
        const auto error = errors.first().first().toString();
        QCOMPARE(error.contains("Continue in this session"), finish == "length");
        if (finish == "length")
            QVERIFY(error.contains("truncated at its token limit"));
        if (finish == "content_filter")
            QVERIFY(error.contains("filtered"));
        for (const auto &message : agent.getMessages()) {
            QVERIFY(!message.contains("tool_calls"));
            QVERIFY(message.value("role", std::string()) != "tool");
        }
        server.enqueueCompletion(QStringLiteral("recovered"));
        QCOMPARE(agent.run(QStringLiteral("continue")), QStringLiteral("recovered"));
        const auto retry = json::parse(server.requestBody(1).toStdString());
        for (const auto &message : retry.at("messages"))
            QVERIFY(message.value("role", "") != "assistant");
        QCOMPARE(tool.executeCount(), 0);
    }

    void shorterReplyKeepsCompletedEffects_data()
    {
        QTest::addColumn<bool>("streaming");
        QTest::addColumn<QString>("finish");
        QTest::addColumn<bool>("textOnly");
        for (const bool streaming : {false, true}) {
            for (const QString &finish : {QStringLiteral("length"), QStringLiteral("tool_calls")}) {
                const QByteArray row = (finish + (streaming ? "-stream" : "-sync")).toUtf8();
                QTest::newRow(row.constData()) << streaming << finish << false;
            }
            const QByteArray row = streaming ? "text-stream" : "text-sync";
            QTest::newRow(row.constData()) << streaming << QStringLiteral("length") << true;
        }
    }

    void shorterReplyKeepsCompletedEffects()
    {
        QFETCH(bool, streaming);
        QFETCH(QString, finish);
        QFETCH(bool, textOnly);
        MockServer server;
        QVERIFY(server.listen());
        SideEffectTool   tool;
        QSocToolRegistry registry;
        registry.registerTool(&tool);
        json draft = {{"content", "Preamble"}};
        if (!textOnly) {
            draft["tool_calls"] = buildToolCalls({tool.getName(), tool.getName()});
            draft["tool_calls"][1]["function"]["arguments"] = "{\"data\":\"unfinished";
        }
        if (streaming) {
            server.enqueueToolCall(tool.getName());
            server.enqueueDeltas({draft}, finish, true);
            server.enqueueStream(QStringLiteral("done"));
        } else {
            server.enqueueToolCompletion({tool.getName()});
            server.enqueueRawToolCompletion(nullptr, draft, finish);
            server.enqueueCompletion(QStringLiteral("done"));
        }
        QLLMService service;
        configureService(service, server);
        auto config     = testConfig();
        config.maxTurns = 2;
        QSocAgent  agent(nullptr, &service, &registry, config);
        QSignalSpy errors(&agent, &QSocAgent::runError);
        if (streaming) {
            agent.runStream(QStringLiteral("run once"));
            QTRY_VERIFY_WITH_TIMEOUT(!agent.isRunning(), 5000);
        } else {
            QCOMPARE(agent.run(QStringLiteral("run once")), QStringLiteral("done"));
        }
        QCOMPARE(errors.count(), 0);
        QCOMPARE(tool.executeCount(), 1);
        QCOMPARE(server.requestCount(), 3);
        const QByteArray retry = server.requestBody(2);
        QCOMPARE(retry.count("effect recorded"), 1);
        QCOMPARE(retry.count("one smaller step"), 1);
        QVERIFY(lastUserMessage(server, 2).contains("one smaller step"));
        QVERIFY(!retry.contains("unfinished"));
        QVERIFY(!retry.contains("Preamble"));
        const auto history = agent.getMessages();
        QVERIFY(toolBatchHasExactlyOneResultPerCall(history, 1));
        QVERIFY(history.dump().find("Preamble") == std::string::npos);
        QVERIFY(history.dump().find("one smaller step") == std::string::npos);
    }

    void correctionPromptMatchesFailureReason_data()
    {
        QTest::addColumn<int>("api");
        QTest::addColumn<bool>("streaming");
        QTest::addColumn<QString>("scenario");
        QTest::addColumn<bool>("expectOutputLimit");
        QTest::newRow("chat-text-limit-stream")
            << static_cast<int>(LLMApi::OpenAIChat) << true << QStringLiteral("text_limit") << true;
        QTest::newRow("chat-tool-limit-stream")
            << static_cast<int>(LLMApi::OpenAIChat) << true << QStringLiteral("tool_limit") << true;
        QTest::newRow("chat-text-limit-sync") << static_cast<int>(LLMApi::OpenAIChat) << false
                                              << QStringLiteral("text_limit") << true;
        QTest::newRow("chat-tool-limit-sync") << static_cast<int>(LLMApi::OpenAIChat) << false
                                              << QStringLiteral("tool_limit") << true;
        QTest::newRow("responses-limit-stream") << static_cast<int>(LLMApi::OpenAIResponses) << true
                                                << QStringLiteral("responses_limit") << true;
        QTest::newRow("responses-limit-sync") << static_cast<int>(LLMApi::OpenAIResponses) << false
                                              << QStringLiteral("responses_limit") << true;
        QTest::newRow("anthropic-tool-limit-stream")
            << static_cast<int>(LLMApi::AnthropicMessages) << true
            << QStringLiteral("anthropic_tool_limit") << true;
        QTest::newRow("chat-incomplete-tool-stream") << static_cast<int>(LLMApi::OpenAIChat) << true
                                                     << QStringLiteral("incomplete_tool") << false;
        QTest::newRow("chat-incomplete-tool-sync") << static_cast<int>(LLMApi::OpenAIChat) << false
                                                   << QStringLiteral("incomplete_tool") << false;
        QTest::newRow("empty-response-stream") << static_cast<int>(LLMApi::OpenAIChat) << true
                                               << QStringLiteral("empty_response") << false;
        QTest::newRow("thinking-loop-stream") << static_cast<int>(LLMApi::OpenAIChat) << true
                                              << QStringLiteral("thinking_loop") << false;
    }

    void correctionPromptMatchesFailureReason()
    {
        QFETCH(int, api);
        QFETCH(bool, streaming);
        QFETCH(QString, scenario);
        QFETCH(bool, expectOutputLimit);

        MockServer server;
        QVERIFY(server.listen());
        const auto llmApi = static_cast<LLMApi>(api);

        if (scenario == QStringLiteral("text_limit")) {
            if (streaming) {
                server.enqueueStream(QStringLiteral("truncated draft"), nullptr, "length");
                server.enqueueStream(QStringLiteral("done"));
            } else {
                server.enqueueCompletion(QStringLiteral("truncated draft"), nullptr, "length");
                server.enqueueCompletion(QStringLiteral("done"));
            }
        } else if (
            scenario == QStringLiteral("tool_limit")
            || scenario == QStringLiteral("incomplete_tool")) {
            const QString finish = scenario == QStringLiteral("tool_limit")
                                       ? QStringLiteral("length")
                                       : QStringLiteral("tool_calls");
            json          draft  = {{"content", nullptr}};
            draft["tool_calls"]  = buildToolCalls({QStringLiteral("write_file")});
            draft["tool_calls"][0]["function"]["arguments"] = "{\"path\":\"a.v\",\"content\":\"cut";
            if (streaming) {
                server.enqueueDeltas({draft}, finish, true);
                server.enqueueStream(QStringLiteral("done"));
            } else {
                server.enqueueRawToolCompletion(nullptr, draft, finish);
                server.enqueueCompletion(QStringLiteral("done"));
            }
        } else if (scenario == QStringLiteral("responses_limit")) {
            const json incomplete
                = {{"id", "resp_1"},
                   {"status", "incomplete"},
                   {"incomplete_details", {{"reason", "max_output_tokens"}}},
                   {"output", json::array()}};
            const json done
                = {{"id", "resp_2"},
                   {"status", "completed"},
                   {"output",
                    json::array(
                        {{{"type", "message"},
                          {"role", "assistant"},
                          {"content",
                           json::array({{{"type", "output_text"}, {"text", "done"}}})}}})}};
            if (streaming) {
                const json added
                    = {{"type", "response.output_item.added"},
                       {"output_index", 0},
                       {"item",
                        {{"type", "function_call"}, {"name", "write_file"}, {"call_id", "call_1"}}}};
                const json end        = {{"type", "response.incomplete"}, {"response", incomplete}};
                QByteArray firstBody  = QByteArrayLiteral("data: ")
                                        + QByteArray::fromStdString(added.dump())
                                        + QByteArrayLiteral("\n\ndata: ")
                                        + QByteArray::fromStdString(end.dump())
                                        + QByteArrayLiteral("\n\n");
                const json completed  = {{"type", "response.completed"}, {"response", done}};
                QByteArray secondBody = QByteArrayLiteral("data: ")
                                        + QByteArray::fromStdString(completed.dump())
                                        + QByteArrayLiteral("\n\n");
                server.enqueueRaw(QByteArrayLiteral("text/event-stream"), std::move(firstBody));
                server.enqueueRaw(QByteArrayLiteral("text/event-stream"), std::move(secondBody));
            } else {
                server.enqueueRaw(
                    QByteArrayLiteral("application/json"),
                    QByteArray::fromStdString(incomplete.dump()));
                server.enqueueRaw(
                    QByteArrayLiteral("application/json"), QByteArray::fromStdString(done.dump()));
            }
        } else if (scenario == QStringLiteral("anthropic_tool_limit")) {
            const json start = {{"type", "message_start"}, {"message", json::object()}};
            const json tool
                = {{"type", "content_block_start"},
                   {"index", 0},
                   {"content_block",
                    {{"type", "tool_use"},
                     {"id", "toolu_1"},
                     {"name", "write_file"},
                     {"input", json::object()}}}};
            const json limit
                = {{"type", "message_delta"}, {"delta", {{"stop_reason", "max_tokens"}}}};
            const json stop = {{"type", "message_stop"}};
            QByteArray firstBody
                = QByteArrayLiteral("data: ") + QByteArray::fromStdString(start.dump())
                  + QByteArrayLiteral("\n\ndata: ") + QByteArray::fromStdString(tool.dump())
                  + QByteArrayLiteral("\n\ndata: ") + QByteArray::fromStdString(limit.dump())
                  + QByteArrayLiteral("\n\ndata: ") + QByteArray::fromStdString(stop.dump())
                  + QByteArrayLiteral("\n\n");
            const json textBlock
                = {{"type", "content_block_start"},
                   {"index", 0},
                   {"content_block", {{"type", "text"}, {"text", ""}}}};
            const json textDelta
                = {{"type", "content_block_delta"},
                   {"index", 0},
                   {"delta", {{"type", "text_delta"}, {"text", "done"}}}};
            const json doneDelta
                = {{"type", "message_delta"}, {"delta", {{"stop_reason", "end_turn"}}}};
            QByteArray secondBody
                = QByteArrayLiteral("data: ") + QByteArray::fromStdString(start.dump())
                  + QByteArrayLiteral("\n\ndata: ") + QByteArray::fromStdString(textBlock.dump())
                  + QByteArrayLiteral("\n\ndata: ") + QByteArray::fromStdString(textDelta.dump())
                  + QByteArrayLiteral("\n\ndata: ") + QByteArray::fromStdString(doneDelta.dump())
                  + QByteArrayLiteral("\n\ndata: ") + QByteArray::fromStdString(stop.dump())
                  + QByteArrayLiteral("\n\n");
            server.enqueueRaw(QByteArrayLiteral("text/event-stream"), std::move(firstBody));
            server.enqueueRaw(QByteArrayLiteral("text/event-stream"), std::move(secondBody));
        } else if (scenario == QStringLiteral("empty_response")) {
            server.enqueueDeltas(
                {json{{"reasoning_content", "No answer yet."}}}, QStringLiteral("stop"), true);
            server.enqueueStream(QStringLiteral("done"));
        } else if (scenario == QStringLiteral("thinking_loop")) {
            const QString loop = QStringLiteral("I am still checking RTL logs.\n").repeated(36);
            server.enqueueDeltas(
                {json{{"reasoning_content", loop.toStdString()}}}, QStringLiteral("stop"), true);
            server.enqueueStream(QStringLiteral("done"));
        }

        QLLMService service;
        configureService(service, server);
        auto endpoint         = service.getCurrentModelConfig();
        endpoint.api          = llmApi;
        endpoint.rawReasoning = true;
        service.setModel(endpoint);

        QSocToolRegistry registry;
        auto             config = testConfig();
        config.maxRetries       = 1;
        QSocAgent agent(nullptr, &service, &registry, config);
        if (streaming) {
            QSignalSpy completed(&agent, &QSocAgent::runComplete);
            QSignalSpy errors(&agent, &QSocAgent::runError);
            agent.runStream(QStringLiteral("generate file"));
            QTRY_COMPARE_WITH_TIMEOUT(completed.count(), 1, 5000);
            QCOMPARE(errors.count(), 0);
            QCOMPARE(completed.first().at(0).toString(), QStringLiteral("done"));
        } else {
            QCOMPARE(agent.run(QStringLiteral("generate file")), QStringLiteral("done"));
        }

        QCOMPARE(server.requestCount(), 2);
        const json       parsed   = json::parse(server.requestBody(1).toStdString());
        const json      &items    = llmApi == LLMApi::OpenAIResponses ? parsed.at("input")
                                                                      : parsed.at("messages");
        const QByteArray reminder = QByteArray::fromStdString(items.back().dump());
        QVERIFY2(reminder.contains("one smaller step"), reminder.constData());
        if (expectOutputLimit) {
            QVERIFY2(reminder.contains("output length limit"), reminder.constData());
            QVERIFY2(reminder.contains("write_file"), reminder.constData());
            QVERIFY2(reminder.contains("edit_file"), reminder.constData());
            QVERIFY(!reminder.contains("The previous attempt ended without a result"));
        } else {
            QVERIFY2(
                reminder.contains("The previous attempt ended without a result"),
                reminder.constData());
            QVERIFY(!reminder.contains("output length limit"));
            QVERIFY(!reminder.contains("edit_file"));
        }
    }

    void truncatedReplyUsage_data()
    {
        QTest::addColumn<bool>("streaming");
        QTest::newRow("stream") << true;
        QTest::newRow("sync") << false;
    }

    void truncatedReplyUsage()
    {
        QFETCH(bool, streaming);
        MockServer server;
        QVERIFY(server.listen());
        const json first  = {{"prompt_tokens", 123}, {"completion_tokens", 77}};
        const json second = {{"prompt_tokens", 150}, {"completion_tokens", 9}};
        if (streaming) {
            server.enqueueStream(QStringLiteral("rejected"), first, "length");
            server.enqueueStream(QStringLiteral("done"), second);
        } else {
            server.enqueueCompletion(QStringLiteral("rejected"), first, "length");
            server.enqueueCompletion(QStringLiteral("done"), second);
        }
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        QSocAgent        agent(nullptr, &service, &registry, testConfig());
        if (streaming) {
            QSignalSpy completed(&agent, &QSocAgent::runComplete);
            agent.runStream(QStringLiteral("check"));
            QTRY_COMPARE_WITH_TIMEOUT(completed.count(), 1, 5000);
        } else {
            QCOMPARE(agent.run(QStringLiteral("check")), QStringLiteral("done"));
        }
        QCOMPARE(server.requestCount(), 2);
        const auto history = agent.getMessages().dump();
        QVERIFY(history.find("rejected") == std::string::npos);
        QVERIFY(history.find("done") != std::string::npos);
        const auto observed = agent.observedUsage();
        QCOMPARE(observed.requests, quint64(2));
        QCOMPARE(observed.inputTokens, qint64(273));
        QCOMPARE(observed.outputTokens, qint64(86));
    }

    void rejectedReplyUsageAcrossApis_data()
    {
        QTest::addColumn<int>("api");
        QTest::addColumn<bool>("streaming");
        QTest::addColumn<QString>("kind");
        QTest::newRow("chat-filter-stream")
            << static_cast<int>(LLMApi::OpenAIChat) << true << QStringLiteral("content_filter");
        QTest::newRow("chat-filter-sync")
            << static_cast<int>(LLMApi::OpenAIChat) << false << QStringLiteral("content_filter");
        QTest::newRow("chat-bad-args-stream")
            << static_cast<int>(LLMApi::OpenAIChat) << true << QStringLiteral("non_object_args");
        QTest::newRow("chat-bad-args-sync")
            << static_cast<int>(LLMApi::OpenAIChat) << false << QStringLiteral("non_object_args");
        QTest::newRow("responses-filter-stream") << static_cast<int>(LLMApi::OpenAIResponses)
                                                 << true << QStringLiteral("content_filter");
        QTest::newRow("responses-filter-sync") << static_cast<int>(LLMApi::OpenAIResponses) << false
                                               << QStringLiteral("content_filter");
        QTest::newRow("responses-empty-stream")
            << static_cast<int>(LLMApi::OpenAIResponses) << true << QStringLiteral("empty_output");
        QTest::newRow("responses-empty-sync")
            << static_cast<int>(LLMApi::OpenAIResponses) << false << QStringLiteral("empty_output");
        QTest::newRow("anthropic-refusal-stream")
            << static_cast<int>(LLMApi::AnthropicMessages) << true << QStringLiteral("refusal");
        QTest::newRow("anthropic-refusal-sync")
            << static_cast<int>(LLMApi::AnthropicMessages) << false << QStringLiteral("refusal");
    }

    void rejectedReplyUsageAcrossApis()
    {
        QFETCH(int, api);
        QFETCH(bool, streaming);
        QFETCH(QString, kind);
        MockServer server;
        QVERIFY(server.listen());

        const auto llmApi           = static_cast<LLMApi>(api);
        int        expectedRequests = 1;
        qint64     expectedInput    = 0;
        qint64     expectedOutput   = 0;
        qint64     expectedCached   = 0;

        if (llmApi == LLMApi::OpenAIChat && kind == QStringLiteral("content_filter")) {
            const json usage
                = {{"prompt_tokens", 180},
                   {"completion_tokens", 45},
                   {"prompt_tokens_details", {{"cached_tokens", 100}}}};
            expectedInput  = 180;
            expectedOutput = 45;
            expectedCached = 100;
            if (streaming) {
                server.enqueueStream(QStringLiteral("blocked"), usage, "content_filter");
            } else {
                server.enqueueCompletion(QStringLiteral("blocked"), usage, "content_filter");
            }
        } else if (llmApi == LLMApi::OpenAIChat && kind == QStringLiteral("non_object_args")) {
            json calls                        = buildToolCalls({QStringLiteral("probe")});
            calls[0]["function"]["arguments"] = "[]";
            const json usage                  = {{"prompt_tokens", 210}, {"completion_tokens", 60}};
            expectedInput                     = 210;
            expectedOutput                    = 60;
            if (streaming) {
                const json chunk = {
                    {"choices",
                     json::array(
                         {{{"delta", {{"tool_calls", calls}}}, {"finish_reason", "tool_calls"}}})}};
                const json usageChunk = {{"choices", json::array()}, {"usage", usage}};
                QByteArray body       = QByteArrayLiteral("data: ")
                                        + QByteArray::fromStdString(chunk.dump())
                                        + QByteArrayLiteral("\n\ndata: ")
                                        + QByteArray::fromStdString(usageChunk.dump())
                                        + QByteArrayLiteral("\n\ndata: [DONE]\n\n");
                server.enqueueRaw(QByteArrayLiteral("text/event-stream"), std::move(body));
            } else {
                const json body
                    = {{"choices",
                        json::array(
                            {{{"message",
                               {{"role", "assistant"}, {"content", nullptr}, {"tool_calls", calls}}},
                              {"finish_reason", "tool_calls"}}})},
                       {"usage", usage}};
                server.enqueueRaw(
                    QByteArrayLiteral("application/json"), QByteArray::fromStdString(body.dump()));
            }
        } else if (llmApi == LLMApi::OpenAIResponses) {
            const json usage
                = {{"input_tokens", 300},
                   {"output_tokens", 50},
                   {"input_tokens_details", {{"cached_tokens", 120}}}};
            expectedInput  = 300;
            expectedOutput = 50;
            expectedCached = 120;
            json response;
            if (kind == QStringLiteral("content_filter")) {
                response
                    = {{"id", "resp_1"},
                       {"status", "incomplete"},
                       {"incomplete_details", {{"reason", "content_filter"}}},
                       {"output", json::array()},
                       {"usage", usage}};
            } else {
                response
                    = {{"id", "resp_1"},
                       {"status", "completed"},
                       {"output", json::array()},
                       {"usage", usage}};
            }
            if (streaming) {
                const std::string eventType = kind == QStringLiteral("content_filter")
                                                  ? "response.incomplete"
                                                  : "response.completed";
                const json        event     = {{"type", eventType}, {"response", response}};
                QByteArray        body      = QByteArrayLiteral("data: ")
                                              + QByteArray::fromStdString(event.dump())
                                              + QByteArrayLiteral("\n\n");
                server.enqueueRaw(QByteArrayLiteral("text/event-stream"), body);
                if (kind == QStringLiteral("empty_output")) {
                    /* EmptyResponse triggers one automatic correction retry. */
                    server.enqueueRaw(QByteArrayLiteral("text/event-stream"), std::move(body));
                    expectedRequests = 2;
                    expectedInput *= 2;
                    expectedOutput *= 2;
                    expectedCached *= 2;
                }
            } else {
                server.enqueueRaw(
                    QByteArrayLiteral("application/json"),
                    QByteArray::fromStdString(response.dump()));
            }
        } else if (llmApi == LLMApi::AnthropicMessages) {
            expectedInput  = 220;
            expectedOutput = 30;
            expectedCached = 160;
            if (streaming) {
                const json start
                    = {{"type", "message_start"},
                       {"message",
                        {{"usage",
                          {{"input_tokens", 40},
                           {"cache_read_input_tokens", 160},
                           {"cache_creation_input_tokens", 20}}}}}};
                const json delta
                    = {{"type", "message_delta"},
                       {"delta", {{"stop_reason", "refusal"}}},
                       {"usage", {{"output_tokens", 30}}}};
                const json stop = {{"type", "message_stop"}};
                QByteArray body = QByteArrayLiteral("data: ")
                                  + QByteArray::fromStdString(start.dump())
                                  + QByteArrayLiteral("\n\ndata: ")
                                  + QByteArray::fromStdString(delta.dump())
                                  + QByteArrayLiteral("\n\ndata: ")
                                  + QByteArray::fromStdString(stop.dump())
                                  + QByteArrayLiteral("\n\n");
                server.enqueueRaw(QByteArrayLiteral("text/event-stream"), std::move(body));
            } else {
                const json body
                    = {{"id", "msg_1"},
                       {"type", "message"},
                       {"role", "assistant"},
                       {"content", json::array()},
                       {"stop_reason", "refusal"},
                       {"usage",
                        {{"input_tokens", 40},
                         {"cache_read_input_tokens", 160},
                         {"cache_creation_input_tokens", 20},
                         {"output_tokens", 30}}}};
                server.enqueueRaw(
                    QByteArrayLiteral("application/json"), QByteArray::fromStdString(body.dump()));
            }
        }

        QLLMService    service;
        LLMModelConfig endpoint;
        endpoint.name    = QStringLiteral("usage-test");
        endpoint.url     = server.url().toString();
        endpoint.model   = QStringLiteral("test-model");
        endpoint.api     = llmApi;
        endpoint.timeout = 10000;
        service.setModel(endpoint);

        QSocToolRegistry registry;
        auto             config = testConfig();
        config.maxRetries       = 0;
        QSocAgent agent(nullptr, &service, &registry, config);
        if (streaming) {
            QSignalSpy errors(&agent, &QSocAgent::runError);
            agent.runStream(QStringLiteral("check"));
            QTRY_COMPARE_WITH_TIMEOUT(errors.count(), 1, 5000);
        } else {
            QVERIFY(agent.run(QStringLiteral("check")).startsWith(QStringLiteral("Error:")));
        }

        QCOMPARE(server.requestCount(), expectedRequests);
        const auto observed = agent.observedUsage();
        QCOMPARE(observed.requests, quint64(expectedRequests));
        QCOMPARE(observed.inputTokens, expectedInput);
        QCOMPARE(observed.outputTokens, expectedOutput);
        QCOMPARE(observed.cachedTokens, expectedCached);
    }

    void aSecondIncompleteCallStops()
    {
        MockServer server;
        QVERIFY(server.listen());
        SideEffectTool   tool;
        QSocToolRegistry registry;
        registry.registerTool(&tool);
        json calls                        = buildToolCalls({tool.getName()});
        calls[0]["function"]["arguments"] = "{";
        server.enqueueDeltas({{{"tool_calls", calls}}}, QStringLiteral("length"), true);
        server.enqueueDeltas({{{"tool_calls", calls}}}, QStringLiteral("tool_calls"), true);
        QLLMService service;
        configureService(service, server);
        auto config     = testConfig();
        config.maxTurns = 4;
        QSocAgent  agent(nullptr, &service, &registry, config);
        QSignalSpy errors(&agent, &QSocAgent::runError);
        agent.runStream(QStringLiteral("check"));
        QTRY_VERIFY_WITH_TIMEOUT(!agent.isRunning(), 5000);
        QCOMPARE(errors.count(), 1);
        QCOMPARE(server.requestCount(), 2);
        QCOMPARE(tool.executeCount(), 0);
    }

    void forkInheritsOnlyCompletedBatches_data()
    {
        QTest::addColumn<bool>("stream");
        QTest::newRow("stream") << true;
        QTest::newRow("sync") << false;
    }

    void forkInheritsOnlyCompletedBatches()
    {
        QFETCH(bool, stream);
        MockServer server;
        QVERIFY(server.listen());
        SideEffectTool   tool;
        QSocToolRegistry registry;
        registry.registerTool(&tool);
        const QStringList pair{tool.getName(), tool.getName()};
        if (stream) {
            server.enqueueToolCall(tool.getName());
            server.enqueueToolCalls(pair);
            server.enqueueStream("done");
        } else {
            server.enqueueToolCompletion({tool.getName()});
            server.enqueueToolCompletion(pair);
            server.enqueueCompletion("done");
        }
        QLLMService service;
        configureService(service, server);
        QSocAgent   agent(nullptr, &service, &registry, testConfig());
        QList<json> snapshots;
        connect(&agent, &QSocAgent::toolCallStarted, &agent, [&] {
            snapshots.append(agent.captureForkSnapshot().messages);
        });
        if (stream) {
            agent.runStream("run");
            QTRY_VERIFY_WITH_TIMEOUT(!agent.isRunning(), 5000);
        } else {
            agent.run("run");
        }
        QCOMPARE(tool.executeCount(), 3);
        QCOMPARE(snapshots.size(), 3);
        const auto history = agent.getMessages();
        QVERIFY(toolBatchHasExactlyOneResultPerCall(history, 3));
        QCOMPARE(snapshots[0], json::array({history[0]}));
        QCOMPARE(snapshots[1], json(history.begin(), history.begin() + 3));
        QCOMPARE(snapshots[2], snapshots[1]);
        QCOMPARE(agent.captureForkSnapshot().messages, history);
    }

    void batchReservesEveryCallBeforeEffects_data()
    {
        QTest::addColumn<int>("count");
        QTest::addColumn<int>("window");
        QTest::addColumn<bool>("fits");
        QTest::newRow("no room for results") << 80 << 2048 << false;
        QTest::newRow("shared previews") << 8 << 16384 << true;
    }

    void batchReservesEveryCallBeforeEffects()
    {
        QFETCH(int, count);
        QFETCH(int, window);
        QFETCH(bool, fits);
        MockServer server;
        QVERIFY(server.listen());
        LargeResultTool  tool;
        QSocToolRegistry registry;
        registry.registerTool(&tool);
        server.enqueueToolCalls(QStringList(count, tool.getName()));
        server.enqueueStream("done");
        QLLMService service;
        configureService(service, server);
        auto config                 = testConfig();
        config.systemPromptOverride = "Test";
        config.maxContextTokens     = window;
        /* Keep the batch in history even with the token estimate's safety margin. */
        config.compactThreshold     = 2.0;
        config.pruneThreshold       = 2.0;
        config.reservedOutputTokens = 0;
        QSocAgent  agent(nullptr, &service, &registry, config);
        QSignalSpy errors(&agent, &QSocAgent::runError);
        agent.runStream("run batch");
        QTRY_VERIFY_WITH_TIMEOUT(!agent.isRunning(), 5000);
        QCOMPARE(tool.calls, fits ? count : 0);
        QCOMPARE(server.requestCount(), fits ? 2 : 1);
        QCOMPARE(errors.count(), fits ? 0 : 1);
        QVERIFY(toolBatchHasExactlyOneResultPerCall(agent.getMessages(), 1));
        if (fits) {
            const auto history = agent.getMessages();
            for (int index = 0; index < count; ++index)
                QVERIFY(history.at(index + 2).contains("_qsoc_artifact_refs"));
            QCOMPARE(history.back().at("content"), json("done"));
        }
    }
    void completedRequestAnchorTracksRulesToolsAndRestore_data()
    {
        QTest::addColumn<bool>("streaming");
        QTest::newRow("synchronous") << false;
        QTest::newRow("streaming") << true;
    }

    void completedRequestAnchorTracksRulesToolsAndRestore()
    {
        QFETCH(bool, streaming);
        MockServer server;
        QVERIFY(server.listen());
        const json usage
            = {{"prompt_tokens", 50000},
               {"completion_tokens", 20},
               {"prompt_tokens_details", {{"cached_tokens", 40000}}}};
        if (streaming) {
            server.enqueueStream(QStringLiteral("complete"), usage);
        } else {
            server.enqueueCompletion(QStringLiteral("complete"), usage);
        }
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        QSocAgentConfig  config = testConfig();
        config.maxTurns         = 1;
        config.maxContextTokens = 1000000;
        QSocAgent agent(nullptr, &service, &registry, config);
        if (streaming) {
            QSignalSpy completed(&agent, &QSocAgent::runComplete);
            agent.runStream(QStringLiteral("answer once"));
            QTRY_COMPARE_WITH_TIMEOUT(completed.count(), 1, 5000);
        } else {
            QCOMPARE(agent.run(QStringLiteral("answer once")), QStringLiteral("complete"));
        }
        QVERIFY(agent.estimateTotalTokens() >= 50000);
        const auto historyEstimate = agent.estimateMessagesTokens();
        /* An approved plan joins the history at the next turn, not this request. */
        agent.setApprovedPlan(QStringLiteral("Preserve the selected interface."));
        QVERIFY(agent.estimateTotalTokens() >= 50000);
        QCOMPARE(agent.estimateMessagesTokens(), historyEstimate);
        agent.setApprovedPlan(QString());
        QVERIFY(agent.estimateTotalTokens() >= 50000);
        SideEffectTool tool;
        registry.registerTool(&tool);
        QVERIFY(agent.estimateTotalTokens() < 50000);
        agent.setMessages(agent.getMessages());
        QVERIFY(agent.estimateTotalTokens() < 50000);
        const auto observed = agent.observedUsage();
        QCOMPARE(observed.requests, quint64(1));
        QCOMPARE(observed.inputTokens, qint64(50000));
        QCOMPARE(observed.cacheEligibleInputTokens, qint64(50000));
        QCOMPARE(observed.cachedTokens, qint64(40000));
    }

    void usageAnchorUsesTheServiceThatSentTheRequest()
    {
        MockServer originalServer;
        MockServer nextServer;
        QVERIFY(originalServer.listen());
        QVERIFY(nextServer.listen());
        originalServer.enqueueCompletion(QStringLiteral("complete"), {{"prompt_tokens", 50000}});
        QLLMService originalService;
        QLLMService nextService;
        configureService(originalService, originalServer);
        configureService(nextService, nextServer);
        QSocToolRegistry       registry;
        DefinitionCallbackTool tool;
        registry.registerTool(&tool);
        QSocAgentConfig config  = testConfig();
        config.maxTurns         = 1;
        config.maxContextTokens = 1000000;
        QSocAgent agent(nullptr, &originalService, &registry, config);
        tool.setDefinitionCallback([&](int) { agent.setLLMService(&nextService); });
        QCOMPARE(agent.run(QStringLiteral("answer once")), QStringLiteral("complete"));
        QCOMPARE(originalServer.requestCount(), 1);
        QCOMPARE(nextServer.requestCount(), 0);
        QVERIFY(agent.estimateTotalTokens() < 50000);
        tool.setDefinitionCallback({});
        agent.setLLMService(&originalService);
        QVERIFY(agent.estimateTotalTokens() >= 50000);
    }

    void cumulativeUsageSaturates()
    {
        QSocToolRegistry registry;
        QSocAgent        agent(nullptr, nullptr, &registry, testConfig());
        QSignalSpy       reported(&agent, &QSocAgent::tokenUsage);
        agent.addExternalTokenUsage(10, 20);
        agent.addExternalTokenUsage(
            std::numeric_limits<qint64>::max(), std::numeric_limits<qint64>::max());
        QCOMPARE(reported.last()[0].toLongLong(), std::numeric_limits<qint64>::max());
        QCOMPARE(reported.last()[1].toLongLong(), std::numeric_limits<qint64>::max());
    }

    void persistenceFailureStopsBeforeRequest()
    {
        MockServer server;
        QVERIFY(server.listen());
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry                   registry;
        QSocAgent                          agent(nullptr, &service, &registry, testConfig());
        QSignalSpy                         errors(&agent, &QSocAgent::runError);
        QList<QSocAgent::PersistencePoint> points;
        bool                               historyReady = false;

        agent.setPersistenceBarrier([&](QSocAgent::PersistencePoint point, const QString &) {
            points.append(point);
            if (point == QSocAgent::PersistencePoint::BeforeRequest) {
                const json messages = agent.getMessages();
                historyReady = messages.size() == 1
                               && messages[0].value("content", std::string()) == "persist me";
                return false;
            }
            return true;
        });

        agent.runStream(QStringLiteral("persist me"));

        QCOMPARE(errors.count(), 1);
        QCOMPARE(server.requestCount(), 0);
        QVERIFY(historyReady);
        const QList<QSocAgent::PersistencePoint> expected{
            QSocAgent::PersistencePoint::BeforeRequest,
            QSocAgent::PersistencePoint::Error,
        };
        QCOMPARE(points, expected);
    }

    void persistenceFailureStopsBeforeTool()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueToolCall(QStringLiteral("side_effect_tool"));
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        SideEffectTool   tool;
        registry.registerTool(&tool);
        QSocAgent                          agent(nullptr, &service, &registry, testConfig());
        QSignalSpy                         errors(&agent, &QSocAgent::runError);
        QList<QSocAgent::PersistencePoint> points;
        bool                               toolCheckpointReady = false;

        agent.setPersistenceBarrier([&](QSocAgent::PersistencePoint point,
                                        const QString              &toolCallId) {
            points.append(point);
            if (point != QSocAgent::PersistencePoint::BeforeTool) {
                return true;
            }
            const json messages = agent.getMessages();
            toolCheckpointReady = toolCallId == QStringLiteral("call_0") && tool.executeCount() == 0
                                  && messages.size() == 2 && messages[1].contains("tool_calls");
            return false;
        });

        agent.runStream(QStringLiteral("use the tool"));
        QTRY_COMPARE_WITH_TIMEOUT(errors.count(), 1, 3000);

        QCOMPARE(tool.executeCount(), 0);
        QCOMPARE(server.requestCount(), 1);
        QVERIFY(toolCheckpointReady);
        const QList<QSocAgent::PersistencePoint> expected{
            QSocAgent::PersistencePoint::BeforeRequest,
            QSocAgent::PersistencePoint::BeforeTool,
            QSocAgent::PersistencePoint::Error,
        };
        QCOMPARE(points, expected);
    }

    void persistenceBarrierOrdersExternalActions()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueToolCall(QStringLiteral("side_effect_tool"));
        server.enqueueStream(QStringLiteral("done"));
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        SideEffectTool   tool;
        registry.registerTool(&tool);
        QSocAgent   agent(nullptr, &service, &registry, testConfig());
        QSignalSpy  completed(&agent, &QSocAgent::runComplete);
        QStringList checkpoints;
        bool        toolRanBeforeBarrier = false;

        agent.setPersistenceBarrier([&](QSocAgent::PersistencePoint point, const QString &) {
            QStringList roles;
            for (const json &message : agent.getMessages()) {
                roles.append(QString::fromStdString(message.value("role", std::string())));
            }
            QString name;
            switch (point) {
            case QSocAgent::PersistencePoint::BeforeRequest:
                name = QStringLiteral("request");
                break;
            case QSocAgent::PersistencePoint::BeforeTool:
                name = QStringLiteral("tool");
                break;
            case QSocAgent::PersistencePoint::Completed:
                name = QStringLiteral("completed");
                break;
            case QSocAgent::PersistencePoint::RetryDeferred:
                name = QStringLiteral("retry deferred");
                break;
            case QSocAgent::PersistencePoint::Error:
                name = QStringLiteral("error");
                break;
            case QSocAgent::PersistencePoint::Aborted:
                name = QStringLiteral("aborted");
                break;
            }
            checkpoints.append(name + QLatin1Char(':') + roles.join(QLatin1Char(',')));
            if (point == QSocAgent::PersistencePoint::BeforeTool) {
                toolRanBeforeBarrier = tool.executeCount() != 0;
            }
            return true;
        });

        agent.runStream(QStringLiteral("perform one action"));
        QTRY_COMPARE_WITH_TIMEOUT(completed.count(), 1, 3000);

        QCOMPARE(tool.executeCount(), 1);
        QVERIFY(!toolRanBeforeBarrier);
        const QStringList expected{
            QStringLiteral("request:user"),
            QStringLiteral("tool:user,assistant"),
            QStringLiteral("request:user,assistant,tool"),
            QStringLiteral("completed:user,assistant,tool,assistant"),
        };
        QCOMPARE(checkpoints, expected);
    }

    void resumeStreamUsesPersistedTail()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueStream(QStringLiteral("continued"));
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        QSocAgent        agent(nullptr, &service, &registry, testConfig());
        QSignalSpy       completed(&agent, &QSocAgent::runComplete);
        agent.setMessages(
            json::array(
                {{{"role", "user"}, {"content", "persisted request"}},
                 {{"role", "assistant"},
                  {"content", nullptr},
                  {"tool_calls",
                   json::array(
                       {{{"id", "call_0"},
                         {"type", "function"},
                         {"function", {{"name", "probe"}, {"arguments", "{}"}}}}})}},
                 {{"role", "tool"},
                  {"tool_call_id", "call_0"},
                  {"content", "completion uncertain"},
                  {"_qsoc_tool_state", "uncertain"}}}));

        agent.resumeStream();
        QTRY_COMPARE_WITH_TIMEOUT(completed.count(), 1, 3000);

        QCOMPARE(server.requestCount(), 1);
        const json request = json::parse(server.requestBody(0).toStdString());
        int        matches = 0;
        for (const json &message : request.at("messages")) {
            QVERIFY(!message.contains("_qsoc_tool_state"));
            if (message.contains("content") && message["content"].is_string()
                && message["content"].get<std::string>() == "persisted request") {
                ++matches;
            }
        }
        QCOMPARE(matches, 1);
        const json history = agent.getMessages();
        QCOMPARE(history.size(), size_t(4));
        QCOMPARE(history[0].value("role", std::string()), std::string("user"));
        QCOMPARE(history[2].value("_qsoc_tool_state", std::string()), std::string("uncertain"));
        QCOMPARE(history[3].value("role", std::string()), std::string("assistant"));
    }

    void beforeRequestBarrierMayDeleteService()
    {
        MockServer server;
        QVERIFY(server.listen());
        auto *service = new QLLMService;
        configureService(*service, server);
        QPointer<QLLMService> serviceOwner(service);
        QSocToolRegistry      registry;
        QSocAgent             agent(nullptr, service, &registry, testConfig());
        QSignalSpy            errors(&agent, &QSocAgent::runError);

        agent.setPersistenceBarrier([&](QSocAgent::PersistencePoint point, const QString &) {
            if (point == QSocAgent::PersistencePoint::BeforeRequest) {
                delete service;
            }
            return true;
        });

        agent.runStream(QStringLiteral("delete service at checkpoint"));

        QVERIFY(serviceOwner.isNull());
        QCOMPARE(errors.count(), 1);
        QCOMPARE(server.requestCount(), 0);
        QVERIFY(!agent.isRunning());
    }

    void beforeToolBarrierMayDeleteRegistry()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueToolCall(QStringLiteral("side_effect_tool"));
        QLLMService service;
        configureService(service, server);
        auto                      *registry = new QSocToolRegistry;
        QPointer<QSocToolRegistry> registryOwner(registry);
        SideEffectTool             tool;
        registry->registerTool(&tool);
        QSocAgent  agent(nullptr, &service, registry, testConfig());
        QSignalSpy errors(&agent, &QSocAgent::runError);

        agent.setPersistenceBarrier([&](QSocAgent::PersistencePoint point, const QString &) {
            if (point == QSocAgent::PersistencePoint::BeforeTool) {
                delete registry;
            }
            return true;
        });

        agent.runStream(QStringLiteral("delete registry at checkpoint"));
        QTRY_COMPARE_WITH_TIMEOUT(errors.count(), 1, 3000);

        QVERIFY(registryOwner.isNull());
        QCOMPARE(tool.executeCount(), 0);
        QCOMPARE(server.requestCount(), 1);
        QVERIFY(!agent.isRunning());
    }

    void terminalBarrierMayDeleteAgent()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueStream(QStringLiteral("done"));
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry    registry;
        auto               *agent = new QSocAgent(nullptr, &service, &registry, testConfig());
        QPointer<QSocAgent> owner(agent);

        agent->setPersistenceBarrier([agent](QSocAgent::PersistencePoint point, const QString &) {
            if (point == QSocAgent::PersistencePoint::Completed) {
                delete agent;
            }
            return true;
        });

        agent->runStream(QStringLiteral("delete agent at checkpoint"));
        QTRY_VERIFY_WITH_TIMEOUT(owner.isNull(), 3000);
        QCOMPARE(server.requestCount(), 1);
    }

    void synchronousPersistence_data()
    {
        using Point = QSocAgent::PersistencePoint;
        QTest::addColumn<Point>("point");
        QTest::addColumn<bool>("persist");
        QTest::newRow("success") << Point::Completed << true;
        QTest::newRow("before-request") << Point::BeforeRequest << false;
        QTest::newRow("before-tool") << Point::BeforeTool << false;
        QTest::newRow("completed") << Point::Completed << false;
    }

    void synchronousPersistence()
    {
        using Point = QSocAgent::PersistencePoint;
        QFETCH(Point, point);
        QFETCH(bool, persist);
        MockServer server;
        QVERIFY(server.listen());
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        SideEffectTool   tool;
        registry.registerTool(&tool);
        if (point == Point::BeforeTool)
            server.enqueueToolCompletion({tool.getName()});
        else
            server.enqueueCompletion(QStringLiteral("done"));
        QSocAgent    agent(nullptr, &service, &registry, testConfig());
        QSignalSpy   completed(&agent, &QSocAgent::runComplete);
        QSignalSpy   errors(&agent, &QSocAgent::runError);
        QSignalSpy   aborted(&agent, &QSocAgent::runAborted);
        QList<Point> points;
        agent.setPersistenceBarrier([&](Point current, const QString &) {
            points.append(current);
            return persist || current != point;
        });

        const QString answer = agent.run(QStringLiteral("hello"));
        QVERIFY(!agent.isRunning());
        QCOMPARE(points.count(point), 1);
        QCOMPARE(points.last(), point == Point::Completed ? Point::Completed : Point::Error);
        QCOMPARE(server.requestCount(), point == Point::BeforeRequest ? 0 : 1);
        QCOMPARE(tool.executeCount(), 0);
        QCOMPARE(completed.count(), 0);
        QCOMPARE(aborted.count(), 0);
        QCOMPARE(errors.count(), persist ? 0 : 1);
        QCOMPARE(
            answer, persist ? QStringLiteral("done") : QStringLiteral("Session persistence failed"));
        if (!persist)
            QCOMPARE(errors.first().at(0).toString(), answer);
    }

    void failedCompletedBarrierSkipsStopHook()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueStream(QStringLiteral("done"));
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        QSocAgent        agent(nullptr, &service, &registry, testConfig());
        QSignalSpy       completed(&agent, &QSocAgent::runComplete);
        QSignalSpy       errors(&agent, &QSocAgent::runError);
        QSignalSpy       aborted(&agent, &QSocAgent::runAborted);
        QTemporaryDir    tempDir(QDir::tempPath() + QStringLiteral("/qsoc_hook_XXXXXX"));
        QVERIFY(tempDir.isValid());
        const QString marker = tempDir.filePath(QStringLiteral("stop-ran"));

        HookCommandConfig command;
        command.command = QStringLiteral("printf hook > %1").arg(marker);
        HookMatcherConfig matcher;
        matcher.matcher = QStringLiteral("*");
        matcher.commands.append(command);
        QSocHookConfig hookConfig;
        hookConfig.byEvent[QSocHookEvent::Stop].append(matcher);
        QSocHookManager hooks;
        hooks.setConfig(hookConfig);
        agent.setHookManager(&hooks);
        agent.setPersistenceBarrier([](QSocAgent::PersistencePoint point, const QString &) {
            return point != QSocAgent::PersistencePoint::Completed;
        });

        agent.runStream(QStringLiteral("fail terminal persistence"));
        QTRY_COMPARE_WITH_TIMEOUT(errors.count(), 1, 3000);

        QCOMPARE(completed.count(), 0);
        QCOMPARE(aborted.count(), 0);
        QVERIFY(!QFile::exists(marker));
    }

    void stopHookAbortPersistsLatestOutcome()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueStream(QStringLiteral("done"));
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        QSocAgent        agent(nullptr, &service, &registry, testConfig());
        QSignalSpy       completed(&agent, &QSocAgent::runComplete);
        QSignalSpy       errors(&agent, &QSocAgent::runError);
        QSignalSpy       aborted(&agent, &QSocAgent::runAborted);

        HookCommandConfig command;
        command.command    = QStringLiteral("sleep 0.05");
        command.timeoutSec = 1;
        HookMatcherConfig matcher;
        matcher.matcher = QStringLiteral("*");
        matcher.commands.append(command);
        QSocHookConfig hookConfig;
        hookConfig.byEvent[QSocHookEvent::Stop].append(matcher);
        QSocHookManager hooks;
        hooks.setConfig(hookConfig);
        agent.setHookManager(&hooks);
        QList<QSocAgent::PersistencePoint> points;
        agent.setPersistenceBarrier([&](QSocAgent::PersistencePoint point, const QString &) {
            points.append(point);
            if (point == QSocAgent::PersistencePoint::Completed) {
                QTimer::singleShot(0, &agent, &QSocAgent::abort);
            }
            return true;
        });

        agent.runStream(QStringLiteral("abort from stop hook window"));
        QTRY_COMPARE_WITH_TIMEOUT(aborted.count(), 1, 3000);

        QCOMPARE(completed.count(), 0);
        QCOMPARE(errors.count(), 0);
        const QList<QSocAgent::PersistencePoint> expected{
            QSocAgent::PersistencePoint::BeforeRequest,
            QSocAgent::PersistencePoint::Completed,
            QSocAgent::PersistencePoint::Aborted,
        };
        QCOMPARE(points, expected);
    }

    void restoredHistorySkipsSessionStartHook()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueStream(QStringLiteral("continued"));
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        QSocAgent        agent(nullptr, &service, &registry, testConfig());
        QSignalSpy       completed(&agent, &QSocAgent::runComplete);
        QTemporaryDir    tempDir(QDir::tempPath() + QStringLiteral("/qsoc_hook_XXXXXX"));
        QVERIFY(tempDir.isValid());
        const QString marker = tempDir.filePath(QStringLiteral("session-start-ran"));

        HookCommandConfig command;
        command.command = QStringLiteral("printf hook > %1").arg(marker);
        HookMatcherConfig matcher;
        matcher.matcher = QStringLiteral("*");
        matcher.commands.append(command);
        QSocHookConfig hookConfig;
        hookConfig.byEvent[QSocHookEvent::SessionStart].append(matcher);
        QSocHookManager hooks;
        hooks.setConfig(hookConfig);
        agent.setHookManager(&hooks);
        agent.setMessages(json::array({{{"role", "user"}, {"content", "persisted"}}}));

        agent.resumeStream();
        QTRY_COMPARE_WITH_TIMEOUT(completed.count(), 1, 3000);

        QVERIFY(!QFile::exists(marker));
        QCOMPARE(server.requestCount(), 1);
    }

    void restoredContinuationSkipsUserHooks()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueStream(QStringLiteral("continued"));
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        QSocAgent        agent(nullptr, &service, &registry, testConfig());
        QSignalSpy       completed(&agent, &QSocAgent::runComplete);
        QTemporaryDir    tempDir(QDir::tempPath() + QStringLiteral("/qsoc_hook_XXXXXX"));
        QVERIFY(tempDir.isValid());
        const QString sessionMarker = tempDir.filePath(QStringLiteral("session-start-ran"));
        const QString promptMarker  = tempDir.filePath(QStringLiteral("prompt-ran"));

        HookMatcherConfig sessionMatcher;
        sessionMatcher.matcher = QStringLiteral("*");
        HookCommandConfig sessionCommand;
        sessionCommand.command = QStringLiteral("printf s >> %1").arg(sessionMarker);
        sessionMatcher.commands.append(sessionCommand);
        HookMatcherConfig promptMatcher;
        promptMatcher.matcher = QStringLiteral("*");
        HookCommandConfig promptCommand;
        promptCommand.command = QStringLiteral("printf p >> %1").arg(promptMarker);
        promptMatcher.commands.append(promptCommand);
        QSocHookConfig hookConfig;
        hookConfig.byEvent[QSocHookEvent::SessionStart].append(sessionMatcher);
        hookConfig.byEvent[QSocHookEvent::UserPromptSubmit].append(promptMatcher);
        QSocHookManager hooks;
        hooks.setConfig(hookConfig);
        agent.setHookManager(&hooks);
        agent.setMessages(
            json::array({{{"role", "user"}, {"content", "continue the restored goal"}}}));

        agent.resumeStream();
        QTRY_COMPARE_WITH_TIMEOUT(completed.count(), 1, 3000);

        QVERIFY(!QFile::exists(sessionMarker));
        QVERIFY(!QFile::exists(promptMarker));
        QCOMPARE(server.requestCount(), 1);
        QCOMPARE(lastUserMessage(server, 0), QStringLiteral("continue the restored goal"));
    }

    void compactPruneObserverMayDeleteAgent()
    {
        QSocToolRegistry    registry;
        auto               *agent = new QSocAgent(nullptr, nullptr, &registry, [&] {
            auto config                 = pruningConfig();
            config.systemPromptOverride = "Test";
            config.maxContextTokens     = 32768;
            config.reservedOutputTokens = 0;
            return config;
        }());
        QPointer<QSocAgent> owner(agent);
        agent->setMessages(pruningHistory());
        connect(agent, &QSocAgent::compacting, &registry, [agent](int, int, int) { delete agent; });

        QVERIFY(agent->compact() > 0);
        QVERIFY(owner.isNull());
    }

    void automaticPruneObserverMayDeleteAgent()
    {
        QSocToolRegistry    registry;
        auto               *agent = new QSocAgent(nullptr, nullptr, &registry, [&] {
            auto config                 = pruningConfig();
            config.systemPromptOverride = "Test";
            config.maxContextTokens     = 32768;
            config.reservedOutputTokens = 0;
            return config;
        }());
        QPointer<QSocAgent> owner(agent);
        agent->setMessages(pruningHistory());
        connect(agent, &QSocAgent::compacting, &registry, [agent](int, int, int) { delete agent; });

        QCOMPARE(agent->run(QStringLiteral("continue")), QStringLiteral("[Agent aborted]"));
        QVERIFY(owner.isNull());
    }

    void toolOnlyUsageIsVisible()
    {
        MockServer server;
        QVERIFY(server.listen());
        SideEffectTool tool;
        server
            .enqueueToolCalls({tool.getName()}, {{"prompt_tokens", 200}, {"completion_tokens", 37}});
        server.enqueueStream(
            QStringLiteral("done"), {{"prompt_tokens", 270}, {"completion_tokens", 5}});
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        registry.registerTool(&tool);
        QSocAgent  agent(nullptr, &service, &registry, testConfig());
        QSignalSpy reported(&agent, &QSocAgent::tokenUsage);
        QSignalSpy completed(&agent, &QSocAgent::runComplete);
        agent.runStream(QStringLiteral("Continue"));
        QTRY_COMPARE_WITH_TIMEOUT(completed.count(), 1, 5000);
        QCOMPARE(tool.executeCount(), 1);
        QVERIFY(!reported.isEmpty());
        QCOMPARE(reported.last()[1].toLongLong(), 42);
    }

    void requestTimeoutRetriesWithoutRepeatingEffects()
    {
        MockServer server;
        QVERIFY(server.listen());
        SideEffectTool tool;
        server.enqueueToolCall(tool.getName());
        server.enqueueError(408);
        server.enqueueStream(QStringLiteral("recovered"));
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        registry.registerTool(&tool);
        QSocAgent  agent(nullptr, &service, &registry, testConfig());
        QSignalSpy completed(&agent, &QSocAgent::runComplete);
        QSignalSpy retries(&agent, &QSocAgent::retrying);
        agent.runStream(QStringLiteral("Continue"));
        QTRY_COMPARE_WITH_TIMEOUT(completed.count(), 1, 5000);
        QCOMPARE(retries.count(), 1);
        QCOMPARE(tool.executeCount(), 1);
        QCOMPARE(server.requestCount(), 3);
        QCOMPARE(server.requestBody(1), server.requestBody(2));
    }

    void tlsReadFailureRetriesOnlyThePendingRequest()
    {
        MockServer server;
        QVERIFY(server.listen());
        SideEffectTool tool;
        server.enqueueToolCall(tool.getName());
        server.enqueueHeldRequest();
        server.enqueueStream(QStringLiteral("recovered"));
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        registry.registerTool(&tool);
        QSocAgent  agent(nullptr, &service, &registry, testConfig());
        QSignalSpy completed(&agent, &QSocAgent::runComplete);
        QSignalSpy retries(&agent, &QSocAgent::retrying);
        agent.runStream(QStringLiteral("Continue"));
        QTRY_COMPARE_WITH_TIMEOUT(server.requestCount(), 2, 5000);
        {
            const QSignalBlocker blocked(&service);
            service.abortStream();
        }
        service.streamError(QStringLiteral(
            "[HTTP 0] Error while reading: SSL routines::decryption failed or bad record mac"));
        QCOMPARE(retries.count(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(completed.count(), 1, 5000);
        QCOMPARE(tool.executeCount(), 1);
        QCOMPARE(server.requestCount(), 3);
        QCOMPARE(server.requestBody(1), server.requestBody(2));
    }

    void exhaustedCreditsStopRetries()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueError(429, QStringLiteral("You have no credits remaining."));
        server.enqueueStream(QStringLiteral("unexpected retry"));
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        auto             config = testConfig();
        config.maxRetries       = 2;
        QSocAgent  agent(nullptr, &service, &registry, config);
        QSignalSpy failed(&agent, &QSocAgent::runError);
        agent.runStream(QStringLiteral("Continue"));
        QTRY_COMPARE_WITH_TIMEOUT(failed.count(), 1, 5000);
        QVERIFY(
            failed.first().at(0).toString().contains(QStringLiteral("Credit balance exhausted")));
        QCOMPARE(server.requestCount(), 1);
    }

    void retryCombinationKeepsOneCorrectionAndToolResult()
    {
        MockServer server;
        QVERIFY(server.listen());
        SideEffectTool tool;
        server.enqueueToolCall(tool.getName());
        server.enqueueError(500);
        const QString loop = QStringLiteral("I am still checking timing.\n").repeated(38);
        QList<json>   deltas;
        for (qsizetype pos = 0; pos < loop.size(); pos += 29)
            deltas.append(json{{"reasoning_content", loop.mid(pos, 29).toStdString()}});
        server.enqueueDeltas(deltas, QStringLiteral("stop"), true);
        server.enqueueError(429, QStringLiteral("rate limit"), QByteArrayLiteral("6"));
        server.enqueueStream(QStringLiteral("recovered"));

        QElapsedTimer limitWait;
        qint64        waitedMs = -1;
        server.setRequestObserver([&](int index) {
            if (index == 3)
                limitWait.start();
            if (index == 4 && limitWait.isValid())
                waitedMs = limitWait.elapsed();
        });
        QLLMService service;
        configureService(service, server);
        auto endpoint         = service.getCurrentModelConfig();
        endpoint.rawReasoning = true;
        service.setModel(endpoint);
        QSocToolRegistry registry;
        registry.registerTool(&tool);
        auto config        = testConfig();
        config.maxRetries  = 2;
        config.maxTurns    = 8;
        config.effortLevel = QStringLiteral("high");
        QSocAgent  agent(nullptr, &service, &registry, config);
        QSignalSpy completed(&agent, &QSocAgent::runComplete);

        agent.runStream(QStringLiteral("Check the clock"));
        QTRY_COMPARE_WITH_TIMEOUT(completed.count(), 1, 13000);
        QCOMPARE(completed.first().at(0).toString(), QStringLiteral("recovered"));
        QCOMPARE(server.requestCount(), 5);
        QCOMPARE(tool.executeCount(), 1);
        QVERIFY(waitedMs >= 6000);
        QCOMPARE(server.requestBody(1), server.requestBody(2));
        QCOMPARE(server.requestBody(3), server.requestBody(4));
        QCOMPARE(server.requestBody(4).count("The previous attempt ended without a result"), 1);
        QVERIFY(server.requestBody(4).contains("\"reasoning_effort\":\"high\""));
        QVERIFY(server.requestBody(4).contains("effect recorded"));
    }

    void emptyResponseDoesNotRenewNetworkRetries()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueError(500);
        server.enqueueDeltas(
            {json{{"reasoning_content", "No answer yet."}}}, QStringLiteral("stop"), true);
        server.enqueueError(500);
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        auto             config = testConfig();
        config.maxTurns         = 8;
        QSocAgent                 agent(nullptr, &service, &registry, config);
        QSocAgent::StreamRecovery deferred;
        agent.setPersistenceBarrier([&](QSocAgent::PersistencePoint point, const QString &) {
            if (point == QSocAgent::PersistencePoint::RetryDeferred)
                deferred = agent.streamRecovery();
            return true;
        });
        QSignalSpy errors(&agent, &QSocAgent::runError);
        agent.runStream(QStringLiteral("Check the clock"));
        QTRY_COMPARE_WITH_TIMEOUT(errors.count(), 1, 5000);
        QCOMPARE(server.requestCount(), 3);
        QVERIFY(deferred.corrected);
        QVERIFY(errors.first().at(0).toString().contains("--resume"));
    }

    void repeatedReasoningCanBeFollowedByAnAnswer_data()
    {
        QTest::addColumn<bool>("raw");
        QTest::newRow("raw") << true;
        QTest::newRow("summary") << false;
    }

    void repeatedReasoningCanBeFollowedByAnAnswer()
    {
        QFETCH(bool, raw);
        MockServer server;
        QVERIFY(server.listen());
        const QString loop = QStringLiteral("I am still checking RTL logs.\n").repeated(36);
        server.enqueueDeltas(
            {json{{"reasoning_content", loop.toStdString()}}, json{{"content", "clock checked"}}},
            QStringLiteral("stop"));
        server.enqueueStream(QStringLiteral("corrected"));
        QLLMService service;
        configureService(service, server);
        auto endpoint         = service.getCurrentModelConfig();
        endpoint.rawReasoning = raw;
        service.setModel(endpoint);
        QSocToolRegistry registry;
        QSocAgent        agent(nullptr, &service, &registry, testConfig());
        QSignalSpy       completed(&agent, &QSocAgent::runComplete);

        agent.runStream(QStringLiteral("Check the clock"));
        QTRY_COMPARE_WITH_TIMEOUT(completed.count(), 1, 5000);
        QCOMPARE(server.requestCount(), raw ? 2 : 1);
        QCOMPARE(
            completed.first().at(0).toString(),
            raw ? QStringLiteral("corrected") : QStringLiteral("clock checked"));
    }

    void incompleteStreamDoesNotRunToolOrCommitText_data()
    {
        QTest::addColumn<bool>("toolOnly");
        QTest::addColumn<QString>("finish");
        QTest::newRow("tool-eof") << true << QString();
        QTest::newRow("text-eof") << false << QString();
        QTest::newRow("tool-truncated") << true << QStringLiteral("length");
        QTest::newRow("text-truncated") << false << QStringLiteral("length");
    }

    void incompleteStreamDoesNotRunToolOrCommitText()
    {
        QFETCH(bool, toolOnly);
        QFETCH(QString, finish);
        MockServer server;
        QVERIFY(server.listen());
        SideEffectTool tool;
        const json     delta = toolOnly ? json{{"tool_calls", buildToolCalls({tool.getName()})}}
                                        : json{{"content", "partial draft"}};
        server.enqueueDeltas({delta}, finish, !finish.isEmpty());
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        registry.registerTool(&tool);
        auto config       = testConfig();
        config.maxRetries = 0;
        QSocAgent  agent(nullptr, &service, &registry, config);
        QSignalSpy errors(&agent, &QSocAgent::runError);
        agent.runStream(QStringLiteral("Check the clock"));
        QTRY_COMPARE_WITH_TIMEOUT(errors.count(), 1, 5000);
        QCOMPARE(server.requestCount(), 1);
        QCOMPARE(tool.executeCount(), 0);
        QVERIFY(!QString::fromStdString(agent.getMessages().dump()).contains("partial draft"));
        QVERIFY(errors.first().at(0).toString().contains(
            finish.isEmpty() ? "before a terminal event" : "truncated"));
    }

    void abortDuringBackoff_data()
    {
        QTest::addColumn<int>("statusCode");
        QTest::addColumn<int>("staleTimerWaitMs");

        QTest::newRow("transient") << 500 << 1250;
        QTest::newRow("rate-limit") << 503 << 3500;
    }

    void abortDuringBackoff()
    {
        QFETCH(int, statusCode);
        QFETCH(int, staleTimerWaitMs);

        MockServer server;
        QVERIFY(server.listen());
        server.enqueueError(statusCode);
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        QSocAgent        agent(nullptr, &service, &registry, testConfig());
        QSignalSpy       retrying(&agent, &QSocAgent::retrying);
        QSignalSpy       aborted(&agent, &QSocAgent::runAborted);
        QSignalSpy       completed(&agent, &QSocAgent::runComplete);
        QSignalSpy       errors(&agent, &QSocAgent::runError);

        agent.runStream(QStringLiteral("first request"));
        QTRY_COMPARE_WITH_TIMEOUT(retrying.count(), 1, 5000);

        QElapsedTimer elapsed;
        elapsed.start();
        agent.abort();
        agent.abort();
        QTRY_COMPARE_WITH_TIMEOUT(aborted.count(), 1, 1500);
        QVERIFY2(elapsed.elapsed() < 1000, "abort waited for the retry timer");
        QVERIFY(!agent.isRunning());
        QCOMPARE(completed.count(), 0);
        QCOMPARE(errors.count(), 0);

        QTest::qWait(staleTimerWaitMs);
        QVERIFY(!agent.isRunning());
        QCOMPARE(server.requestCount(), 1);
        QCOMPARE(aborted.count(), 1);
        QCOMPARE(completed.count(), 0);
        QCOMPARE(errors.count(), 0);
    }

    void retryingObserverMayAbort()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueError(503);
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        QSocAgent        agent(nullptr, &service, &registry, testConfig());
        QSignalSpy       aborted(&agent, &QSocAgent::runAborted);
        QSignalSpy       completed(&agent, &QSocAgent::runComplete);
        QSignalSpy       errors(&agent, &QSocAgent::runError);
        QElapsedTimer    elapsed;

        connect(&agent, &QSocAgent::retrying, &agent, [&]() {
            elapsed.start();
            agent.abort();
        });

        agent.runStream(QStringLiteral("observer abort"));
        QTRY_COMPARE_WITH_TIMEOUT(aborted.count(), 1, 1500);
        QVERIFY(elapsed.isValid());
        QVERIFY2(elapsed.elapsed() < 1000, "retrying observer abort was delayed");
        QCOMPARE(server.requestCount(), 1);
        QCOMPARE(completed.count(), 0);
        QCOMPARE(errors.count(), 0);

        QTest::qWait(3500);
        QVERIFY(!agent.isRunning());
        QCOMPARE(server.requestCount(), 1);
        QCOMPARE(aborted.count(), 1);
    }

    void retryingObserverMayDeleteAgent()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueError(503);
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry    registry;
        auto               *agent = new QSocAgent(nullptr, &service, &registry, testConfig());
        QPointer<QSocAgent> owner(agent);
        QSignalSpy          retrying(agent, &QSocAgent::retrying);

        connect(agent, &QSocAgent::retrying, &service, [agent]() { delete agent; });

        agent->runStream(QStringLiteral("observer deletion"));
        QTRY_VERIFY_WITH_TIMEOUT(owner.isNull(), 5000);
        QCOMPARE(retrying.count(), 1);
        QCOMPARE(server.requestCount(), 1);
    }

    void queuedRequestContinuesWithoutStaleRetry()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueError(503);
        server.enqueueStream(QStringLiteral("queued complete"));
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        QSocAgent        agent(nullptr, &service, &registry, testConfig());
        QSignalSpy       retrying(&agent, &QSocAgent::retrying);
        QSignalSpy       aborted(&agent, &QSocAgent::runAborted);
        QSignalSpy       completed(&agent, &QSocAgent::runComplete);
        QSignalSpy       errors(&agent, &QSocAgent::runError);

        agent.runStream(QStringLiteral("first request"));
        QTRY_COMPARE_WITH_TIMEOUT(retrying.count(), 1, 5000);
        agent.queueRequest(QStringLiteral("queued request"));

        QElapsedTimer elapsed;
        elapsed.start();
        agent.abort();
        QTRY_COMPARE_WITH_TIMEOUT(server.requestCount(), 2, 1500);
        QVERIFY2(elapsed.elapsed() < 1000, "queued request waited for the retry timer");
        QTRY_COMPARE_WITH_TIMEOUT(completed.count(), 1, 5000);
        QCOMPARE(completed.at(0).at(0).toString(), QStringLiteral("queued complete"));
        QCOMPARE(lastUserMessage(server, 0), QStringLiteral("first request"));
        QCOMPARE(lastUserMessage(server, 1), QStringLiteral("queued request"));
        QCOMPARE(aborted.count(), 0);
        QCOMPARE(errors.count(), 0);

        QTest::qWait(3500);
        QVERIFY(!agent.isRunning());
        QCOMPARE(server.requestCount(), 2);
        QCOMPARE(completed.count(), 1);
    }

    void softQueueBeforeStreamPostRestartsPreparation()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueStream(QStringLiteral("queued complete"));
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        QSocAgentConfig  config = testConfig();
        config.verbose          = true;
        config.maxTurns         = 1;
        QSocAgent  agent(nullptr, &service, &registry, config);
        QSignalSpy completed(&agent, &QSocAgent::runComplete);
        QSignalSpy aborted(&agent, &QSocAgent::runAborted);
        QSignalSpy errors(&agent, &QSocAgent::runError);
        bool       injected             = false;
        bool       queuedWhilePreparing = false;

        connect(&agent, &QSocAgent::verboseOutput, &agent, [&](const QString &message) {
            if (!injected && message.startsWith(QStringLiteral("[Iteration 1 |"))) {
                injected = true;
                agent.runStream(QStringLiteral("queued request"));
                queuedWhilePreparing = agent.pendingRequestCount() == 1;
            }
        });

        agent.runStream(QStringLiteral("first request"));
        QTRY_VERIFY_WITH_TIMEOUT(completed.count() + aborted.count() + errors.count() >= 1, 5000);
        QCOMPARE(completed.count() + aborted.count() + errors.count(), 1);
        QVERIFY(injected);
        QVERIFY(queuedWhilePreparing);
        QCOMPARE(server.requestCount(), 1);
        QVERIFY(requestContainsUserMessage(server, 0, QStringLiteral("first request")));
        QCOMPARE(lastUserMessage(server, 0), QStringLiteral("queued request"));
        QCOMPARE(completed.count(), 1);
        QCOMPARE(completed.at(0).at(0).toString(), QStringLiteral("queued complete"));
        QCOMPARE(aborted.count(), 0);
        QCOMPARE(errors.count(), 0);
        QVERIFY(!agent.isRunning());
        QCOMPARE(agent.pendingRequestCount(), 0);

        const json history = agent.getMessages();
        QCOMPARE(history.size(), size_t(3));
        QCOMPARE(history[0].value("role", std::string()), std::string("user"));
        QCOMPARE(history[0].value("content", std::string()), std::string("first request"));
        QCOMPARE(history[1].value("role", std::string()), std::string("user"));
        QCOMPARE(history[1].value("content", std::string()), std::string("queued request"));
        QCOMPARE(history[2].value("role", std::string()), std::string("assistant"));
        QCOMPARE(history[2].value("content", std::string()), std::string("queued complete"));
        QTRY_VERIFY_WITH_TIMEOUT(service.findChildren<QNetworkReply *>().isEmpty(), 3000);
        QCOMPARE(completed.count(), 1);
        QCOMPARE(aborted.count(), 0);
        QCOMPARE(errors.count(), 0);
    }

    void softQueueBeforeSynchronousPostRestartsPreparation()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueCompletion(QStringLiteral("queued complete"));
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        QSocAgentConfig  config = testConfig();
        config.verbose          = true;
        config.maxTurns         = 1;
        QSocAgent agent(nullptr, &service, &registry, config);
        bool      injected = false;
        bool      queued   = false;

        connect(&agent, &QSocAgent::verboseOutput, &agent, [&](const QString &message) {
            if (!injected && message.startsWith(QStringLiteral("[Iteration 1 |"))) {
                injected = true;
                queued   = agent.queueRequest(QStringLiteral("queued request"));
                agent.abort();
            }
        });

        const QString result = agent.run(QStringLiteral("first request"));
        QVERIFY(injected);
        QVERIFY(queued);
        QCOMPARE(server.requestCount(), 1);
        QVERIFY(requestContainsUserMessage(server, 0, QStringLiteral("first request")));
        QCOMPARE(lastUserMessage(server, 0), QStringLiteral("queued request"));
        QCOMPARE(result, QStringLiteral("queued complete"));
        QVERIFY(!agent.isRunning());
        QCOMPARE(agent.pendingRequestCount(), 0);

        const json history = agent.getMessages();
        QCOMPARE(history.size(), size_t(3));
        QCOMPARE(history[0].value("role", std::string()), std::string("user"));
        QCOMPARE(history[0].value("content", std::string()), std::string("first request"));
        QCOMPARE(history[1].value("role", std::string()), std::string("user"));
        QCOMPARE(history[1].value("content", std::string()), std::string("queued request"));
        QCOMPARE(history[2].value("role", std::string()), std::string("assistant"));
        QCOMPARE(history[2].value("content", std::string()), std::string("queued complete"));
        QTRY_VERIFY_WITH_TIMEOUT(service.findChildren<QNetworkReply *>().isEmpty(), 3000);
    }

    void softQueueDuringSynchronousToolSnapshotRestartsPreparation()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueCompletion(QStringLiteral("queued complete"));
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry       registry;
        DefinitionCallbackTool tool;
        registry.registerTool(&tool);
        QSocAgentConfig config = testConfig();
        config.maxTurns        = 1;
        QSocAgent agent(nullptr, &service, &registry, config);
        bool      injected = false;
        bool      queued   = false;

        tool.setDefinitionCallback([&](int definitionCount) {
            if (!injected && definitionCount == 2) {
                injected = true;
                queued   = agent.queueRequest(QStringLiteral("queued request"));
                agent.abort();
            }
        });

        const QString result = agent.run(QStringLiteral("first request"));
        QVERIFY(injected);
        QVERIFY(queued);
        QCOMPARE(server.requestCount(), 1);
        QVERIFY(requestContainsUserMessage(server, 0, QStringLiteral("first request")));
        QCOMPARE(lastUserMessage(server, 0), QStringLiteral("queued request"));
        QCOMPARE(result, QStringLiteral("queued complete"));
        QVERIFY(!agent.isRunning());
        QCOMPARE(agent.pendingRequestCount(), 0);

        const json history = agent.getMessages();
        QCOMPARE(history.size(), size_t(3));
        QCOMPARE(history[0].value("role", std::string()), std::string("user"));
        QCOMPARE(history[0].value("content", std::string()), std::string("first request"));
        QCOMPARE(history[1].value("role", std::string()), std::string("user"));
        QCOMPARE(history[1].value("content", std::string()), std::string("queued request"));
        QCOMPARE(history[2].value("role", std::string()), std::string("assistant"));
        QCOMPARE(history[2].value("content", std::string()), std::string("queued complete"));
        QTRY_VERIFY_WITH_TIMEOUT(service.findChildren<QNetworkReply *>().isEmpty(), 3000);
        QCOMPARE(server.requestCount(), 1);
        QCOMPARE(tool.definitionCount(), 4);
    }

    void softQueueDuringStreamCompactionRequestRestartsPreparation()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueHeldRequest();
        server.enqueueCompletion(
            QStringLiteral("compacted"), {{"prompt_tokens", 333}, {"completion_tokens", 44}});
        server.enqueueStream(
            QStringLiteral("queued complete"), {{"prompt_tokens", 111}, {"completion_tokens", 22}});
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        QSocAgentConfig  config     = testConfig();
        config.maxContextTokens     = 10000;
        config.reservedOutputTokens = 0;
        config.pruneThreshold       = 0.99;
        config.compactThreshold     = 0.01;
        config.keepRecentMessages   = 2;
        config.maxTurns             = 1;
        QSocAgent  agent(nullptr, &service, &registry, config);
        QSignalSpy completed(&agent, &QSocAgent::runComplete);
        QSignalSpy aborted(&agent, &QSocAgent::runAborted);
        QSignalSpy errors(&agent, &QSocAgent::runError);
        bool       injected = false;

        json initial = json::array();
        for (int index = 0; index < 8; ++index) {
            const QString role = index % 2 == 0 ? QStringLiteral("user")
                                                : QStringLiteral("assistant");
            initial.push_back(
                {{"role", role.toStdString()},
                 {"content", QString(800, QLatin1Char('a' + index)).toStdString()}});
        }
        agent.setMessages(initial);
        server.setRequestObserver([&](int requestIndex) {
            if (requestIndex == 0) {
                injected = true;
                agent.runStream(QStringLiteral("queued request"));
            }
        });

        agent.runStream(QStringLiteral("first request"));
        QVERIFY(injected);
        server.setRequestObserver({});
        QVERIFY2(server.releaseHeldRequest(), "cancelled compaction reply was not drained");
        QTRY_VERIFY_WITH_TIMEOUT(completed.count() + aborted.count() + errors.count() >= 1, 5000);
        QCOMPARE(completed.count() + aborted.count() + errors.count(), 1);
        QCOMPARE(server.requestCount(), 3);
        const auto summary = agent.summaryUsage();
        QCOMPARE(summary.attempts, quint64(2));
        QCOMPARE(summary.reported.requests, quint64(1));
        QCOMPARE(summary.reported.inputTokens, qint64(333));
        QCOMPARE(summary.reported.outputTokens, qint64(44));
        QCOMPARE(summary.missingFinishReasons, quint64(2));
        QCOMPARE(agent.observedUsage().requests, quint64(1));
        QCOMPARE(agent.observedUsage().inputTokens, qint64(111));
        QCOMPARE(agent.observedUsage().outputTokens, qint64(22));
        const json firstCompaction  = json::parse(server.requestBody(0).toStdString());
        const json secondCompaction = json::parse(server.requestBody(1).toStdString());
        const json mainRequest      = json::parse(server.requestBody(2).toStdString());
        QVERIFY(!firstCompaction.value("stream", true));
        QVERIFY(!secondCompaction.value("stream", true));
        QVERIFY(mainRequest.value("stream", false));
        QVERIFY(requestContainsUserMessage(server, 2, QStringLiteral("first request")));
        QVERIFY(requestContainsUserMessage(server, 2, QStringLiteral("queued request")));
        QCOMPARE(completed.count(), 1);
        QCOMPARE(completed.at(0).at(0).toString(), QStringLiteral("queued complete"));
        QCOMPARE(aborted.count(), 0);
        QCOMPARE(errors.count(), 0);
        QVERIFY(!agent.isRunning());
        QCOMPARE(agent.pendingRequestCount(), 0);
        QTRY_VERIFY_WITH_TIMEOUT(service.findChildren<QNetworkReply *>().isEmpty(), 3000);
        QCOMPARE(completed.count(), 1);
        QCOMPARE(aborted.count(), 0);
        QCOMPARE(errors.count(), 0);
    }

    void softQueueAfterSynchronousResponseRestartsIteration()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueCompletion(QStringLiteral("first complete"));
        server.enqueueCompletion(QStringLiteral("queued complete"));
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        QSocAgentConfig  config = testConfig();
        config.verbose          = true;
        config.maxTurns         = 2;
        QSocAgent   agent(nullptr, &service, &registry, config);
        QStringList iterations;
        bool        injected          = false;
        bool        queued            = false;
        bool        staleRequestState = false;
        int         requestBoundaries = 0;
        agent.setRequestBoundaryHandler([&] {
            ++requestBoundaries;
            staleRequestState = false;
        });

        connect(&agent, &QSocAgent::verboseOutput, &agent, [&](const QString &message) {
            if (message.startsWith(QStringLiteral("[Iteration "))) {
                iterations.append(message);
            }
            if (!injected && message == QStringLiteral("[Assistant]: first complete")) {
                injected          = true;
                staleRequestState = true;
                queued            = agent.queueRequest(QStringLiteral("queued request"));
                agent.abort();
            }
        });

        const QString result = agent.run(QStringLiteral("first request"));
        QVERIFY(injected);
        QVERIFY(queued);
        QCOMPARE(requestBoundaries, 2);
        QVERIFY(!staleRequestState);
        QCOMPARE(server.requestCount(), 2);
        QVERIFY(requestContainsUserMessage(server, 0, QStringLiteral("first request")));
        QVERIFY(!requestContainsUserMessage(server, 0, QStringLiteral("queued request")));
        QVERIFY(requestContainsUserMessage(server, 1, QStringLiteral("first request")));
        QCOMPARE(lastUserMessage(server, 1), QStringLiteral("queued request"));
        QCOMPARE(result, QStringLiteral("queued complete"));
        QCOMPARE(iterations.size(), 2);
        QVERIFY(iterations.at(0).startsWith(QStringLiteral("[Iteration 1 |")));
        QVERIFY(iterations.at(1).startsWith(QStringLiteral("[Iteration 2 |")));
        QVERIFY(!agent.isRunning());
        QCOMPARE(agent.pendingRequestCount(), 0);

        const json history = agent.getMessages();
        QCOMPARE(history.size(), size_t(3));
        QCOMPARE(history[0].value("role", std::string()), std::string("user"));
        QCOMPARE(history[0].value("content", std::string()), std::string("first request"));
        QCOMPARE(history[1].value("role", std::string()), std::string("user"));
        QCOMPARE(history[1].value("content", std::string()), std::string("queued request"));
        QCOMPARE(history[2].value("role", std::string()), std::string("assistant"));
        QCOMPARE(history[2].value("content", std::string()), std::string("queued complete"));
        QTRY_VERIFY_WITH_TIMEOUT(service.findChildren<QNetworkReply *>().isEmpty(), 3000);
    }

    void softQueueDuringSynchronousPostContinuesAfterDrain()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueHeldRequest();
        server.enqueueCompletion(QStringLiteral("queued complete"));
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        QSocAgentConfig  config = testConfig();
        config.maxTurns         = 2;
        QSocAgent agent(nullptr, &service, &registry, config);
        bool      injected = false;
        bool      queued   = false;

        server.setRequestObserver([&](int requestIndex) {
            if (requestIndex == 0) {
                injected = true;
                queued   = agent.queueRequest(QStringLiteral("queued request"));
                agent.abort();
            }
        });

        const QString result = agent.run(QStringLiteral("first request"));
        QVERIFY(injected);
        QVERIFY(queued);
        QCOMPARE(server.requestCount(), 2);
        QVERIFY(requestContainsUserMessage(server, 0, QStringLiteral("first request")));
        QVERIFY(!requestContainsUserMessage(server, 0, QStringLiteral("queued request")));
        QVERIFY(requestContainsUserMessage(server, 1, QStringLiteral("first request")));
        QCOMPARE(lastUserMessage(server, 1), QStringLiteral("queued request"));
        QCOMPARE(result, QStringLiteral("queued complete"));
        QVERIFY(!agent.isRunning());
        QCOMPARE(agent.pendingRequestCount(), 0);

        const json history = agent.getMessages();
        QCOMPARE(history.size(), size_t(3));
        QCOMPARE(history[0].value("role", std::string()), std::string("user"));
        QCOMPARE(history[0].value("content", std::string()), std::string("first request"));
        QCOMPARE(history[1].value("role", std::string()), std::string("user"));
        QCOMPARE(history[1].value("content", std::string()), std::string("queued request"));
        QCOMPARE(history[2].value("role", std::string()), std::string("assistant"));
        QCOMPARE(history[2].value("content", std::string()), std::string("queued complete"));

        server.setRequestObserver({});
        QVERIFY2(server.releaseHeldRequest(), "cancelled sync reply was not drained");
        QTRY_VERIFY_WITH_TIMEOUT(service.findChildren<QNetworkReply *>().isEmpty(), 3000);
        QCOMPARE(server.requestCount(), 2);
    }

    void softQueueDuringSynchronousToolBatchPreservesFacts()
    {
        MockServer server;
        QVERIFY(server.listen());
        SideEffectTool effect;
        BlockingTool   pending;
        server.enqueueToolCompletion({effect.getName(), pending.getName()});
        server.enqueueCompletion(QStringLiteral("queued complete"));
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        registry.registerTool(&effect);
        registry.registerTool(&pending);
        QSocAgentConfig config = testConfig();
        config.maxTurns        = 2;
        QSocAgent agent(nullptr, &service, &registry, config);
        bool      queued = false;

        connect(&agent, &QSocAgent::toolResult, &agent, [&](const QString &name, const QString &) {
            if (name == effect.getName() && !queued) {
                queued = agent.queueRequest(QStringLiteral("queued request"));
                agent.abort();
            }
        });

        const QString result = agent.run(QStringLiteral("tool request"));

        QVERIFY(queued);
        QCOMPARE(result, QStringLiteral("queued complete"));
        QCOMPARE(effect.executeCount(), 1);
        QCOMPARE(pending.executeCount(), 0);
        QCOMPARE(server.requestCount(), 2);
        QCOMPARE(lastUserMessage(server, 1), QStringLiteral("queued request"));
        QVERIFY(!agent.isRunning());
        QCOMPARE(agent.pendingRequestCount(), 0);

        const json messages = json::parse(server.requestBody(1).toStdString()).at("messages");
        const auto assistant
            = std::find_if(messages.begin(), messages.end(), [](const json &message) {
                  return message.value("role", std::string()) == "assistant"
                         && message.contains("tool_calls");
              });
        QVERIFY(assistant != messages.end());
        const auto batchStart = static_cast<json::size_type>(assistant - messages.begin());
        QVERIFY(toolBatchHasExactlyOneResultPerCall(messages, batchStart));
        QCOMPARE(messages[batchStart + 1].value("tool_call_id", std::string()), std::string("call_0"));
        QCOMPARE(
            messages[batchStart + 1].value("content", std::string()),
            std::string("effect recorded"));
        QCOMPARE(messages[batchStart + 2].value("tool_call_id", std::string()), std::string("call_1"));
        QVERIFY(
            QString::fromStdString(messages[batchStart + 2].value("content", std::string()))
                .contains(QStringLiteral("not executed"), Qt::CaseInsensitive));
        QCOMPARE(
            messages[batchStart + 3].value("content", std::string()), std::string("queued request"));
        QTRY_VERIFY_WITH_TIMEOUT(service.findChildren<QNetworkReply *>().isEmpty(), 3000);
    }

    void softQueueDuringStreamToolSnapshotRestartsPreparation()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueStream(QStringLiteral("queued complete"));
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry       registry;
        DefinitionCallbackTool tool;
        registry.registerTool(&tool);
        QSocAgentConfig config = testConfig();
        config.maxTurns        = 1;
        QSocAgent  agent(nullptr, &service, &registry, config);
        QSignalSpy completed(&agent, &QSocAgent::runComplete);
        QSignalSpy aborted(&agent, &QSocAgent::runAborted);
        QSignalSpy errors(&agent, &QSocAgent::runError);
        bool       injected = false;

        tool.setDefinitionCallback([&](int definitionCount) {
            if (!injected && definitionCount == 2) {
                injected = true;
                agent.runStream(QStringLiteral("queued request"));
            }
        });

        agent.runStream(QStringLiteral("first request"));
        QTRY_VERIFY_WITH_TIMEOUT(completed.count() + aborted.count() + errors.count() >= 1, 5000);
        QCOMPARE(completed.count() + aborted.count() + errors.count(), 1);
        QVERIFY(injected);
        QCOMPARE(server.requestCount(), 1);
        QVERIFY(requestContainsUserMessage(server, 0, QStringLiteral("first request")));
        QCOMPARE(lastUserMessage(server, 0), QStringLiteral("queued request"));
        QCOMPARE(completed.count(), 1);
        QCOMPARE(completed.at(0).at(0).toString(), QStringLiteral("queued complete"));
        QCOMPARE(aborted.count(), 0);
        QCOMPARE(errors.count(), 0);
        QVERIFY(!agent.isRunning());
        QCOMPARE(agent.pendingRequestCount(), 0);
        QTRY_VERIFY_WITH_TIMEOUT(service.findChildren<QNetworkReply *>().isEmpty(), 3000);
        QCOMPARE(server.requestCount(), 1);
        QCOMPARE(tool.definitionCount(), 4);
    }

    void softQueueDuringStreamPostContinuesNextIteration()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueHeldRequest();
        server.enqueueStream(QStringLiteral("queued complete"));
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        QSocAgentConfig  config = testConfig();
        config.verbose          = true;
        config.maxTurns         = 2;
        QSocAgent   agent(nullptr, &service, &registry, config);
        QSignalSpy  completed(&agent, &QSocAgent::runComplete);
        QSignalSpy  aborted(&agent, &QSocAgent::runAborted);
        QSignalSpy  errors(&agent, &QSocAgent::runError);
        QStringList iterations;

        connect(&agent, &QSocAgent::verboseOutput, &agent, [&](const QString &message) {
            if (message.startsWith(QStringLiteral("[Iteration "))) {
                iterations.append(message);
            }
        });

        agent.runStream(QStringLiteral("first request"));
        QTRY_COMPARE_WITH_TIMEOUT(server.requestCount(), 1, 3000);
        agent.runStream(QStringLiteral("queued request"));
        QTRY_VERIFY_WITH_TIMEOUT(completed.count() + aborted.count() + errors.count() >= 1, 5000);
        QCOMPARE(completed.count() + aborted.count() + errors.count(), 1);
        QCOMPARE(server.requestCount(), 2);
        QVERIFY(requestContainsUserMessage(server, 0, QStringLiteral("first request")));
        QVERIFY(!requestContainsUserMessage(server, 0, QStringLiteral("queued request")));
        QVERIFY(requestContainsUserMessage(server, 1, QStringLiteral("first request")));
        QCOMPARE(lastUserMessage(server, 1), QStringLiteral("queued request"));
        QCOMPARE(completed.count(), 1);
        QCOMPARE(completed.at(0).at(0).toString(), QStringLiteral("queued complete"));
        QCOMPARE(aborted.count(), 0);
        QCOMPARE(errors.count(), 0);
        QCOMPARE(iterations.size(), 2);
        QVERIFY(iterations.at(0).startsWith(QStringLiteral("[Iteration 1 |")));
        QVERIFY(iterations.at(1).startsWith(QStringLiteral("[Iteration 2 |")));
        QVERIFY(!agent.isRunning());
        QCOMPARE(agent.pendingRequestCount(), 0);
        QTRY_VERIFY_WITH_TIMEOUT(service.findChildren<QNetworkReply *>().isEmpty(), 3000);
        QCOMPARE(completed.count(), 1);
        QCOMPARE(aborted.count(), 0);
        QCOMPARE(errors.count(), 0);
    }

    void softQueueAfterStreamResponseRestartsIteration()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueStream(QStringLiteral("first complete"));
        server.enqueueStream(QStringLiteral("queued complete"));
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        QSocAgentConfig  config = testConfig();
        config.verbose          = true;
        config.maxTurns         = 2;
        QSocAgent   agent(nullptr, &service, &registry, config);
        QSignalSpy  completed(&agent, &QSocAgent::runComplete);
        QSignalSpy  aborted(&agent, &QSocAgent::runAborted);
        QSignalSpy  errors(&agent, &QSocAgent::runError);
        QStringList iterations;
        bool        injected = false;

        connect(&agent, &QSocAgent::verboseOutput, &agent, [&](const QString &message) {
            if (message.startsWith(QStringLiteral("[Iteration "))) {
                iterations.append(message);
            }
            if (!injected && message == QStringLiteral("[Assistant]: first complete")) {
                injected = true;
                agent.runStream(QStringLiteral("queued request"));
            }
        });

        agent.runStream(QStringLiteral("first request"));
        QTRY_VERIFY_WITH_TIMEOUT(completed.count() + aborted.count() + errors.count() >= 1, 5000);
        QCOMPARE(completed.count() + aborted.count() + errors.count(), 1);
        QVERIFY(injected);
        QCOMPARE(server.requestCount(), 2);
        QVERIFY(requestContainsUserMessage(server, 0, QStringLiteral("first request")));
        QVERIFY(!requestContainsUserMessage(server, 0, QStringLiteral("queued request")));
        QVERIFY(requestContainsUserMessage(server, 1, QStringLiteral("first request")));
        QCOMPARE(lastUserMessage(server, 1), QStringLiteral("queued request"));
        QCOMPARE(completed.count(), 1);
        QCOMPARE(completed.at(0).at(0).toString(), QStringLiteral("queued complete"));
        QCOMPARE(aborted.count(), 0);
        QCOMPARE(errors.count(), 0);
        QCOMPARE(iterations.size(), 2);
        QVERIFY(iterations.at(0).startsWith(QStringLiteral("[Iteration 1 |")));
        QVERIFY(iterations.at(1).startsWith(QStringLiteral("[Iteration 2 |")));
        QVERIFY(!agent.isRunning());
        QCOMPARE(agent.pendingRequestCount(), 0);

        const json history = agent.getMessages();
        QCOMPARE(history.size(), size_t(3));
        QCOMPARE(history[0].value("role", std::string()), std::string("user"));
        QCOMPARE(history[0].value("content", std::string()), std::string("first request"));
        QCOMPARE(history[1].value("role", std::string()), std::string("user"));
        QCOMPARE(history[1].value("content", std::string()), std::string("queued request"));
        QCOMPARE(history[2].value("role", std::string()), std::string("assistant"));
        QCOMPARE(history[2].value("content", std::string()), std::string("queued complete"));
        QTRY_VERIFY_WITH_TIMEOUT(service.findChildren<QNetworkReply *>().isEmpty(), 3000);
        QCOMPARE(server.requestCount(), 2);
        QCOMPARE(completed.count(), 1);
        QCOMPARE(aborted.count(), 0);
        QCOMPARE(errors.count(), 0);
    }

    void mainAbortKeepsChildRepliesForTheNextTurn()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueHeldRequest();
        server.enqueueStream(QStringLiteral("next turn done"));
        QLLMService service;
        configureService(service, server);
        QTemporaryDir          root;
        QSocSubAgentTaskSource tasks;
        tasks.setTranscriptDir(root.filePath("transcripts"));
        QSocToolRegistry registry;
        QSocAgent        main(nullptr, &service, &registry, testConfig());
        tasks.enableMessaging(&main);
        auto         *mailbox = tasks.mailbox();
        auto         *child   = new QSocAgent(nullptr, nullptr, &registry);
        const QString taskId
            = tasks.registerRun(QStringLiteral("worker"), QStringLiteral("general-purpose"), child);
        tasks.markCompleted(taskId, QStringLiteral("ready"));
        const QString mainId = main.agentIdentity();
        QSignalSpy    aborted(&main, &QSocAgent::runAborted);
        QSignalSpy    completed(&main, &QSocAgent::runComplete);

        main.runStream(QStringLiteral("first request"));
        QTRY_COMPARE_WITH_TIMEOUT(server.requestCount(), 1, 5000);
        main.abort();
        QTRY_COMPARE_WITH_TIMEOUT(aborted.count(), 1, 5000);
        QVERIFY(!main.isRunning());
        QCOMPARE(mailbox->stateFor(mainId), QStringLiteral("idle"));

        /* A discard on the idle main agent must not latch its queue shut. */
        main.abortAndDiscardPendingRequests();
        QCOMPARE(mailbox->stateFor(mainId), QStringLiteral("idle"));

        const json receipt = mailbox->send(
            child->agentIdentity(),
            QStringLiteral("main"),
            QStringLiteral("r1"),
            QStringLiteral("child reply body"),
            {},
            false);
        QCOMPARE(receipt.value("status", std::string()), std::string("ok"));
        QCOMPARE(mailbox->pendingCount(mainId), 1);
        QVERIFY(main.queueTaskNotification(QStringLiteral("child notification body")));
        QCOMPARE(main.pendingRequestCount(), 1);

        main.runStream(QStringLiteral("second request"));
        QTRY_COMPARE_WITH_TIMEOUT(completed.count(), 1, 5000);
        QCOMPARE(server.requestCount(), 2);
        const QByteArray body = server.requestBody(1);
        QVERIFY2(body.contains("child reply body"), body.constData());
        QVERIFY2(body.contains("child notification body"), body.constData());
        QCOMPARE(mailbox->pendingCount(mainId), 0);
    }

    void hardStopRejectsQueueAndClaimsOneTerminalPerRun()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueHeldRequest();
        server.enqueueHeldRequest();
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        QSocAgent        agent(nullptr, &service, &registry, testConfig());
        QSignalSpy       aborted(&agent, &QSocAgent::runAborted);
        QSignalSpy       completed(&agent, &QSocAgent::runComplete);
        QSignalSpy       errors(&agent, &QSocAgent::runError);

        agent.runStream(QStringLiteral("first request"));
        QTRY_COMPARE_WITH_TIMEOUT(server.requestCount(), 1, 5000);
        QVERIFY(agent.queueRequest(QStringLiteral("discarded request")));
        agent.abortAndDiscardPendingRequests();
        agent.abortAndDiscardPendingRequests();

        QCOMPARE(aborted.count(), 1);
        QCOMPARE(completed.count(), 0);
        QCOMPARE(errors.count(), 0);
        QCOMPARE(agent.pendingRequestCount(), 0);
        QVERIFY(!agent.queueRequest(QStringLiteral("late request")));
        QVERIFY(!agent.queueTaskNotification(QStringLiteral("late notification")));
        const json stoppedHistory = agent.getMessages();
        QCOMPARE(stoppedHistory.size(), size_t(1));
        QCOMPARE(stoppedHistory[0].value("role", std::string()), std::string("user"));
        QCOMPARE(stoppedHistory[0].value("content", std::string()), std::string("first request"));
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        QVERIFY(agent.getMessages() == stoppedHistory);
        QCOMPARE(server.requestCount(), 1);
        QVERIFY(!server.requestBody(0).contains("discarded request"));

        agent.runStream(QStringLiteral("second request"));
        QTRY_COMPARE_WITH_TIMEOUT(server.requestCount(), 2, 5000);
        QVERIFY(agent.queueRequest(QStringLiteral("second queued request")));
        QVERIFY(agent.queueTaskNotification(QStringLiteral("second notification")));
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        QVERIFY(agent.isRunning());
        QCOMPARE(aborted.count(), 1);
        agent.abortAndDiscardPendingRequests();
        agent.abortAndDiscardPendingRequests();

        QCOMPARE(aborted.count(), 2);
        QCOMPARE(completed.count(), 0);
        QCOMPARE(errors.count(), 0);
        QCOMPARE(agent.pendingRequestCount(), 0);
        QVERIFY(!agent.isRunning());
        QTRY_VERIFY_WITH_TIMEOUT(service.findChildren<QNetworkReply *>().isEmpty(), 3000);
        QCOMPARE(aborted.count(), 2);
        QCOMPARE(completed.count(), 0);
        QCOMPARE(errors.count(), 0);
        QCOMPARE(agent.pendingRequestCount(), 0);
        const json finalHistory = agent.getMessages();
        QCOMPARE(finalHistory.size(), size_t(2));
        QCOMPARE(finalHistory[0].value("role", std::string()), std::string("user"));
        QCOMPARE(finalHistory[0].value("content", std::string()), std::string("first request"));
        QCOMPARE(finalHistory[1].value("role", std::string()), std::string("user"));
        QCOMPARE(finalHistory[1].value("content", std::string()), std::string("second request"));
    }

    void destroyedServiceTerminatesCurrentStreamOnce()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueHeldRequest();
        auto *service = new QLLMService;
        configureService(*service, server);
        QSocToolRegistry registry;
        QSocAgent        agent(nullptr, service, &registry, testConfig());
        QSignalSpy       aborted(&agent, &QSocAgent::runAborted);
        QSignalSpy       completed(&agent, &QSocAgent::runComplete);
        QSignalSpy       errors(&agent, &QSocAgent::runError);

        agent.runStream(QStringLiteral("service lifetime"));
        QTRY_COMPARE_WITH_TIMEOUT(server.requestCount(), 1, 5000);
        delete service;

        QTRY_COMPARE_WITH_TIMEOUT(errors.count(), 1, 1000);
        QCOMPARE(errors.at(0).at(0).toString(), QStringLiteral("LLM service destroyed"));
        QCOMPARE(aborted.count(), 0);
        QCOMPARE(completed.count(), 0);
        QVERIFY(!agent.isRunning());
        const json history = agent.getMessages();
        QCOMPARE(history.size(), size_t(1));
        QCOMPARE(history[0].value("role", std::string()), std::string("user"));
        QCOMPARE(history[0].value("content", std::string()), std::string("service lifetime"));

        QTest::qWait(50);
        QCOMPARE(errors.count(), 1);
        QVERIFY(agent.getMessages() == history);
    }

    void lateSignalsFromPreviousServiceDoNotTouchReplacementRun()
    {
        MockServer oldServer;
        MockServer newServer;
        QVERIFY(oldServer.listen());
        QVERIFY(newServer.listen());
        oldServer.enqueueHeldRequest();
        newServer.enqueueHeldRequest();
        QLLMService oldService;
        QLLMService newService;
        configureService(oldService, oldServer);
        configureService(newService, newServer);
        QSocToolRegistry registry;
        QSocAgent        agent(nullptr, &oldService, &registry, testConfig());
        QSignalSpy       aborted(&agent, &QSocAgent::runAborted);
        QSignalSpy       completed(&agent, &QSocAgent::runComplete);
        QSignalSpy       errors(&agent, &QSocAgent::runError);

        agent.runStream(QStringLiteral("old run"));
        QTRY_COMPARE_WITH_TIMEOUT(oldServer.requestCount(), 1, 5000);
        agent.abortAndDiscardPendingRequests();
        QCOMPARE(aborted.count(), 1);

        agent.setLLMService(&newService);
        agent.runStream(QStringLiteral("replacement run"));
        QTRY_COMPARE_WITH_TIMEOUT(newServer.requestCount(), 1, 5000);
        const json replacementHistory = agent.getMessages();

        oldService.streamChunk(QStringLiteral("stale content"));
        oldService.streamReasoningChunk(QStringLiteral("stale reasoning"));
        oldService.streamError(QStringLiteral("[HTTP 401] stale error"));
        oldService.streamComplete(
            json{
                {"choices",
                 json::array(
                     {{{"message", {{"role", "assistant"}, {"content", "stale completion"}}}}})}});
        QCoreApplication::processEvents();

        QVERIFY(agent.isRunning());
        QVERIFY(agent.getMessages() == replacementHistory);
        QCOMPARE(oldServer.requestCount(), 1);
        QCOMPARE(newServer.requestCount(), 1);
        QCOMPARE(aborted.count(), 1);
        QCOMPARE(completed.count(), 0);
        QCOMPARE(errors.count(), 0);

        agent.abortAndDiscardPendingRequests();
        QCOMPARE(aborted.count(), 2);
        QVERIFY(!agent.isRunning());
    }

    void agentToolCancellationTargetsOnlyCurrentCall()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueHeldRequest();
        QTemporaryDir configDir;
        QVERIFY(configDir.isValid());
        QFile configFile(configDir.filePath(QStringLiteral("qsoc.yml")));
        QVERIFY(configFile.open(QIODevice::WriteOnly | QIODevice::Text));
        const QByteArray yaml = QByteArrayLiteral(
                                    "llm:\n"
                                    "  model: test-model\n"
                                    "  models:\n"
                                    "    test-model:\n"
                                    "      url: ")
                                + server.url().toString().toUtf8()
                                + QByteArrayLiteral("\n      timeout: 10000\n");
        QCOMPARE(configFile.write(yaml), yaml.size());
        configFile.close();

        const bool       hadQsocHome = qEnvironmentVariableIsSet("QSOC_HOME");
        const bool       hadXdgHome  = qEnvironmentVariableIsSet("XDG_CONFIG_HOME");
        const QByteArray oldQsocHome = qgetenv("QSOC_HOME");
        const QByteArray oldXdgHome  = qgetenv("XDG_CONFIG_HOME");
        qputenv("QSOC_HOME", configDir.path().toUtf8());
        qputenv("XDG_CONFIG_HOME", configDir.path().toUtf8());
        const auto  restoreEnvironment = qScopeGuard([=]() {
            hadQsocHome ? qputenv("QSOC_HOME", oldQsocHome) : qunsetenv("QSOC_HOME");
            hadXdgHome ? qputenv("XDG_CONFIG_HOME", oldXdgHome) : qunsetenv("XDG_CONFIG_HOME");
        });
        QSocConfig  serviceConfig;
        QLLMService service(nullptr, &serviceConfig);
        QVERIFY(service.hasEndpoint());
        QSocAgentDefinitionRegistry definitions;
        definitions.registerBuiltins();
        QSocSubAgentTaskSource tasks;
        QSocToolRegistry       registry;
        QSocAgentConfig        config = testConfig();
        config.autoBackgroundMs       = 0;
        QSocToolAgent tool(nullptr, &service, &registry, config, &definitions, &tasks);
        registry.registerTool(&tool);

        const QString unrelatedId = tasks.registerRun(
            QStringLiteral("unrelated"),
            QStringLiteral("general-purpose"),
            new QSocAgent(nullptr, nullptr, nullptr, testConfig()));
        QObject owner;
        bool    cancellationRequested = false;
        server.setRequestObserver([&](int requestIndex) {
            if (requestIndex == 0) {
                cancellationRequested = true;
                registry.abortCalls(&owner);
            }
        });

        QElapsedTimer elapsed;
        elapsed.start();
        const QString raw = registry.executeTool(
            QStringLiteral("agent"),
            json{
                {"subagent_type", "general-purpose"},
                {"description", "cancel target"},
                {"prompt", "wait for cancellation"},
                {"run_in_background", false}},
            &owner);
        const json response = json::parse(raw.toStdString());

        QVERIFY(cancellationRequested);
        QVERIFY2(elapsed.elapsed() < 2000, "foreground cancellation did not terminate promptly");
        /* Cut off mid-work: what the child had already done is unknown. */
        QCOMPARE(response.value("status", std::string()), std::string("uncertain"));
        QVERIFY(response.contains("task_id"));
        const QString targetId = QString::fromStdString(response["task_id"].get<std::string>());
        QVERIFY(targetId != unrelatedId);
        QSocTask::Row targetRow;
        QSocTask::Row unrelatedRow;
        QVERIFY(tasks.findRow(targetId, &targetRow));
        QVERIFY(tasks.findRow(unrelatedId, &unrelatedRow));
        /* Same fact as the `uncertain` return above: cut off, effects
         * unknown. `Failed` here would invite a blind retry. */
        QCOMPARE(targetRow.status, QSocTask::Status::Aborted);
        QCOMPARE(unrelatedRow.status, QSocTask::Status::Pending);
        QVERIFY(unrelatedRow.canKill);
        QCOMPARE(tasks.countRunning(), 0);
        QCOMPARE(server.requestCount(), 1);
    }

    void abortAfterCorrectionKeepsOnlyAcceptedAndCurrentText()
    {
        MockServer server;
        QVERIFY(server.listen());
        SideEffectTool tool;
        const json     call
            = {{"content", "accepted "}, {"tool_calls", buildToolCalls({tool.getName()})}};
        server.enqueueDeltas({call}, QStringLiteral("tool_calls"), true);
        server.enqueueDeltas({json{{"content", "discarded "}}}, QStringLiteral("length"), true);
        server.enqueueHeldRequest();

        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        registry.registerTool(&tool);
        QSocAgent              parent(nullptr, &service, &registry, testConfig());
        QSocSubAgentTaskSource tasks;
        tasks.enableMessaging(&parent);
        auto config       = testConfig();
        config.isSubAgent = true;
        auto      *child  = new QSocAgent(nullptr, &service, &registry, config);
        const auto first
            = tasks.registerRun(QStringLiteral("worker"), QStringLiteral("general-purpose"), child);
        tasks.markCompleted(first, QStringLiteral("ready"));
        child->setMessages(json::array({{{"role", "user"}, {"content", "run once"}}}));
        QSignalSpy aborted(child, &QSocAgent::runAborted);
        QSignalSpy terminal(&tasks, &QSocTaskSource::taskTerminal);

        const auto id = tasks.startFollowup(child);
        QVERIFY(!id.isEmpty());
        QTRY_COMPARE_WITH_TIMEOUT(server.requestCount(), 3, 5000);
        service.streamChunk(QStringLiteral("current"));
        QVERIFY(tasks.killTask(id));
        QTRY_COMPARE_WITH_TIMEOUT(terminal.count(), 1, 5000);
        QCOMPARE(tool.executeCount(), 1);
        QCOMPARE(aborted.count(), 1);
        QCOMPARE(terminal.first().at(0).toString(), id);
        QCOMPARE(terminal.first().at(2).toString(), QStringLiteral("accepted current"));
        QCOMPARE(aborted.first().first().toString(), QStringLiteral("accepted current"));
    }

    void partialStreamAbortPreservesChunkOrder()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueHeldRequest();
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        QSocAgent        agent(nullptr, &service, &registry, testConfig());
        QSignalSpy       chunks(&agent, &QSocAgent::contentChunk);
        QSignalSpy       reasoning(&agent, &QSocAgent::reasoningChunk);
        QSignalSpy       aborted(&agent, &QSocAgent::runAborted);
        QSignalSpy       completed(&agent, &QSocAgent::runComplete);
        QSignalSpy       errors(&agent, &QSocAgent::runError);

        agent.runStream(QStringLiteral("partial request"));
        QTRY_COMPARE_WITH_TIMEOUT(server.requestCount(), 1, 5000);
        service.streamChunk(QStringLiteral("first "));
        service.streamReasoningChunk(QStringLiteral("analysis"));
        service.streamChunk(QStringLiteral("second"));

        QCOMPARE(reasoning.count(), 1);
        QCOMPARE(reasoning.first().first().toString(), QStringLiteral("analysis"));
        QCOMPARE(chunks.count(), 2);
        QCOMPARE(chunks.at(0).at(0).toString(), QStringLiteral("first "));
        QCOMPARE(chunks.at(1).at(0).toString(), QStringLiteral("second"));
        agent.abortAndDiscardPendingRequests();

        QCOMPARE(aborted.count(), 1);
        QCOMPARE(aborted.at(0).at(0).toString(), QStringLiteral("first second"));
        QCOMPARE(completed.count(), 0);
        QCOMPARE(errors.count(), 0);
        const json history = agent.getMessages();
        QCOMPARE(history.size(), size_t(1));
        QCOMPARE(history[0].value("content", std::string()), std::string("partial request"));
        QTRY_VERIFY_WITH_TIMEOUT(service.findChildren<QNetworkReply *>().isEmpty(), 3000);
    }

    void hardStopDuringBlockingToolPreservesBatch()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueHeldRequest();
        server.enqueueHeldRequest();
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        BlockingTool     tool;
        registry.registerTool(&tool);
        QSocAgent  agent(nullptr, &service, &registry, testConfig());
        QSignalSpy aborted(&agent, &QSocAgent::runAborted);
        QSignalSpy completed(&agent, &QSocAgent::runComplete);
        QSignalSpy errors(&agent, &QSocAgent::runError);
        bool       replacementStarted = false;

        tool.setEntered([&]() {
            QTimer::singleShot(0, &agent, [&]() { agent.abortAndDiscardPendingRequests(); });
        });
        connect(&agent, &QSocAgent::runAborted, &agent, [&]() {
            if (!replacementStarted) {
                replacementStarted = true;
                agent.runStream(QStringLiteral("replacement request"));
            }
        });

        agent.runStream(QStringLiteral("tool request"));
        QTRY_COMPARE_WITH_TIMEOUT(server.requestCount(), 1, 5000);
        service.streamComplete(toolCallResponse(tool.getName()));

        QCOMPARE(tool.executeCount(), 1);
        QVERIFY(tool.cancelled());
        QVERIFY(!tool.timedOut());
        QCOMPARE(aborted.count(), 1);
        QCOMPARE(completed.count(), 0);
        QCOMPARE(errors.count(), 0);
        QTRY_COMPARE_WITH_TIMEOUT(server.requestCount(), 2, 5000);
        QVERIFY(agent.isRunning());
        const json history = agent.getMessages();
        QCOMPARE(history.size(), size_t(4));
        QCOMPARE(history[0].value("content", std::string()), std::string("tool request"));
        QCOMPARE(history[1].value("role", std::string()), std::string("assistant"));
        QCOMPARE(history[2].value("tool_call_id", std::string()), std::string("call_0"));
        QVERIFY(toolBatchHasExactlyOneResultPerCall(history, 1));
        const QString interrupted = QString::fromStdString(
            history[2].value("content", std::string()));
        QVERIFY(interrupted.contains(QStringLiteral("Completion is uncertain")));
        QVERIFY(interrupted.contains(QStringLiteral("side effects may have occurred")));
        QVERIFY(interrupted.contains(QStringLiteral("Verify current state before retrying")));
        QCOMPARE(history[2].value("_qsoc_tool_state", std::string()), std::string("uncertain"));
        QVERIFY(!interrupted.contains(QStringLiteral("Tool reported")));
        QVERIFY(!interrupted.contains(QStringLiteral("cancelled"), Qt::CaseInsensitive));
        QCOMPARE(history[3].value("content", std::string()), std::string("replacement request"));
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        QVERIFY(agent.getMessages() == history);

        agent.abortAndDiscardPendingRequests();
        QCOMPARE(aborted.count(), 2);
        QVERIFY(!agent.isRunning());
        QTRY_VERIFY_WITH_TIMEOUT(service.findChildren<QNetworkReply *>().isEmpty(), 3000);
    }

    void queuedRunDuringToolCancellationContinues()
    {
        MockServer server;
        QVERIFY(server.listen());
        BlockingTool tool;
        server.enqueueToolCall(tool.getName());
        server.enqueueStream(QStringLiteral("queued complete"));
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        registry.registerTool(&tool);
        QSocAgent  agent(nullptr, &service, &registry, testConfig());
        QSignalSpy aborted(&agent, &QSocAgent::runAborted);
        QSignalSpy completed(&agent, &QSocAgent::runComplete);
        QSignalSpy errors(&agent, &QSocAgent::runError);

        tool.setEntered([&]() { agent.runStream(QStringLiteral("queued request")); });

        agent.runStream(QStringLiteral("tool request"));
        QTRY_COMPARE_WITH_TIMEOUT(completed.count(), 1, 5000);

        QCOMPARE(tool.executeCount(), 1);
        QVERIFY(tool.cancelled());
        QVERIFY(!tool.timedOut());
        QCOMPARE(server.requestCount(), 2);
        QCOMPARE(lastUserMessage(server, 1), QStringLiteral("queued request"));
        QCOMPARE(completed.at(0).at(0).toString(), QStringLiteral("queued complete"));
        QCOMPARE(aborted.count(), 0);
        QCOMPARE(errors.count(), 0);
        QVERIFY(!agent.isRunning());

        const json history = agent.getMessages();
        QCOMPARE(history.size(), size_t(5));
        QCOMPARE(history[0].value("content", std::string()), std::string("tool request"));
        QCOMPARE(history[1].value("role", std::string()), std::string("assistant"));
        QCOMPARE(history[2].value("tool_call_id", std::string()), std::string("call_0"));
        QVERIFY(toolBatchHasExactlyOneResultPerCall(history, 1));
        const QString interrupted = QString::fromStdString(
            history[2].value("content", std::string()));
        QVERIFY(interrupted.contains(QStringLiteral("Completion is uncertain")));
        QVERIFY(interrupted.contains(QStringLiteral("side effects may have occurred")));
        QVERIFY(interrupted.contains(QStringLiteral("Tool reported: cancelled")));
        QVERIFY(interrupted.endsWith(QStringLiteral("Verify current state before retrying.")));
        QCOMPARE(history[2].value("_qsoc_tool_state", std::string()), std::string("uncertain"));
        QCOMPARE(history[3].value("content", std::string()), std::string("queued request"));
        QCOMPARE(history[4].value("content", std::string()), std::string("queued complete"));
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        QCOMPARE(completed.count(), 1);
        QCOMPARE(aborted.count(), 0);
        QCOMPARE(errors.count(), 0);
        QTRY_VERIFY_WITH_TIMEOUT(service.findChildren<QNetworkReply *>().isEmpty(), 3000);
    }

    void queuedRunPreservesCompletedToolBatch()
    {
        MockServer server;
        QVERIFY(server.listen());
        SideEffectTool effect;
        BlockingTool   pending;
        server.enqueueToolCalls({effect.getName(), pending.getName()});
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        registry.registerTool(&effect);
        registry.registerTool(&pending);
        QSocAgent  agent(nullptr, &service, &registry, testConfig());
        QSignalSpy aborted(&agent, &QSocAgent::runAborted);
        QSignalSpy completed(&agent, &QSocAgent::runComplete);
        QSignalSpy errors(&agent, &QSocAgent::runError);
        bool       queued = false;

        connect(&agent, &QSocAgent::toolResult, &agent, [&](const QString &name, const QString &) {
            if (name == effect.getName() && !queued) {
                queued = true;
                agent.runStream(QStringLiteral("queued request"));
            }
        });
        server.setRequestObserver([&](int requestIndex) {
            if (requestIndex == 0) {
                return;
            }
            if (requestIndex > 1) {
                server.enqueueStream(QStringLiteral("queued complete"));
                return;
            }
            const json messages
                = json::parse(server.requestBody(requestIndex).toStdString()).at("messages");
            const auto assistant
                = std::find_if(messages.begin(), messages.end(), [](const json &message) {
                      return message.value("role", std::string()) == "assistant"
                             && message.contains("tool_calls");
                  });
            const bool closed = assistant != messages.end()
                                && toolBatchHasExactlyOneResultPerCall(
                                    messages,
                                    static_cast<json::size_type>(assistant - messages.begin()));
            if (closed) {
                server.enqueueStream(QStringLiteral("queued complete"));
            } else {
                server.enqueueToolCall(effect.getName());
            }
        });

        agent.runStream(QStringLiteral("tool request"));
        QTRY_COMPARE_WITH_TIMEOUT(completed.count(), 1, 5000);

        QCOMPARE(effect.executeCount(), 1);
        QCOMPARE(pending.executeCount(), 0);
        QCOMPARE(server.requestCount(), 2);
        QCOMPARE(aborted.count(), 0);
        QCOMPARE(errors.count(), 0);

        const json payload  = json::parse(server.requestBody(1).toStdString());
        const json messages = payload.at("messages");
        const auto assistant
            = std::find_if(messages.begin(), messages.end(), [](const json &message) {
                  return message.value("role", std::string()) == "assistant"
                         && message.contains("tool_calls");
              });
        QVERIFY(assistant != messages.end());
        const auto batchStart = static_cast<json::size_type>(assistant - messages.begin());
        QVERIFY(messages.size() >= batchStart + 4);
        QVERIFY(toolBatchHasExactlyOneResultPerCall(messages, batchStart));
        QCOMPARE(messages[batchStart + 1].value("tool_call_id", std::string()), std::string("call_0"));
        QCOMPARE(
            messages[batchStart + 1].value("content", std::string()),
            std::string("effect recorded"));
        QCOMPARE(messages[batchStart + 2].value("tool_call_id", std::string()), std::string("call_1"));
        QVERIFY(
            QString::fromStdString(messages[batchStart + 2].value("content", std::string()))
                .contains(QStringLiteral("not executed"), Qt::CaseInsensitive));
        QVERIFY(!messages[batchStart + 2].contains("_qsoc_tool_state"));
        QCOMPARE(
            messages[batchStart + 3].value("content", std::string()), std::string("queued request"));
        server.setRequestObserver({});
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        QVERIFY(!agent.isRunning());
        QCOMPARE(completed.count(), 1);
        QCOMPARE(aborted.count(), 0);
        QCOMPARE(errors.count(), 0);
        QTRY_VERIFY_WITH_TIMEOUT(service.findChildren<QNetworkReply *>().isEmpty(), 3000);
    }

    void queuedRunClosesToolBatchBeforeAttachment()
    {
        MockServer server;
        QVERIFY(server.listen());
        AttachmentTool attachment;
        BlockingTool   pending;
        server.enqueueToolCalls({attachment.getName(), pending.getName()});
        server.enqueueStream(QStringLiteral("queued complete"));
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        registry.registerTool(&attachment);
        registry.registerTool(&pending);
        QSocAgent agent(nullptr, &service, &registry, testConfig());

        connect(&agent, &QSocAgent::toolResult, &agent, [&](const QString &name, const QString &) {
            if (name == attachment.getName()) {
                agent.runStream(QStringLiteral("queued request"));
            }
        });

        agent.runStream(QStringLiteral("tool request"));
        QTRY_COMPARE_WITH_TIMEOUT(server.requestCount(), 2, 5000);

        const json messages = json::parse(server.requestBody(1).toStdString()).at("messages");
        const auto assistant
            = std::find_if(messages.begin(), messages.end(), [](const json &message) {
                  return message.value("role", std::string()) == "assistant"
                         && message.contains("tool_calls");
              });
        QVERIFY(assistant != messages.end());
        const auto batchStart = static_cast<json::size_type>(assistant - messages.begin());
        QVERIFY(messages.size() >= batchStart + 5);
        QVERIFY(toolBatchHasExactlyOneResultPerCall(messages, batchStart));
        QCOMPARE(messages[batchStart + 1].value("tool_call_id", std::string()), std::string("call_0"));
        QCOMPARE(messages[batchStart + 2].value("tool_call_id", std::string()), std::string("call_1"));
        QCOMPARE(messages[batchStart + 3].value("role", std::string()), std::string("user"));
        QVERIFY(messages[batchStart + 3].at("content").is_array());
        QCOMPARE(
            messages[batchStart + 4].value("content", std::string()), std::string("queued request"));

        agent.abortAndDiscardPendingRequests();
        QTRY_VERIFY_WITH_TIMEOUT(service.findChildren<QNetworkReply *>().isEmpty(), 3000);
    }

    void registryRebindRejectsPendingCall()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueHeldRequest();
        server.enqueueHeldRequest();
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry oldRegistry;
        QSocToolRegistry newRegistry;
        PolicyTool       oldTool(true);
        PolicyTool       newTool(false);
        oldRegistry.registerTool(&oldTool);
        newRegistry.registerTool(&newTool);
        QSocAgentConfig config = testConfig();
        config.planMode        = true;
        /* A sub-agent's offer follows plan mode, which tells the registries apart. */
        config.isSubAgent = true;
        QSocAgent  agent(nullptr, &service, &oldRegistry, config);
        QSignalSpy aborted(&agent, &QSocAgent::runAborted);
        QSignalSpy completed(&agent, &QSocAgent::runComplete);
        QSignalSpy errors(&agent, &QSocAgent::runError);
        QSignalSpy results(&agent, &QSocAgent::toolResult);

        agent.runStream(QStringLiteral("old registry request"));
        QTRY_COMPARE_WITH_TIMEOUT(server.requestCount(), 1, 5000);
        QVERIFY(requestAdvertisesTool(server, 0, oldTool.getName()));
        agent.setToolRegistry(&newRegistry);
        const auto stopConnection = connect(
            &agent, &QSocAgent::toolResult, &agent, [&](const QString &name, const QString &) {
                if (name == oldTool.getName()) {
                    agent.abortAndDiscardPendingRequests();
                }
            });
        service.streamComplete(toolCallResponse(oldTool.getName()));
        disconnect(stopConnection);

        QCOMPARE(oldTool.executeCount(), 0);
        QCOMPARE(newTool.executeCount(), 0);
        QCOMPARE(aborted.count(), 1);
        QCOMPARE(completed.count(), 0);
        QCOMPARE(errors.count(), 0);
        QCOMPARE(results.count(), 1);
        QCOMPARE(
            QSocTool::classifyResult(results.first().at(1).toString()),
            QSocToolResultStatus::Failed);

        agent.runStream(QStringLiteral("new registry request"));
        QTRY_COMPARE_WITH_TIMEOUT(server.requestCount(), 2, 5000);
        QVERIFY(!requestAdvertisesTool(server, 1, newTool.getName()));
        agent.abortAndDiscardPendingRequests();
        QCOMPARE(aborted.count(), 2);
        QVERIFY(!agent.isRunning());
        QTRY_VERIFY_WITH_TIMEOUT(service.findChildren<QNetworkReply *>().isEmpty(), 3000);
    }

    void hardStopCancelsSynchronousRunWithoutMutation()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueHeldRequest();
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        QSocAgent        agent(nullptr, &service, &registry, testConfig());
        server.setRequestObserver([&](int requestIndex) {
            if (requestIndex == 0) {
                agent.abortAndDiscardPendingRequests();
            }
        });

        QCOMPARE(agent.run(QStringLiteral("sync request")), QStringLiteral("[Agent aborted]"));
        QCOMPARE(server.requestCount(), 1);
        QVERIFY(!agent.isRunning());
        QVERIFY(!agent.queueRequest(QStringLiteral("late request")));

        const json history = agent.getMessages();
        QCOMPARE(history.size(), size_t(1));
        QCOMPARE(history[0].value("role", std::string()), std::string("user"));
        QCOMPARE(history[0].value("content", std::string()), std::string("sync request"));

        server.setRequestObserver({});
        QVERIFY2(server.releaseHeldRequest(), "sync transport was closed instead of drained");
        QTRY_VERIFY_WITH_TIMEOUT(service.findChildren<QNetworkReply *>().isEmpty(), 3000);
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        QVERIFY(agent.getMessages() == history);
        QCOMPARE(server.requestCount(), 1);
    }

    void hardStopDoesNotAccountGoalUsage()
    {
        QTemporaryDir goalDir;
        QVERIFY(goalDir.isValid());
        QSocGoalCatalog catalog;
        catalog.load(goalDir.path());
        QString goalError;
        QVERIFY(catalog.create(QStringLiteral("verify cancellation"), 0, &goalError));
        const auto before = catalog.current();
        QVERIFY(before.has_value());
        const QByteArray yamlBefore = readFile(catalog.projectFilePath());
        const QByteArray logBefore  = readFile(catalog.logFilePath());
        QSignalSpy       goalChanged(&catalog, &QSocGoalCatalog::goalChanged);
        goalChanged.clear();

        MockServer server;
        QVERIFY(server.listen());
        server.enqueueHeldRequest();
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        QSocAgent        agent(nullptr, &service, &registry, testConfig());
        agent.setGoalCatalog(&catalog);
        server.setRequestObserver([&](int requestIndex) {
            if (requestIndex == 0) {
                QTimer::singleShot(1100, &agent, [&]() { agent.abortAndDiscardPendingRequests(); });
            }
        });

        QCOMPARE(agent.run(QStringLiteral("goal request")), QStringLiteral("[Agent aborted]"));
        const auto after = catalog.current();
        QVERIFY(after.has_value());
        QCOMPARE(after->tokensUsed, before->tokensUsed);
        QCOMPARE(after->secondsUsed, before->secondsUsed);
        QCOMPARE(after->updatedAt, before->updatedAt);
        QCOMPARE(goalChanged.count(), 0);
        QCOMPARE(readFile(catalog.projectFilePath()), yamlBefore);
        QCOMPARE(readFile(catalog.logFilePath()), logBefore);

        server.setRequestObserver({});
        QVERIFY2(server.releaseHeldRequest(), "sync transport was closed instead of drained");
        QTRY_VERIFY_WITH_TIMEOUT(service.findChildren<QNetworkReply *>().isEmpty(), 3000);
        QCOMPARE(goalChanged.count(), 0);
        QCOMPARE(readFile(catalog.projectFilePath()), yamlBefore);
        QCOMPARE(readFile(catalog.logFilePath()), logBefore);
    }

    void hardStopDuringCompactionDoesNotCommitOrSendMainRequest()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueHeldRequest();
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        QSocAgentConfig  config     = testConfig();
        config.maxContextTokens     = 10000;
        config.reservedOutputTokens = 0;
        config.pruneThreshold       = 0.99;
        config.compactThreshold     = 0.01;
        config.keepRecentMessages   = 2;
        QSocAgent  agent(nullptr, &service, &registry, config);
        QSignalSpy aborted(&agent, &QSocAgent::runAborted);
        QSignalSpy completed(&agent, &QSocAgent::runComplete);
        QSignalSpy errors(&agent, &QSocAgent::runError);

        json initial = json::array();
        for (int index = 0; index < 8; ++index) {
            const QString role = index % 2 == 0 ? QStringLiteral("user")
                                                : QStringLiteral("assistant");
            initial.push_back(
                {{"role", role.toStdString()},
                 {"content", QString(800, QLatin1Char('a' + index)).toStdString()}});
        }
        agent.setMessages(initial);
        server.setRequestObserver([&](int requestIndex) {
            if (requestIndex == 0) {
                agent.abortAndDiscardPendingRequests();
            }
        });

        agent.runStream(QStringLiteral("current request"));
        QCOMPARE(server.requestCount(), 1);
        const json compactRequest = json::parse(server.requestBody(0).toStdString());
        QVERIFY(compactRequest.contains("stream"));
        QVERIFY(!compactRequest["stream"].get<bool>());
        QCOMPARE(aborted.count(), 1);
        QCOMPARE(completed.count(), 0);
        QCOMPARE(errors.count(), 0);
        QVERIFY(!agent.isRunning());

        json expected = initial;
        expected.push_back({{"role", "user"}, {"content", "current request"}});
        QVERIFY(agent.getMessages() == expected);
        server.setRequestObserver({});
        QVERIFY2(server.releaseHeldRequest(), "compaction transport was closed instead of drained");
        QTRY_VERIFY_WITH_TIMEOUT(service.findChildren<QNetworkReply *>().isEmpty(), 3000);
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        QVERIFY(agent.getMessages() == expected);
        QCOMPARE(server.requestCount(), 1);
    }

    void retryingObserverMayStartNewRun()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueError(503);
        server.enqueueHeldRequest();
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        QSocAgent        agent(nullptr, &service, &registry, testConfig());
        QSignalSpy       retrying(&agent, &QSocAgent::retrying);
        QSignalSpy       aborted(&agent, &QSocAgent::runAborted);
        QSignalSpy       completed(&agent, &QSocAgent::runComplete);
        QSignalSpy       errors(&agent, &QSocAgent::runError);
        bool             startedReplacement = false;

        connect(&agent, &QSocAgent::retrying, &agent, [&]() {
            if (!startedReplacement) {
                startedReplacement = true;
                agent.runStream(QStringLiteral("replacement request"));
            }
        });

        agent.runStream(QStringLiteral("first request"));
        QTRY_COMPARE_WITH_TIMEOUT(server.requestCount(), 2, 5000);
        QCOMPARE(lastUserMessage(server, 0), QStringLiteral("first request"));
        QCOMPARE(lastUserMessage(server, 1), QStringLiteral("replacement request"));

        QTest::qWait(3500);
        QCOMPARE(server.requestCount(), 2);
        QVERIFY(agent.isRunning());
        QCOMPARE(retrying.count(), 1);
        QCOMPARE(aborted.count(), 0);
        QCOMPARE(completed.count(), 0);
        QCOMPARE(errors.count(), 0);

        agent.abort();
        QTRY_COMPARE_WITH_TIMEOUT(aborted.count(), 1, 1500);
        QVERIFY(!agent.isRunning());
    }

    void abortedObserverMayStartNewRun()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueError(503);
        server.enqueueStream(QStringLiteral("second complete"));
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        QSocAgent        agent(nullptr, &service, &registry, testConfig());
        QSignalSpy       retrying(&agent, &QSocAgent::retrying);
        QSignalSpy       aborted(&agent, &QSocAgent::runAborted);
        QSignalSpy       completed(&agent, &QSocAgent::runComplete);
        QSignalSpy       errors(&agent, &QSocAgent::runError);

        connect(&agent, &QSocAgent::retrying, &agent, [&]() {
            QTimer::singleShot(0, &agent, &QSocAgent::abort);
        });
        connect(&agent, &QSocAgent::runAborted, &agent, [&]() {
            agent.runStream(QStringLiteral("second request"));
        });

        agent.runStream(QStringLiteral("first request"));
        QTRY_COMPARE_WITH_TIMEOUT(retrying.count(), 1, 5000);
        QTRY_COMPARE_WITH_TIMEOUT(aborted.count(), 1, 1500);
        QTRY_COMPARE_WITH_TIMEOUT(completed.count(), 1, 5000);
        QCOMPARE(completed.at(0).at(0).toString(), QStringLiteral("second complete"));
        QCOMPARE(lastUserMessage(server, 0), QStringLiteral("first request"));
        QCOMPARE(lastUserMessage(server, 1), QStringLiteral("second request"));
        QCOMPARE(errors.count(), 0);

        QTest::qWait(3500);
        QVERIFY(!agent.isRunning());
        QCOMPARE(server.requestCount(), 2);
        QCOMPARE(aborted.count(), 1);
        QCOMPARE(completed.count(), 1);
        QCOMPARE(errors.count(), 0);
    }

    void activeAbortObserverMayDeleteAgent()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueHeldRequest();
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry  registry;
        AbortCountingTool tool;
        registry.registerTool(&tool);
        auto               *agent = new QSocAgent(nullptr, &service, &registry, testConfig());
        QPointer<QSocAgent> owner(agent);
        QSignalSpy          aborted(agent, &QSocAgent::runAborted);

        connect(agent, &QSocAgent::runAborted, &service, [agent]() { delete agent; });

        agent->runStream(QStringLiteral("active request"));
        QTRY_COMPARE_WITH_TIMEOUT(server.requestCount(), 1, 5000);
        agent->abort();

        QCOMPARE(aborted.count(), 1);
        QVERIFY(owner.isNull());
        QCOMPARE(tool.abortCount(), 0);
    }

    void activeAbortObserverMayStartNewRun()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueHeldRequest();
        server.enqueueStream(QStringLiteral("second complete"));
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry  registry;
        AbortCountingTool tool;
        registry.registerTool(&tool);
        QSocAgent  agent(nullptr, &service, &registry, testConfig());
        QSignalSpy aborted(&agent, &QSocAgent::runAborted);
        QSignalSpy completed(&agent, &QSocAgent::runComplete);
        QSignalSpy errors(&agent, &QSocAgent::runError);

        connect(&agent, &QSocAgent::runAborted, &agent, [&]() {
            agent.runStream(QStringLiteral("second request"));
        });

        agent.runStream(QStringLiteral("first request"));
        QTRY_COMPARE_WITH_TIMEOUT(server.requestCount(), 1, 5000);
        agent.abort();

        QTRY_COMPARE_WITH_TIMEOUT(completed.count(), 1, 5000);
        QCOMPARE(completed.at(0).at(0).toString(), QStringLiteral("second complete"));
        QCOMPARE(server.requestCount(), 2);
        QCOMPARE(lastUserMessage(server, 1), QStringLiteral("second request"));
        QCOMPARE(aborted.count(), 1);
        QCOMPARE(errors.count(), 0);
        QCOMPARE(tool.abortCount(), 0);
    }

    void deletingAgentCancelsPendingRetry()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueError(503);
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry    registry;
        auto               *agent = new QSocAgent(nullptr, &service, &registry, testConfig());
        QPointer<QSocAgent> owner(agent);
        QSignalSpy          retrying(agent, &QSocAgent::retrying);

        agent->runStream(QStringLiteral("pending retry"));
        QTRY_COMPARE_WITH_TIMEOUT(retrying.count(), 1, 5000);
        delete agent;

        QVERIFY(owner.isNull());
        QTest::qWait(3500);
        QCOMPARE(server.requestCount(), 1);
    }

    void slowFinalAnswerDoesNotRequestAnotherTurn()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueStream(QStringLiteral("done"));
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        QSocAgentConfig  config = testConfig();
        config.autoStatusCheck  = true;
        QSocAgent  agent(nullptr, &service, &registry, config);
        QSignalSpy stalled(&agent, &QSocAgent::stuckDetected);
        QSignalSpy completed(&agent, &QSocAgent::runComplete);
        agent.runStream(QStringLiteral("finish"));
        auto *monitor = agent.findChild<QLongTaskMonitor *>();
        QVERIFY(monitor);
        emit monitor->stalled(62000, 3);
        QCOMPARE(stalled.count(), 1);
        QCOMPARE(agent.pendingNotificationCount(), 0);
        QTRY_COMPARE_WITH_TIMEOUT(completed.count(), 1, 5000);
        QCOMPARE(server.requestCount(), 1);
        QVERIFY(!agent.isRunning());
    }

    void watchdogNotificationPreservesRequestBoundary_data()
    {
        QTest::addColumn<bool>("workspaceFailed");
        QTest::newRow("healthy_workspace") << false;
        QTest::newRow("failed_workspace") << true;
    }

    void watchdogNotificationPreservesRequestBoundary()
    {
        QFETCH(bool, workspaceFailed);
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueToolCall(QStringLiteral("side_effect_tool"));
        server.enqueueStream(QStringLiteral("status received"));
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        SideEffectTool   effect;
        registry.registerTool(&effect);
        QSocAgentConfig config = testConfig();
        config.autoStatusCheck = true;
        QSocAgent  agent(nullptr, &service, &registry, config);
        QSignalSpy aborted(&agent, &QSocAgent::runAborted);
        QSignalSpy completed(&agent, &QSocAgent::runComplete);
        QSignalSpy errors(&agent, &QSocAgent::runError);
        int        boundaries = 0;
        bool       notified   = false;
        agent.setRequestBoundaryHandler([&] { ++boundaries; });
        agent.setWorkspaceHealthProbe([&]() -> QString {
            if (!notified) {
                auto *monitor = agent.findChild<QLongTaskMonitor *>();
                if (monitor != nullptr) {
                    notified = true;
                    emit monitor->stalled(30000, 3);
                }
            }
            return workspaceFailed ? QStringLiteral("remote workspace unavailable") : QString();
        });

        agent.runStream(QStringLiteral("check workspace"));
        QTRY_COMPARE_WITH_TIMEOUT(aborted.count() + completed.count() + errors.count(), 1, 5000);
        QVERIFY(notified);
        QCOMPARE(boundaries, 1);
        QCOMPARE(errors.count(), 0);
        QCOMPARE(aborted.count(), workspaceFailed ? 1 : 0);
        QCOMPARE(completed.count(), workspaceFailed ? 0 : 1);
        QCOMPARE(effect.executeCount(), workspaceFailed ? 0 : 1);
        QCOMPARE(server.requestCount(), workspaceFailed ? 1 : 2);
        if (!workspaceFailed) {
            QVERIFY(!server.requestBody(1).contains("No progress detected"));
        }
        QVERIFY(!agent.isRunning());
    }

    /* A sibling can replace a shared remote transport while this run waits
     * for the model. The first observation of that new generation must close
     * the whole tool batch before any requested effect reaches dispatch. */
    void workspaceFenceStopsBeforeDispatchAndClosesTheBatch()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueToolCalls(
            {QStringLiteral("side_effect_tool"), QStringLiteral("side_effect_tool")});
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        SideEffectTool   effect;
        registry.registerTool(&effect);
        QSocAgent  agent(nullptr, &service, &registry, testConfig());
        QSignalSpy aborted(&agent, &QSocAgent::runAborted);
        QSignalSpy completed(&agent, &QSocAgent::runComplete);

        const QString reason     = QStringLiteral("the shared SSH transport was replaced");
        int           probeCalls = 0;
        agent.setWorkspaceHealthProbe([&]() -> QString {
            ++probeCalls;
            return reason;
        });

        agent.runStream(QStringLiteral("request two effects"));
        QTRY_COMPARE_WITH_TIMEOUT(aborted.count(), 1, 5000);

        QCOMPARE(effect.executeCount(), 0);
        QCOMPARE(probeCalls, 1);
        QCOMPARE(completed.count(), 0);
        QCOMPARE(server.requestCount(), 1);
        QCOMPARE(agent.takeStopNotice(), reason);

        const json history = agent.getMessages();
        QCOMPARE(history.size(), size_t(4));
        QVERIFY(toolBatchHasExactlyOneResultPerCall(history, 1));
        QCOMPARE(history[2].value("tool_call_id", std::string()), std::string("call_0"));
        QCOMPARE(history[3].value("tool_call_id", std::string()), std::string("call_1"));
        QCOMPARE(history[2].value("_qsoc_tool_state", std::string()), std::string("skipped"));
        QCOMPARE(history[3].value("_qsoc_tool_state", std::string()), std::string("skipped"));
    }

    /* A pre-tool hook runs a nested event loop. Losing continuity inside that
     * loop must be observed again before the requested effect is dispatched. */
    void workspaceFenceIsRecheckedAfterAPreToolHook()
    {
#ifdef Q_OS_WIN
        QSKIP("requires a POSIX shell (/bin/bash); not supported on Windows");
#endif
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueToolCall(QStringLiteral("side_effect_tool"));
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        SideEffectTool   effect;
        registry.registerTool(&effect);
        QSocAgent  agent(nullptr, &service, &registry, testConfig());
        QSignalSpy aborted(&agent, &QSocAgent::runAborted);

        HookCommandConfig command;
        command.command    = QStringLiteral("sleep 0.1");
        command.timeoutSec = 1;
        HookMatcherConfig matcher;
        matcher.matcher = QStringLiteral("side_effect_tool");
        matcher.commands.append(command);
        QSocHookConfig hookConfig;
        hookConfig.byEvent[QSocHookEvent::PreToolUse].append(matcher);
        QSocHookManager hooks;
        hooks.setConfig(hookConfig);
        agent.setHookManager(&hooks);

        const QString reason     = QStringLiteral("workspace changed during the pre-tool hook");
        bool          lost       = false;
        int           probeCalls = 0;
        agent.setWorkspaceHealthProbe([&]() -> QString {
            ++probeCalls;
            if (probeCalls == 1) {
                QTimer::singleShot(10, &agent, [&lost] { lost = true; });
            }
            return lost ? reason : QString();
        });

        agent.runStream(QStringLiteral("request one effect"));
        QTRY_COMPARE_WITH_TIMEOUT(aborted.count(), 1, 5000);

        QCOMPARE(effect.executeCount(), 0);
        QVERIFY2(probeCalls >= 2, "the workspace was not probed after the nested hook loop");
        QCOMPARE(agent.takeStopNotice(), reason);
    }

    /* Counterexample: the terminal path used to re-arm the notice from
     * ActiveRun, so a restarted run delivered it a second time. */
    void workspaceStopNoticeIsDeliveredOnce()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueToolCall(QStringLiteral("side_effect_tool"));
        server.enqueueStream(QStringLiteral("resumed complete"));
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        SideEffectTool   effect;
        registry.registerTool(&effect);
        QSocAgentConfig config = testConfig();
        config.maxTurns        = 4;
        QSocAgent  agent(nullptr, &service, &registry, config);
        QSignalSpy completed(&agent, &QSocAgent::runComplete);

        const QString reason     = QStringLiteral("remote workspace stopped answering");
        int           probeCalls = 0;
        agent.setWorkspaceHealthProbe([&]() -> QString {
            ++probeCalls;
            if (probeCalls > 1) {
                return {};
            }
            agent.queueRequest(QStringLiteral("keep going"));
            return reason;
        });

        QStringList queuedNotices;
        connect(&agent, &QSocAgent::processingQueuedRequest, &agent, [&](const QString &, int) {
            queuedNotices.append(agent.takeStopNotice());
        });
        QString noticeAtCompletion;
        connect(&agent, &QSocAgent::runComplete, &agent, [&](const QString &) {
            noticeAtCompletion = agent.takeStopNotice();
        });

        agent.runStream(QStringLiteral("start"));
        QTRY_COMPARE_WITH_TIMEOUT(completed.count(), 1, 5000);

        QVERIFY2(noticeAtCompletion.isEmpty(), "the notice was re-armed at run teardown");
        QCOMPARE(queuedNotices.size(), qsizetype(1));
        QCOMPARE(queuedNotices.at(0), reason);
        QCOMPARE(probeCalls, 1);
        QCOMPARE(effect.executeCount(), 0);
        QCOMPARE(server.requestCount(), 2);
    }

    /* The pre-dispatch fence publishes its reason before the abort signal, so
     * the signal consumer can take the exact notice that stopped the run. */
    void workspaceStopNoticeStillReachesTheAbortHandler()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueToolCall(QStringLiteral("side_effect_tool"));
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        SideEffectTool   effect;
        registry.registerTool(&effect);
        QSocAgent  agent(nullptr, &service, &registry, testConfig());
        QSignalSpy aborted(&agent, &QSocAgent::runAborted);
        QSignalSpy completed(&agent, &QSocAgent::runComplete);

        const QString reason     = QStringLiteral("remote workspace is unusable");
        int           probeCalls = 0;
        agent.setWorkspaceHealthProbe([&]() -> QString {
            ++probeCalls;
            return probeCalls == 1 ? QString() : reason;
        });

        QString abortNotice;
        connect(&agent, &QSocAgent::runAborted, &agent, [&](const QString &) {
            abortNotice = agent.takeStopNotice();
        });

        agent.runStream(QStringLiteral("start"));
        QTRY_COMPARE_WITH_TIMEOUT(aborted.count(), 1, 5000);

        QCOMPARE(abortNotice, reason);
        QCOMPARE(aborted.count(), 1);
        QCOMPARE(completed.count(), 0);
        QCOMPARE(probeCalls, 2);
        QCOMPARE(effect.executeCount(), 0);
        QCOMPARE(server.requestCount(), 1);
    }

    /* Counterexample: queued with queueRequest() the briefing went
     * through user_prompt_submit and a blocking hook dropped it. */
    void internalContinuationSurvivesABlockingPromptHook()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueToolCall(QStringLiteral("side_effect_tool"));
        server.enqueueStream(QStringLiteral("briefed"));
        QLLMService service;
        configureService(service, server);
        QSocToolRegistry registry;
        SideEffectTool   effect;
        registry.registerTool(&effect);
        QSocAgentConfig config = testConfig();
        config.maxTurns        = 4;
        QSocAgent  agent(nullptr, &service, &registry, config);
        QSignalSpy completed(&agent, &QSocAgent::runComplete);

        const QString phrase = QStringLiteral("treat every belief about remote state as stale");
        const QString brief  = QStringLiteral("The link was re-established, so ") + phrase
                               + QStringLiteral(" and re-check it before acting.");

        HookCommandConfig command;
        /* The hook also fires for the initial query, so it must block the
         * briefing only; an unconditional block would stop the run. */
        command.command = QStringLiteral("grep -q '%1' && exit 2 || exit 0").arg(phrase);
        HookMatcherConfig matcher;
        matcher.matcher = QStringLiteral("*");
        matcher.commands.append(command);
        QSocHookConfig hookConfig;
        hookConfig.byEvent[QSocHookEvent::UserPromptSubmit].append(matcher);
        QSocHookManager hooks;
        hooks.setConfig(hookConfig);
        agent.setHookManager(&hooks);

        int probeCalls = 0;
        agent.setWorkspaceHealthProbe([&]() -> QString {
            ++probeCalls;
            if (probeCalls > 1) {
                return {};
            }
            agent.queueContinuation(brief);
            return QStringLiteral("the link dropped and was re-established");
        });

        agent.runStream(QStringLiteral("start"));
        QTRY_COMPARE_WITH_TIMEOUT(completed.count(), 1, 8000);

        QVERIFY2(
            requestContainsUserMessage(server, 1, brief),
            "the briefing was dropped by the user_prompt_submit hook");
        QCOMPARE(probeCalls, 1);
        QCOMPARE(effect.executeCount(), 0);
        QCOMPARE(server.requestCount(), 2);
        QCOMPARE(completed.count(), 1);
    }

    /* Counterexample: the child had no probe, so a dead workspace cost it
     * its whole iteration budget. */
    void subAgentInheritsTheParentWorkspaceHealthProbe()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueToolCall(QStringLiteral("side_effect_tool"));
        ScopedLlmConfigHome configHome(server);
        QVERIFY(configHome.isValid());
        QSocConfig  serviceConfig;
        QLLMService service(nullptr, &serviceConfig);
        QVERIFY(service.hasEndpoint());
        QSocAgentDefinitionRegistry definitions;
        definitions.registerBuiltins();
        QSocSubAgentTaskSource tasks;
        QSocToolRegistry       registry;
        SideEffectTool         effect;
        registry.registerTool(&effect);
        QSocAgentConfig config  = testConfig();
        config.autoBackgroundMs = 0;
        QSocAgent     parent(nullptr, &service, &registry, config);
        QSocToolAgent tool(nullptr, &service, &registry, config, &definitions, &tasks);
        tool.setParentAgent(&parent);
        registry.registerTool(&tool);

        int probeCalls = 0;
        parent.setWorkspaceHealthProbe([&]() -> QString {
            ++probeCalls;
            return QStringLiteral("remote workspace stopped answering");
        });

        const QString raw = registry.executeTool(
            QStringLiteral("agent"),
            json{
                {"subagent_type", "general-purpose"},
                {"description", "probe inheritance"},
                {"prompt", "call the side effect tool"},
                {"run_in_background", false}});

        QCOMPARE(server.requestCount(), 1);
        QCOMPARE(probeCalls, 1);
        QCOMPARE(effect.executeCount(), 0);
        const json response = json::parse(raw.toStdString());
        /* The probe stopped the child, so the spawn did not deliver an answer. */
        QCOMPARE(response.value("status", std::string()), std::string("uncertain"));
    }

    /* Counterexample: the child's stop reason died with the child and the
     * parent saw a bare "aborted". */
    void subAgentAbortReasonReachesTheParentToolResult()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueToolCall(QStringLiteral("side_effect_tool"));
        ScopedLlmConfigHome configHome(server);
        QVERIFY(configHome.isValid());
        QSocConfig  serviceConfig;
        QLLMService service(nullptr, &serviceConfig);
        QVERIFY(service.hasEndpoint());
        QSocAgentDefinitionRegistry definitions;
        definitions.registerBuiltins();
        QSocSubAgentTaskSource tasks;
        QSocToolRegistry       registry;
        SideEffectTool         effect;
        registry.registerTool(&effect);
        QSocAgentConfig config  = testConfig();
        config.autoBackgroundMs = 0;
        QSocAgent     parent(nullptr, &service, &registry, config);
        QSocToolAgent tool(nullptr, &service, &registry, config, &definitions, &tasks);
        tool.setParentAgent(&parent);
        registry.registerTool(&tool);

        const QString reason = QStringLiteral("remote workspace stopped answering");
        parent.setWorkspaceHealthProbe([&]() -> QString { return reason; });

        const QString raw = registry.executeTool(
            QStringLiteral("agent"),
            json{
                {"subagent_type", "general-purpose"},
                {"description", "abort reason"},
                {"prompt", "call the side effect tool"},
                {"run_in_background", false}});
        const json response = json::parse(raw.toStdString());

        QCOMPARE(server.requestCount(), 1);
        QCOMPARE(response.value("status", std::string()), std::string("uncertain"));
        const QString result = QString::fromStdString(response.value("result", std::string()));
        QVERIFY2(
            result.contains(reason),
            qPrintable(QStringLiteral("tool result lost the child's stop reason: ") + result));
    }

    /* Counterexample: the foreground return said {"status":"ok"} whatever the
     * child did, so a run that produced no answer read to the parent as
     * delegated work done. */
    void aForegroundChildThatFailedIsNotReportedAsDone()
    {
        MockServer server;
        QVERIFY(server.listen());
        /* 401 is unretryable, so the child's run ends in runError. */
        server.enqueueError(401);
        ScopedLlmConfigHome configHome(server);
        QVERIFY(configHome.isValid());
        QSocConfig  serviceConfig;
        QLLMService service(nullptr, &serviceConfig);
        QVERIFY(service.hasEndpoint());
        QSocAgentDefinitionRegistry definitions;
        definitions.registerBuiltins();
        QSocSubAgentTaskSource tasks;
        QSocToolRegistry       registry;
        QSocAgentConfig        config = testConfig();
        config.autoBackgroundMs       = 0;
        QSocAgent     parent(nullptr, &service, &registry, config);
        QSocToolAgent tool(nullptr, &service, &registry, config, &definitions, &tasks);
        tool.setParentAgent(&parent);
        registry.registerTool(&tool);

        const QString raw = registry.executeTool(
            QStringLiteral("agent"),
            json{
                {"subagent_type", "general-purpose"},
                {"description", "failing child"},
                {"prompt", "do the delegated work"},
                {"run_in_background", false}});
        const json response = json::parse(raw.toStdString());

        QVERIFY2(
            response.value("status", std::string()) != std::string("ok"),
            qPrintable(QStringLiteral("a failed child reported success to the parent: ") + raw));
        QCOMPARE(QSocTool::classifyResult(raw), QSocTool::ResultStatus::Failed);
        /* The body survives the flavour: dropping it to signal failure would
         * trade one bad answer for another. */
        QVERIFY2(
            !response.value("result", std::string()).empty(),
            qPrintable(QStringLiteral("the failure lost the child's body: ") + raw));
        QCOMPARE(server.requestCount(), 1);
    }

    /* Counterexample: an aborted child was reported with the same "ok" as a
     * completed one, so a cut-off run invited the parent to build on it. */
    void aForegroundChildThatWasAbortedIsNotReportedAsDone()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueToolCall(QStringLiteral("side_effect_tool"));
        ScopedLlmConfigHome configHome(server);
        QVERIFY(configHome.isValid());
        QSocConfig  serviceConfig;
        QLLMService service(nullptr, &serviceConfig);
        QVERIFY(service.hasEndpoint());
        QSocAgentDefinitionRegistry definitions;
        definitions.registerBuiltins();
        QSocSubAgentTaskSource tasks;
        QSocToolRegistry       registry;
        SideEffectTool         effect;
        registry.registerTool(&effect);
        QSocAgentConfig config  = testConfig();
        config.autoBackgroundMs = 0;
        QSocAgent     parent(nullptr, &service, &registry, config);
        QSocToolAgent tool(nullptr, &service, &registry, config, &definitions, &tasks);
        tool.setParentAgent(&parent);
        registry.registerTool(&tool);

        /* A workspace that stopped answering soft-stops the child's turn. */
        parent.setWorkspaceHealthProbe(
            [] { return QStringLiteral("the workspace stopped answering"); });

        const QString raw = registry.executeTool(
            QStringLiteral("agent"),
            json{
                {"subagent_type", "general-purpose"},
                {"description", "aborted child"},
                {"prompt", "do the delegated work"},
                {"run_in_background", false}});
        const json response = json::parse(raw.toStdString());

        QVERIFY2(
            response.value("status", std::string()) != std::string("ok"),
            qPrintable(QStringLiteral("an aborted child reported success to the parent: ") + raw));
        /* Not "failed": the child never produced a final answer. The fence
         * proves this tool did not run, while the aborted run stays uncertain. */
        QCOMPARE(QSocTool::classifyResult(raw), QSocTool::ResultStatus::Uncertain);
        QCOMPARE(effect.executeCount(), 0);
        QVERIFY2(
            !response.value("result", std::string()).empty(),
            qPrintable(QStringLiteral("the abort lost the child's body: ") + raw));
    }

    /* Counterexample: a cancelled background spawn returned {"status":"aborted"},
     * which classifyResult reads as ok, so the parent's own tool-result footer
     * marked a killed spawn a success.
     *
     * The cancellation is made to land inside taskSource_->start(): a
     * user_prompt_submit hook puts the child's runStream in a nested event
     * loop, and the queued abort is delivered there. The hook's marker file
     * proves the child had begun work before it was killed, which is why the
     * honest flavour is uncertain rather than failed. */
    void aCancelledBackgroundSpawnIsNotReportedAsDone()
    {
#ifdef Q_OS_WIN
        QSKIP("requires a POSIX shell (/bin/bash); not supported on Windows");
#endif
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueStream(QStringLiteral("never read"));
        ScopedLlmConfigHome configHome(server);
        QVERIFY(configHome.isValid());
        QSocConfig  serviceConfig;
        QLLMService service(nullptr, &serviceConfig);
        QVERIFY(service.hasEndpoint());

        QTemporaryDir markerDir;
        QVERIFY(markerDir.isValid());
        const QString marker = markerDir.filePath(QStringLiteral("child-started"));

        /* Sleeps only so the nested loop is open when the abort is delivered;
         * exits 0 so the hook permits the prompt rather than blocking it. */
        HookCommandConfig command;
        command.command = QStringLiteral("touch %1; sleep 0.4; exit 0").arg(marker);
        HookMatcherConfig matcher;
        matcher.matcher = QStringLiteral("*");
        matcher.commands.append(command);
        QSocHookConfig hookConfig;
        hookConfig.byEvent[QSocHookEvent::UserPromptSubmit].append(matcher);
        QSocHookManager hooks;
        hooks.setConfig(hookConfig);

        QSocAgentDefinitionRegistry definitions;
        definitions.registerBuiltins();
        QSocSubAgentTaskSource tasks;
        QSocToolRegistry       registry;
        QSocAgentConfig        config = testConfig();
        config.autoBackgroundMs       = 0;
        /* Non-empty hooks are what lets a sub-agent fire lifecycle events. */
        config.hooks = hookConfig;
        QSocAgent     parent(nullptr, &service, &registry, config);
        QSocToolAgent tool(nullptr, &service, &registry, config, &definitions, &tasks);
        tool.setParentAgent(&parent);
        tool.setHookManager(&hooks);
        registry.registerTool(&tool);

        /* Fires as soon as any event loop runs, which is the hook's. */
        QObject owner;
        QTimer::singleShot(0, &owner, [&registry, &owner]() { registry.abortCalls(&owner); });

        const QString raw = registry.executeTool(
            QStringLiteral("agent"),
            json{
                {"subagent_type", "general-purpose"},
                {"description", "cancelled background spawn"},
                {"prompt", "do the delegated work"},
                {"run_in_background", true}},
            &owner);
        const json response = json::parse(raw.toStdString());

        QVERIFY2(
            QFile::exists(marker),
            qPrintable(
                QStringLiteral("the child never started, so this case proves nothing: ") + raw));
        QCOMPARE(QSocTool::classifyResult(raw), QSocTool::ResultStatus::Uncertain);
        /* The word "aborted" survives somewhere the parent reads. */
        QVERIFY2(
            raw.contains(QStringLiteral("aborted")),
            qPrintable(QStringLiteral("the cancellation stopped saying it was aborted: ") + raw));
        QVERIFY(response.contains("task_id"));
        /* COUNTEREXAMPLE, single delivery. The inline return above owns the
         * outcome, so the parent's queue must stay empty: a notification on
         * top of it reports one stop twice. Settle the loop first so a late
         * terminal signal had every chance to mis-deliver. */
        QTest::qWait(150);
        QCOMPARE(parent.pendingRequestCount(), 0);
    }

    /* COUNTEREXAMPLE: cancellation triggered by a terminal event must not
     * overwrite that cached result or deliver it twice. */
    void aCancelledSpawnReportsTheTerminalItAlreadyHas()
    {
#ifdef Q_OS_WIN
        QSKIP("requires a POSIX shell (/bin/bash); not supported on Windows");
#endif
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueStream(QStringLiteral("never read"));
        ScopedLlmConfigHome configHome(server);
        QVERIFY(configHome.isValid());
        QSocConfig  serviceConfig;
        QLLMService service(nullptr, &serviceConfig);
        QVERIFY(service.hasEndpoint());

        /* Exits 2, so the hook blocks the prompt: the child reaches a real
         * Failed through runError while start() is still nested. */
        HookCommandConfig command;
        command.command = QStringLiteral("exit 2");
        HookMatcherConfig matcher;
        matcher.matcher = QStringLiteral("*");
        matcher.commands.append(command);
        QSocHookConfig hookConfig;
        hookConfig.byEvent[QSocHookEvent::UserPromptSubmit].append(matcher);
        QSocHookManager hooks;
        hooks.setConfig(hookConfig);

        QSocAgentDefinitionRegistry definitions;
        definitions.registerBuiltins();
        QTemporaryDir          transcripts;
        QSocSubAgentTaskSource tasks;
        tasks.setTranscriptDir(transcripts.path());
        QSocToolRegistry registry;
        QSocAgentConfig  config = testConfig();
        config.autoBackgroundMs = 0;
        config.hooks            = hookConfig;
        QSocAgent     parent(nullptr, &service, &registry, config);
        QSocToolAgent tool(nullptr, &service, &registry, config, &definitions, &tasks);
        tool.setParentAgent(&parent);
        tool.setHookManager(&hooks);
        registry.registerTool(&tool);

        QObject owner;
        QObject::connect(
            &tasks,
            &QSocTaskSource::taskTerminal,
            &owner,
            [&registry, &owner](const QString &, QSocTask::Status, const QString &) {
                registry.abortCalls(&owner);
            });

        const QString raw = registry.executeTool(
            QStringLiteral("agent"),
            json{
                {"subagent_type", "general-purpose"},
                {"description", "cancelled with a real outcome"},
                {"prompt", "do the delegated work"},
                {"run_in_background", true}},
            &owner);
        const json    response = json::parse(raw.toStdString());
        const QString taskId   = QString::fromStdString(response["task_id"].get<std::string>());
        const QString inline_  = QString::fromStdString(response["status"].get<std::string>());

        /* The terminal event above requests cancellation synchronously. The
         * cached failure must still own both the sidecar and inline result. */
        QString persisted;
        {
            QFile metaFile(tasks.metaPathFor(taskId));
            QVERIFY(metaFile.open(QIODevice::ReadOnly));
            persisted = QJsonDocument::fromJson(metaFile.readAll())
                            .object()
                            .value(QStringLiteral("status"))
                            .toString();
        }
        QCOMPARE(persisted, QStringLiteral("failed"));
        QCOMPARE(inline_, QStringLiteral("error"));
        QCOMPARE(QSocTool::classifyResult(raw), QSocTool::ResultStatus::Failed);
        QTest::qWait(150);
        QCOMPARE(parent.pendingRequestCount(), 0);
    }

    /* COUNTEREXAMPLE, lost hand-off. The auto-background timer fires while
     * start() is nested in a hook's event loop, so its quit() lands before
     * exec() and Qt resets it on entry. The call then sat out the child's
     * whole run instead of returning at the timer. The hand-off must return
     * promptly, and the child's later finish must arrive as the notification
     * the hand-off promised. */
    void anAutoBackgroundTimerFiringInsideAHookStillHandsOff()
    {
#ifdef Q_OS_WIN
        QSKIP("requires a POSIX shell (/bin/bash); not supported on Windows");
#endif
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueStream(QStringLiteral("child work done"));
        ScopedLlmConfigHome configHome(server);
        QVERIFY(configHome.isValid());
        QSocConfig  serviceConfig;
        QLLMService service(nullptr, &serviceConfig);
        QVERIFY(service.hasEndpoint());

        HookCommandConfig command;
        command.command = QStringLiteral("sleep 0.4; exit 0");
        HookMatcherConfig matcher;
        matcher.matcher = QStringLiteral("*");
        matcher.commands.append(command);
        QSocHookConfig hookConfig;
        hookConfig.byEvent[QSocHookEvent::UserPromptSubmit].append(matcher);
        QSocHookManager hooks;
        hooks.setConfig(hookConfig);

        QSocAgentDefinitionRegistry definitions;
        definitions.registerBuiltins();
        QSocSubAgentTaskSource tasks;
        QSocToolRegistry       registry;
        QSocAgentConfig        config = testConfig();
        config.autoBackgroundMs       = 20;
        config.hooks                  = hookConfig;
        QSocAgent     parent(nullptr, &service, &registry, config);
        QSocToolAgent tool(nullptr, &service, &registry, config, &definitions, &tasks);
        tool.setParentAgent(&parent);
        tool.setHookManager(&hooks);
        QSocTaskEventQueue bus;
        QSignalSpy         delivered(&bus, &QSocTaskEventQueue::taskEventQueued);
        tool.setTaskEventQueue(&bus);
        registry.registerTool(&tool);

        QElapsedTimer clock;
        clock.start();
        const QString raw = registry.executeTool(
            QStringLiteral("agent"),
            json{
                {"subagent_type", "general-purpose"},
                {"description", "hand-off under a nested hook"},
                {"prompt", "do the delegated work"}});
        const qint64 elapsedMs = clock.elapsed();
        const json   response  = json::parse(raw.toStdString());

        QVERIFY2(
            elapsedMs < 3000,
            qPrintable(QStringLiteral("the hand-off returned only after %1 ms").arg(elapsedMs)));
        QCOMPARE(
            QString::fromStdString(response["status"].get<std::string>()),
            QStringLiteral("async_launched"));
        /* The promised notification reaches the task bus once the child finishes. */
        QTRY_COMPARE_WITH_TIMEOUT(delivered.count(), 1, 5000);
        QCOMPARE(delivered.first().first().value<QSocTaskEvent>().status, QStringLiteral("completed"));
    }

    /* COUNTEREXAMPLE, decided is decided. A cancellation lands before the
     * auto-background timer; the inline return owns the outcome, and the
     * timer firing later must not re-route it into async_launched plus a
     * notification. */
    void aForegroundCancellationBeatsTheAutoBackgroundTimer()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueStream(QStringLiteral("never read"));
        ScopedLlmConfigHome configHome(server);
        QVERIFY(configHome.isValid());
        QSocConfig  serviceConfig;
        QLLMService service(nullptr, &serviceConfig);
        QVERIFY(service.hasEndpoint());

        HookCommandConfig command;
        command.command = QStringLiteral("sleep 0.4; exit 0");
        HookMatcherConfig matcher;
        matcher.matcher = QStringLiteral("*");
        matcher.commands.append(command);
        QSocHookConfig hookConfig;
        hookConfig.byEvent[QSocHookEvent::UserPromptSubmit].append(matcher);
        QSocHookManager hooks;
        hooks.setConfig(hookConfig);

        QSocAgentDefinitionRegistry definitions;
        definitions.registerBuiltins();
        QSocSubAgentTaskSource tasks;
        QSocToolRegistry       registry;
        QSocAgentConfig        config = testConfig();
        config.autoBackgroundMs       = 20;
        config.hooks                  = hookConfig;
        QSocAgent     parent(nullptr, &service, &registry, config);
        QSocToolAgent tool(nullptr, &service, &registry, config, &definitions, &tasks);
        tool.setParentAgent(&parent);
        tool.setHookManager(&hooks);
        registry.registerTool(&tool);

        /* Fires as soon as any event loop runs, which is the hook's: the
         * cancellation is delivered before the 20 ms timer. */
        QObject owner;
        QTimer::singleShot(0, &owner, [&registry, &owner]() { registry.abortCalls(&owner); });

        const QString raw = registry.executeTool(
            QStringLiteral("agent"),
            json{
                {"subagent_type", "general-purpose"},
                {"description", "cancelled before the timer"},
                {"prompt", "do the delegated work"}},
            &owner);
        const json response = json::parse(raw.toStdString());

        QCOMPARE(QSocTool::classifyResult(raw), QSocTool::ResultStatus::Uncertain);
        QVERIFY2(
            QString::fromStdString(response["status"].get<std::string>())
                != QStringLiteral("async_launched"),
            qPrintable(QStringLiteral("a decided cancellation was re-routed to async: ") + raw));
        /* And the one outcome was not also delivered as a notification. */
        QTest::qWait(150);
        QCOMPARE(parent.pendingRequestCount(), 0);
    }

    /* Counterexample: the foreground return reported the raw subagent_type
     * argument, so a fork, whose argument is empty, came back unattributed and
     * disagreed with the launched and notification surfaces, which both say
     * "fork". */
    void aForegroundForkNamesItselfInItsResult()
    {
        MockServer server;
        QVERIFY(server.listen());
        server.enqueueStream(QStringLiteral("fork finished"));
        ScopedLlmConfigHome configHome(server);
        QVERIFY(configHome.isValid());
        QSocConfig  serviceConfig;
        QLLMService service(nullptr, &serviceConfig);
        QVERIFY(service.hasEndpoint());
        QSocAgentDefinitionRegistry definitions;
        definitions.registerBuiltins();
        QTemporaryDir          root;
        QSocSubAgentTaskSource tasks;
        tasks.setTranscriptDir(root.filePath("transcripts"));
        QSocToolRegistry registry;
        QSocAgentConfig  config = testConfig();
        config.autoBackgroundMs = 0;
        QSocAgent     parent(nullptr, &service, &registry, config);
        QSocToolAgent tool(nullptr, &service, &registry, config, &definitions, &tasks);
        QVERIFY(parent.bindToolResultStore(root.filePath("parent"), "parent"));
        const auto inherited = parent.toolResultStore()->publish("inherited text", "ok");
        const auto hidden    = parent.toolResultStore()->publish("hidden text", "ok");
        QVERIFY(inherited && hidden);
        parent.setMessages(
            json::array(
                {{{"role", "assistant"},
                  {"content", "saved result"},
                  {"_qsoc_artifact_refs",
                   json::array({QSocAgent::artifactReferenceJson(*inherited)})}}}));
        tool.setParentAgent(&parent);
        registry.registerTool(&tool);

        /* subagent_type omitted: fork mode. */
        const QString raw = registry.executeTool(
            QStringLiteral("agent"),
            json{
                {"description", "fork the thread"},
                {"prompt", "continue the delegated work"},
                {"run_in_background", false}});
        const json response = json::parse(raw.toStdString());

        QCOMPARE(
            QString::fromStdString(response.value("status", std::string())), QStringLiteral("ok"));
        QCOMPARE(
            QString::fromStdString(response.value("subagent_type", std::string())),
            QStringLiteral("fork"));
        const auto children = tasks.findChildren<QSocAgent *>(QString(), Qt::FindDirectChildrenOnly);
        QCOMPARE(children.size(), 1);
        const auto store = children.first()->toolResultStore();
        QVERIFY(store);
        const auto removeChildArtifacts = qScopeGuard(
            [store] { QDir(store->directory()).removeRecursively(); });
        QVERIFY(store->read(inherited->id, 0, 100));
        QVERIFY(!store->read(hidden->id, 0, 100));
        const auto later = parent.toolResultStore()->publish("later text", "ok");
        QVERIFY(later);
        QVERIFY(!store->read(later->id, 0, 100));
        QVERIFY(QDir(parent.toolResultStore()->directory()).removeRecursively());
        QVERIFY(store->read(inherited->id, 0, 100));
    }
};

} // namespace

QSOC_TEST_MAIN(Test)
#include "test_qsocagentbackoffabort.moc"
