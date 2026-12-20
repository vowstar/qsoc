// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

#include "agent/qsocagent.h"
#include "common/qllmservice.h"
#include "qsoc_test.h"

#include <QBuffer>
#include <QElapsedTimer>
#include <QHostAddress>
#include <QImage>
#include <QNetworkReply>
#include <QQueue>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QtCore>
#include <QtTest>

#include <functional>

namespace {

struct MockResponse
{
    QByteArray contentType;
    QByteArray body;
    int        eofDelayMs        = 0;
    bool       holdOpen          = false;
    qsizetype  splitAt           = 0;
    bool       truncateTransport = false;
    int        status            = 200;
};

class MockHttpServer : public QObject
{
    Q_OBJECT

public:
    explicit MockHttpServer(QObject *parent = nullptr)
        : QObject(parent)
    {
        connect(&server_, &QTcpServer::newConnection, this, &MockHttpServer::handleNewConnection);
    }

    bool listen() { return server_.listen(QHostAddress::LocalHost); }

    QUrl url() const
    {
        QUrl url;
        url.setScheme(QStringLiteral("http"));
        url.setHost(server_.serverAddress().toString());
        url.setPort(server_.serverPort());
        url.setPath(QStringLiteral("/chat/completions"));
        return url;
    }

    void enqueue(const MockResponse &response) { responses_.enqueue(response); }

    int  requestCount() const { return requestCount_; }
    json lastRequest() const { return lastRequest_; }

    bool eofSent(int responseIndex) const
    {
        return responseIndex >= 0 && responseIndex < eofSent_.size() && eofSent_.at(responseIndex);
    }

    bool releaseSplit()
    {
        const QPointer<QTcpSocket> socket        = splitSocket_;
        const QByteArray           remainder     = splitRemainder_;
        const int                  responseIndex = splitResponseIndex_;
        splitSocket_.clear();
        splitRemainder_.clear();
        splitResponseIndex_ = -1;

        if (socket.isNull() || responseIndex < 0
            || socket->state() != QAbstractSocket::ConnectedState) {
            return false;
        }
        socket->write(remainder);
        socket->flush();
        eofSent_[responseIndex] = true;
        socket->disconnectFromHost();
        return true;
    }

signals:
    void responseSent(int responseIndex);

private slots:
    void handleNewConnection()
    {
        while (server_.hasPendingConnections()) {
            QTcpSocket *socket = server_.nextPendingConnection();
            buffers_.insert(socket, QByteArray());
            connect(socket, &QTcpSocket::readyRead, this, [this, socket]() {
                handleRequestData(socket);
            });
            connect(socket, &QTcpSocket::disconnected, socket, &QTcpSocket::deleteLater);
        }
    }

private:
    void handleRequestData(QTcpSocket *socket)
    {
        QByteArray &buffer = buffers_[socket];
        buffer.append(socket->readAll());

        const qsizetype headerEnd = buffer.indexOf("\r\n\r\n");
        if (headerEnd < 0) {
            return;
        }

        qsizetype contentLength = 0;
        for (QByteArray line : buffer.left(headerEnd).split('\n')) {
            line = line.trimmed();
            if (line.toLower().startsWith("content-length:")) {
                contentLength = line.mid(sizeof("content-length:") - 1).trimmed().toLongLong();
            }
        }
        if (buffer.size() < headerEnd + 4 + contentLength) {
            return;
        }

        lastRequest_
            = json::parse(buffer.mid(headerEnd + 4, contentLength).toStdString(), nullptr, false);
        buffers_.remove(socket);
        ++requestCount_;
        if (responses_.isEmpty()) {
            socket->disconnectFromHost();
            return;
        }

        const MockResponse response      = responses_.dequeue();
        const int          responseIndex = eofSent_.size();
        eofSent_.append(false);
        if (response.splitAt > 0) {
            sendSplit(socket, response, responseIndex);
        } else if (response.truncateTransport) {
            sendTruncatedChunked(socket, response, responseIndex);
        } else if (response.holdOpen) {
            sendHeldOpen(socket, response, responseIndex);
        } else if (response.eofDelayMs > 0) {
            sendChunked(socket, response, responseIndex);
        } else {
            sendComplete(socket, response, responseIndex);
        }
    }

    void sendComplete(QTcpSocket *socket, const MockResponse &response, int responseIndex)
    {
        QByteArray header
            = response.status == 429
                  ? QByteArrayLiteral(
                        "HTTP/1.1 429 Too Many Requests\r\nRetry-After: 45\r\nContent-Type: ")
                  : QByteArrayLiteral("HTTP/1.1 200 OK\r\nContent-Type: ");
        if (response.status == 402)
            header = QByteArrayLiteral("HTTP/1.1 402 Payment Required\r\nContent-Type: ");
        if (response.status == 408)
            header = QByteArrayLiteral("HTTP/1.1 408 Request Timeout\r\nContent-Type: ");
        if (response.status == 400)
            header = QByteArrayLiteral("HTTP/1.1 400 Bad Request\r\nContent-Type: ");
        header += response.contentType;
        header += QByteArrayLiteral("\r\nContent-Length: ");
        header += QByteArray::number(response.body.size());
        header += QByteArrayLiteral("\r\nConnection: close\r\n\r\n");
        socket->write(header + response.body);
        socket->flush();
        eofSent_[responseIndex] = true;
        socket->disconnectFromHost();
        emit responseSent(responseIndex);
    }

    void sendChunked(QTcpSocket *socket, const MockResponse &response, int responseIndex)
    {
        QByteArray header = QByteArrayLiteral(
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
            "Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n");
        const QByteArray chunk = QByteArray::number(response.body.size(), 16)
                                 + QByteArrayLiteral("\r\n") + response.body
                                 + QByteArrayLiteral("\r\n");
        socket->write(header + chunk);
        socket->flush();

        QTimer::singleShot(response.eofDelayMs, socket, [this, socket, responseIndex]() {
            if (socket->state() == QAbstractSocket::ConnectedState) {
                socket->write(QByteArrayLiteral("0\r\n\r\n"));
                socket->flush();
                socket->disconnectFromHost();
            }
            eofSent_[responseIndex] = true;
        });
        emit responseSent(responseIndex);
    }

    void sendTruncatedChunked(QTcpSocket *socket, const MockResponse &response, int responseIndex)
    {
        QByteArray header = QByteArrayLiteral(
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
            "Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n");
        const QByteArray chunk = QByteArray::number(response.body.size(), 16)
                                 + QByteArrayLiteral("\r\n") + response.body
                                 + QByteArrayLiteral("\r\n");
        socket->write(header + chunk);
        socket->flush();
        eofSent_[responseIndex] = true;
        socket->disconnectFromHost();
        emit responseSent(responseIndex);
    }

    void sendHeldOpen(QTcpSocket *socket, const MockResponse &response, int responseIndex)
    {
        QByteArray header = QByteArrayLiteral(
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
            "Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n");
        const QByteArray chunk = QByteArray::number(response.body.size(), 16)
                                 + QByteArrayLiteral("\r\n") + response.body
                                 + QByteArrayLiteral("\r\n");
        socket->write(header + chunk);
        socket->flush();
        emit responseSent(responseIndex);
    }

    void sendSplit(QTcpSocket *socket, const MockResponse &response, int responseIndex)
    {
        const qsizetype splitAt = qBound<qsizetype>(1, response.splitAt, response.body.size() - 1);
        QByteArray      header  = QByteArrayLiteral("HTTP/1.1 200 OK\r\nContent-Type: ");
        header += response.contentType;
        header += QByteArrayLiteral("\r\nContent-Length: ");
        header += QByteArray::number(response.body.size() + (response.truncateTransport ? 1 : 0));
        header += QByteArrayLiteral("\r\nConnection: close\r\n\r\n");
        socket->write(header + response.body.left(splitAt));
        socket->flush();
        splitSocket_        = socket;
        splitRemainder_     = response.body.mid(splitAt);
        splitResponseIndex_ = responseIndex;
        emit responseSent(responseIndex);
    }

    QTcpServer                      server_;
    QQueue<MockResponse>            responses_;
    QHash<QTcpSocket *, QByteArray> buffers_;
    QList<bool>                     eofSent_;
    QPointer<QTcpSocket>            splitSocket_;
    QByteArray                      splitRemainder_;
    int                             splitResponseIndex_ = -1;
    json                            lastRequest_;
    int                             requestCount_ = 0;
};

MockResponse streamResponse(const QString &content, bool includeDone, int eofDelayMs = 0)
{
    const json chunk = {
        {"choices", json::array({{{"delta", {{"content", content.toStdString()}}}}})}};
    QByteArray body = QByteArrayLiteral("data: ") + QByteArray::fromStdString(chunk.dump())
                      + QByteArrayLiteral("\n\n");

    const json finishChunk = {
        {"choices", json::array({{{"delta", json::object()}, {"finish_reason", "stop"}}})}};
    body += QByteArrayLiteral("data: ") + QByteArray::fromStdString(finishChunk.dump())
            + QByteArrayLiteral("\n\n");
    if (includeDone) {
        const json usageChunk
            = {{"choices", json::array()},
               {"usage", {{"prompt_tokens", 10}, {"completion_tokens", 5}, {"total_tokens", 15}}}};
        body += QByteArrayLiteral("data: ") + QByteArray::fromStdString(usageChunk.dump())
                + QByteArrayLiteral("\n\n");
        body += QByteArrayLiteral("data: [DONE]\n\n");
    }
    return {QByteArrayLiteral("text/event-stream"), body, eofDelayMs};
}

QByteArray dataLine(const json &chunk, bool trailingNewline = true)
{
    QByteArray line = QByteArrayLiteral("data: ") + QByteArray::fromStdString(chunk.dump());
    if (trailingNewline) {
        line += QByteArrayLiteral("\n\n");
    }
    return line;
}

QByteArray multilineEvent(const json &event, const QByteArray &newline)
{
    QByteArray result = "event: message" + newline;
    for (const auto &line : QByteArray::fromStdString(event.dump(2)).split('\n'))
        result += "data: " + line + newline;
    return result + newline;
}

MockResponse deltaResponse(
    const json &delta, bool includeDone = true, bool trailingNewline = true, bool holdOpen = false)
{
    const json chunk = {
        {"choices", json::array({{{"delta", delta}, {"finish_reason", "old_finish"}}})}};
    QByteArray body = dataLine(chunk, trailingNewline);
    if (includeDone) {
        body += QByteArrayLiteral("data: [DONE]\n\n");
    }
    return {QByteArrayLiteral("text/event-stream"), body, 0, holdOpen};
}

MockResponse contentOnlyDoneResponse(const QString &content)
{
    const json chunk = {
        {"choices", json::array({{{"delta", {{"content", content.toStdString()}}}}})}};
    QByteArray body = dataLine(chunk);
    body += QByteArrayLiteral("data: [DONE]\n\n");
    return {QByteArrayLiteral("text/event-stream"), body};
}

MockResponse jsonResponse(const QString &content)
{
    const json body = {
        {"choices", json::array({{{"message", {{"content", content.toStdString()}}}}})}};
    return {QByteArrayLiteral("application/json"), QByteArray::fromStdString(body.dump()), 0};
}

LLMModelConfig endpointFor(const MockHttpServer &server)
{
    LLMModelConfig endpoint;
    endpoint.name    = QStringLiteral("runtime-test");
    endpoint.url     = server.url().toString();
    endpoint.model   = QStringLiteral("test-model");
    endpoint.timeout = 3000;
    return endpoint;
}

bool waitUntil(const std::function<bool()> &condition, int timeoutMs = 3000)
{
    QElapsedTimer timer;
    timer.start();
    while (!condition()) {
        if (timer.elapsed() >= timeoutMs) {
            return false;
        }
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }
    return true;
}

struct StreamEvents : QObject
{
    QStringList content;
    QStringList reasoning;
    QStringList toolNames;
    QStringList errors;
    QList<json> completed;
};

void recordStreamEvents(QLLMService *service, StreamEvents *events)
{
    QObject::connect(
        service,
        &QLLMService::streamChunk,
        events,
        [events](const QString &chunk) { events->content.append(chunk); },
        Qt::DirectConnection);
    QObject::connect(
        service,
        &QLLMService::streamReasoningChunk,
        events,
        [events](const QString &chunk) { events->reasoning.append(chunk); },
        Qt::DirectConnection);
    QObject::connect(
        service,
        &QLLMService::streamToolCall,
        events,
        [events](const QString &, const QString &name, const QString &) {
            events->toolNames.append(name);
        },
        Qt::DirectConnection);
    QObject::connect(
        service,
        &QLLMService::streamError,
        events,
        [events](const QString &error) { events->errors.append(error); },
        Qt::DirectConnection);
    QObject::connect(
        service,
        &QLLMService::streamComplete,
        events,
        [events](const json &response) { events->completed.append(response); },
        Qt::DirectConnection);
}

QString completionContent(const json &response)
{
    return QString::fromStdString(response["choices"][0]["message"].value("content", std::string()));
}

struct SyncResult
{
    QString content;
    QString error;
};

SyncResult sendSyncRequest(QLLMService *service, bool chatCompletion)
{
    if (chatCompletion) {
        const json response = service->sendChatCompletion(json::array(), json::array(), 0.0);
        if (response.contains("error") && response["error"].is_string()) {
            return {{}, QString::fromStdString(response["error"].get<std::string>())};
        }
        return {completionContent(response), {}};
    }

    const LLMResponse response = service->sendRequest(QStringLiteral("runtime prompt"));
    return {response.content, response.success ? QString() : response.errorMessage};
}

json toolCall(int index, const QString &name)
{
    return {
        {"index", index},
        {"id", QStringLiteral("call_%1").arg(index).toStdString()},
        {"type", "function"},
        {"function", {{"name", name.toStdString()}, {"arguments", "{}"}}},
    };
}

json assistantResponse(const json &message)
{
    return {{"choices", json::array({{{"message", message}}})}};
}

QByteArray encodedJson(const json &value)
{
    return QByteArray::fromStdString(value.dump());
}

json assistantToolCall(const QString &id = QStringLiteral("call_0"))
{
    return {
        {"id", id.toStdString()},
        {"type", "function"},
        {"function", {{"name", "runtime_tool"}, {"arguments", "{}"}}},
    };
}

QNetworkReply *runningReply(QLLMService *service)
{
    const auto replies = service->findChildren<QNetworkReply *>();
    for (QNetworkReply *reply : replies) {
        if (reply->isRunning()) {
            return reply;
        }
    }
    return nullptr;
}

bool waitForNoReplies(QLLMService *service)
{
    return waitUntil([service]() { return service->findChildren<QNetworkReply *>().isEmpty(); });
}

class Test : public QObject
{
    Q_OBJECT

private slots:
    void incompleteText_data()
    {
        QTest::addColumn<QString>("reason");
        QTest::addColumn<QString>("expected");
        QTest::newRow("length") << QStringLiteral("length") << QStringLiteral("truncated");
        QTest::newRow("filtered") << QStringLiteral("content_filter") << QStringLiteral("filtered");
        QTest::newRow("resource") << QStringLiteral("insufficient_system_resource")
                                  << QStringLiteral("resource");
        QTest::newRow("error") << QStringLiteral("error") << QStringLiteral("error");
        QTest::newRow("aborted") << QStringLiteral("aborted") << QStringLiteral("aborted");
    }

    void incompleteText()
    {
        QFETCH(QString, reason);
        QFETCH(QString, expected);
        MockHttpServer server;
        QVERIFY(server.listen());
        json reply                           = assistantResponse({{"content", "partial draft"}});
        reply["choices"][0]["finish_reason"] = reason.toStdString();
        const MockResponse partial{QByteArrayLiteral("application/json"), encodedJson(reply)};
        QLLMService        service;
        service.setModel(endpointFor(server));
        for (bool chat : {false, true}) {
            server.enqueue(partial);
            const auto result = sendSyncRequest(&service, chat);
            QVERIFY(result.content.isEmpty());
            QVERIFY2(result.error.contains(expected), qPrintable(result.error));
        }

        server.enqueue(partial);
        QSocToolRegistry registry;
        QSocAgentConfig  config;
        config.autoLoadMemory = false;
        config.maxRetries     = 0;
        QSocAgent  agent(nullptr, &service, &registry, config);
        QSignalSpy errors(&agent, &QSocAgent::runError);
        agent.run(QStringLiteral("First"));
        QCOMPARE(errors.count(), 1);
        QVERIFY(errors.first().first().toString().contains(expected));
        QVERIFY(agent.getMessages().dump().find("partial draft") == std::string::npos);
        server.enqueue(jsonResponse(QStringLiteral("Done")));
        QCOMPARE(agent.run(QStringLiteral("Continue")), QStringLiteral("Done"));
    }

    void responseBytesAreBounded_data()
    {
        QTest::addColumn<int>("kind");
        QTest::newRow("prompt") << 0;
        QTest::newRow("chat") << 1;
        QTest::newRow("async") << 2;
        QTest::newRow("stream") << 3;
        QTest::newRow("messages") << 4;
    }

    void responseBytesAreBounded()
    {
        QFETCH(int, kind);
        MockHttpServer server;
        QVERIFY(server.listen());
        const QString text(4096, QLatin1Char('x'));
        server.enqueue(
            kind == 3 ? deltaResponse({{"content", text.toStdString()}}) : jsonResponse(text));
        QLLMService service;
        auto        endpoint                     = endpointFor(server);
        endpoint.responseLimits.maxBytes         = 1024;
        endpoint.responseLimits.maxEventBytes    = 512;
        endpoint.responseLimits.maxArgumentBytes = 512;
        if (kind == 4)
            endpoint.api = LLMApi::AnthropicMessages;
        service.setModel(endpoint);
        QString error;
        if (kind == 2) {
            bool done = false;
            service.sendRequestAsync(QStringLiteral("hello"), [&](const LLMResponse &response) {
                error = response.errorMessage;
                done  = true;
            });
            QVERIFY(waitUntil([&] { return done; }));
        } else if (kind == 3) {
            StreamEvents events;
            recordStreamEvents(&service, &events);
            service.sendChatCompletionStream(json::array());
            QVERIFY(waitUntil([&] { return !events.errors.isEmpty(); }));
            QCOMPARE(events.errors.size(), 1);
            QVERIFY(events.completed.isEmpty());
            error = events.errors.front();
        } else {
            error = sendSyncRequest(&service, kind != 0).error;
        }
        QVERIFY2(error.contains(QStringLiteral("limit exceeded")), qPrintable(error));
        QVERIFY(waitForNoReplies(&service));
        const char *bucket   = kind == 3 ? "stream" : kind == 0 || kind == 2 ? "text" : "chat";
        const json  observed = service.requestDiagnostics().at(bucket);
        QCOMPARE(observed.at("finished_calls"), json(1));
        QCOMPARE(observed.at("in_flight_calls"), json(0));
        QCOMPARE(observed.at("outcomes"), json({{"failed", 1}}));
        endpoint.api = LLMApi::OpenAIChat;
        service.setModel(endpoint);
        server.enqueue(jsonResponse(QStringLiteral("recovered")));
        QCOMPARE(sendSyncRequest(&service, true).content, QStringLiteral("recovered"));
    }

    void streamedRecordAndTotalAreSeparate_data()
    {
        QTest::addColumn<bool>("unfinishedRecord");
        QTest::newRow("no-newline") << true;
        QTest::newRow("many-records") << false;
    }

    void streamedRecordAndTotalAreSeparate()
    {
        QFETCH(bool, unfinishedRecord);
        MockHttpServer server;
        QVERIFY(server.listen());
        QByteArray body;
        if (unfinishedRecord) {
            body = QByteArrayLiteral("data: ") + QByteArray(300, 'x');
        } else {
            for (int index = 0; index < 80; ++index)
                body += dataLine({{"choices", json::array({{{"delta", {{"content", "line"}}}}})}});
        }
        server.enqueue({QByteArrayLiteral("text/event-stream"), body, 0, true});
        auto endpoint                    = endpointFor(server);
        endpoint.responseLimits.maxBytes = 2048;
        if (!unfinishedRecord)
            QVERIFY(body.size() > endpoint.responseLimits.maxBytes);
        endpoint.responseLimits.maxEventBytes    = 256;
        endpoint.responseLimits.maxArgumentBytes = 256;
        QLLMService service;
        service.setModel(endpoint);
        StreamEvents events;
        recordStreamEvents(&service, &events);
        service.sendChatCompletionStream(json::array());
        QVERIFY(waitUntil([&] { return !events.errors.isEmpty(); }));
        QCOMPARE(events.errors.size(), 1);
        QVERIFY(events.completed.isEmpty());
        QVERIFY(events.errors.front().contains(unfinishedRecord ? "event limit" : "byte"));
        QVERIFY(waitForNoReplies(&service));
    }

    void lengthDoesNotWaitForAUsageTrailer()
    {
        MockHttpServer server;
        QVERIFY(server.listen());
        const auto body = dataLine({{"choices", json::array({{{"finish_reason", "length"}}})}});
        server.enqueue({QByteArrayLiteral("text/event-stream"), body, 0, true});
        QLLMService service;
        service.setModel(endpointFor(server));
        StreamEvents events;
        recordStreamEvents(&service, &events);
        service.sendChatCompletionStream(json::array());
        QVERIFY(waitUntil([&] { return !events.errors.isEmpty(); }));
        QVERIFY(events.errors.first().contains(QStringLiteral("token limit")));
        QVERIFY(events.completed.isEmpty());
        QVERIFY(waitForNoReplies(&service));
    }

    void contentFilterDoesNotWaitForAUsageTrailer()
    {
        MockHttpServer server;
        QVERIFY(server.listen());
        const auto body = dataLine(
            {{"choices", json::array({{{"finish_reason", "content_filter"}}})}});
        server.enqueue({QByteArrayLiteral("text/event-stream"), body, 0, true});
        QLLMService service;
        service.setModel(endpointFor(server));
        StreamEvents events;
        recordStreamEvents(&service, &events);
        service.sendChatCompletionStream(json::array());
        QVERIFY(waitUntil([&] { return !events.errors.isEmpty(); }));
        QVERIFY(events.errors.first().contains(QStringLiteral("filter")));
        QVERIFY(events.completed.isEmpty());
        QVERIFY(waitForNoReplies(&service));
    }

    void manySmallEventsCanShareOneRead()
    {
        MockHttpServer server;
        QVERIFY(server.listen());
        QByteArray body;
        for (int index = 0; index < 20; ++index)
            body += dataLine({{"choices", json::array({{{"delta", {{"content", "x"}}}}})}});
        body += "data: [DONE]\n\n";
        server.enqueue({QByteArrayLiteral("text/event-stream"), body});
        auto endpoint                            = endpointFor(server);
        endpoint.responseLimits.maxBytes         = 4096;
        endpoint.responseLimits.maxEventBytes    = 128;
        endpoint.responseLimits.maxArgumentBytes = 128;
        QLLMService service;
        service.setModel(endpoint);
        StreamEvents events;
        recordStreamEvents(&service, &events);
        service.sendChatCompletionStream(json::array());
        QVERIFY(waitUntil([&] { return !events.completed.isEmpty() || !events.errors.isEmpty(); }));
        QVERIFY(events.errors.isEmpty());
        QCOMPARE(completionContent(events.completed.front()), QString(20, QLatin1Char('x')));
    }

    void responseDepthIsBounded_data()
    {
        QTest::addColumn<bool>("streaming");
        QTest::newRow("json") << false;
        QTest::newRow("stream") << true;
    }

    void responseDepthIsBounded()
    {
        QFETCH(bool, streaming);
        MockHttpServer server;
        QVERIFY(server.listen());
        const QByteArray nested = QByteArray(100, '[') + "0" + QByteArray(100, ']');
        const QByteArray record = "{\"extra\":" + nested
                                  + ",\"choices\":[{\"message\":{\"content\":\"ok\"}}]}";
        server.enqueue(
            {streaming ? QByteArrayLiteral("text/event-stream")
                       : QByteArrayLiteral("application/json"),
             streaming ? QByteArrayLiteral("data: ") + record + "\n\n" : record});
        QLLMService service;
        auto        endpoint                 = endpointFor(server);
        endpoint.responseLimits.maxJsonDepth = 8;
        service.setModel(endpoint);
        if (streaming) {
            StreamEvents events;
            recordStreamEvents(&service, &events);
            service.sendChatCompletionStream(json::array());
            QVERIFY(waitUntil([&] { return !events.errors.isEmpty(); }));
            QVERIFY(events.completed.isEmpty());
            QVERIFY(events.errors.front().contains(QStringLiteral("depth limit")));
        } else {
            const auto result = sendSyncRequest(&service, true);
            QVERIFY2(result.error.contains(QStringLiteral("depth limit")), qPrintable(result.error));
        }
    }

    void defaultLimitsAcceptLargeToolBatch()
    {
        MockHttpServer server;
        QVERIFY(server.listen());
        json calls = json::array();
        for (int index = 0; index < 256; ++index) {
            json call                     = toolCall(index, QStringLiteral("large_tool"));
            call["function"]["arguments"] = json({{"payload", std::string(4096, 'x')}}).dump();
            calls.push_back(std::move(call));
        }
        server.enqueue(deltaResponse({{"tool_calls", calls}}));
        QLLMService service;
        service.setModel(endpointFor(server));
        StreamEvents events;
        recordStreamEvents(&service, &events);
        service.sendChatCompletionStream(json::array());
        QVERIFY(waitUntil([&] { return !events.completed.isEmpty() || !events.errors.isEmpty(); }));
        QVERIFY(events.errors.isEmpty());
        for (auto &call : calls)
            call.erase("index");
        QCOMPARE(events.completed.front()["choices"][0]["message"]["tool_calls"], calls);
    }

    void messagesArgumentsAreBounded()
    {
        MockHttpServer server;
        QVERIFY(server.listen());
        QByteArray body = dataLine(
            {{"type", "message_start"}, {"message", {{"usage", json::object()}}}});
        body += dataLine(
            {{"type", "content_block_start"},
             {"index", 0},
             {"content_block",
              {{"type", "tool_use"},
               {"id", "runtime_call"},
               {"name", "runtime_tool"},
               {"input", json::object()}}}});
        for (int index = 0; index < 8; ++index)
            body += dataLine(
                {{"type", "content_block_delta"},
                 {"index", 0},
                 {"delta", {{"type", "input_json_delta"}, {"partial_json", "abcdefgh"}}}});
        server.enqueue({QByteArrayLiteral("text/event-stream"), body, 0, true});
        QLLMService service;
        auto        endpoint                     = endpointFor(server);
        endpoint.api                             = LLMApi::AnthropicMessages;
        endpoint.responseLimits.maxArgumentBytes = 32;
        service.setModel(endpoint);
        StreamEvents events;
        recordStreamEvents(&service, &events);
        service.sendChatCompletionStream(json::array());
        QVERIFY(waitUntil([&] { return !events.errors.isEmpty(); }));
        QVERIFY(events.completed.isEmpty());
        QVERIFY2(
            events.errors.front().contains(QStringLiteral("argument limit")),
            qPrintable(events.errors.front()));
    }

    void toolBatchValidationIsAtomic()
    {
        QLLMResponseLimits limits;
        limits.maxToolCalls     = 2;
        limits.maxArgumentBytes = 32;
        limits.maxJsonDepth     = 4;
        json       first        = toolCall(0, QStringLiteral("first"));
        json       second       = toolCall(1, QStringLiteral("second"));
        const auto response     = [&](const json &calls) {
            return assistantResponse({{"content", nullptr}, {"tool_calls", calls}});
        };
        json    message = {{"sentinel", true}};
        QString error;
        QVERIFY(
            QLLMService::extractAssistantMessage(
                response(json::array({first, second})), nullptr, &error, limits));
        for (const std::string &arguments :
             {std::string("[]"),
              std::string("{"),
              std::string("{\"x\":[[[[]]]]}"),
              std::string(33, ' ')}) {
            second["function"]["arguments"] = arguments;
            QVERIFY(!QLLMService::extractAssistantMessage(
                response(json::array({first, second})), &message, &error, limits));
            QCOMPARE(message, json({{"sentinel", true}}));
        }
        second["function"]["arguments"] = "{}";
        QVERIFY(!QLLMService::extractAssistantMessage(
            response(json::array({first, second, toolCall(2, QStringLiteral("third"))})),
            &message,
            &error,
            limits));
        QVERIFY(error.contains(QStringLiteral("count limit")));
        const std::string quoted = json({{"text", std::string(10, '[') + "\\\""}}).dump();
        QVERIFY(qllmJsonDepthAllowed(quoted, 1));
        QVERIFY(!qllmJsonDepthAllowed("[[[[[0]]]]]", 4));
    }

    void argumentLimitAppliesAcrossDeltas()
    {
        MockHttpServer server;
        QVERIFY(server.listen());
        json call                     = toolCall(0, QStringLiteral("first"));
        call["function"]["arguments"] = "{\"x\":\"";
        QByteArray body               = dataLine(
            {{"choices", json::array({{{"delta", {{"tool_calls", json::array({call})}}}}})}});
        for (int index = 0; index < 8; ++index) {
            const json delta = {{"index", 0}, {"function", {{"arguments", "abcdefgh"}}}};
            body += dataLine(
                {{"choices", json::array({{{"delta", {{"tool_calls", json::array({delta})}}}}})}});
        }
        server.enqueue({QByteArrayLiteral("text/event-stream"), body, 0, true});
        auto endpoint                            = endpointFor(server);
        endpoint.responseLimits.maxArgumentBytes = 32;
        QLLMService service;
        service.setModel(endpoint);
        StreamEvents events;
        recordStreamEvents(&service, &events);
        service.sendChatCompletionStream(json::array());
        QVERIFY(waitUntil([&] { return !events.errors.isEmpty(); }));
        QVERIFY(events.completed.isEmpty());
        QVERIFY(events.errors.front().contains(QStringLiteral("argument limit")));
    }

    /* clone() returns a distinct, non-null instance. */
    void testCloneReturnsDistinctPointer()
    {
        auto *parent = new QLLMService(this, nullptr);
        auto *child  = parent->clone(this);
        QVERIFY(child != nullptr);
        QVERIFY(child != parent);
        delete child;
        delete parent;
    }

    /* Endpoints added directly are not copied automatically (clone
     * re-parses from QSocConfig). With no config, both are empty. */
    void testCloneWithoutConfigYieldsEmptyEndpoints()
    {
        auto          *parent = new QLLMService(this, nullptr);
        LLMModelConfig manual;
        manual.name = QStringLiteral("local");
        manual.url  = QStringLiteral("http://localhost:1234/v1/chat");
        parent->setModel(manual);
        QVERIFY(parent->hasEndpoint());

        auto *child = parent->clone(this);
        /* Clone has no config → loadConfigSettings did not pick up
         * endpoints. Manual endpoints are NOT carried; that is the
         * documented contract (configuration source-of-truth is
         * QSocConfig). */
        QVERIFY(!child->hasEndpoint());

        delete child;
        delete parent;
    }

    /* Empty clones remain independent across destruction orders. */
    void testIndependentDestructionOrderIsClean()
    {
        auto *parent = new QLLMService(this, nullptr);
        auto *childA = parent->clone(this);
        auto *childB = parent->clone(this);
        delete childB;
        delete childA;
        delete parent;
        /* If we reached here, no double-free / use-after-free. */
        QVERIFY(true);
    }

    /* Reverse destruction order is also safe (parent dies before
     * children). Children are parented to `this`, so they are
     * cleaned up by Qt's parent-child mechanism — the destructor
     * must not depend on the parent service still being alive. */
    void testParentDestroyedBeforeClones()
    {
        auto *parent = new QLLMService(this, nullptr);
        auto *clone  = parent->clone(this);
        delete parent;
        /* clone now stands alone */
        QVERIFY(!clone->hasEndpoint());
        delete clone;
    }

    void testAbortStopsSameDelta_data()
    {
        QTest::addColumn<bool>("fromContent");
        QTest::newRow("reasoning") << false;
        QTest::newRow("content") << true;
    }

    void testAbortStopsSameDelta()
    {
        QFETCH(bool, fromContent);
        MockHttpServer server;
        QVERIFY(server.listen());

        json delta;
        delta["content"]           = "old content";
        delta["reasoning_content"] = "old reasoning";
        delta["tool_calls"]        = json::array({toolCall(0, QStringLiteral("stale_tool"))});
        server.enqueue(deltaResponse(delta, true, true, true));

        QLLMService service(nullptr, nullptr);
        service.setModel(endpointFor(server));

        StreamEvents events;
        bool         abortRequested = false;
        recordStreamEvents(&service, &events);
        const auto abortOnce = [&](const QString &) {
            if (!abortRequested) {
                abortRequested = true;
                service.abortStream();
            }
        };
        if (fromContent) {
            connect(&service, &QLLMService::streamChunk, this, abortOnce, Qt::DirectConnection);
        } else {
            connect(
                &service, &QLLMService::streamReasoningChunk, this, abortOnce, Qt::DirectConnection);
        }

        service.sendChatCompletionStream(json::array(), json::array(), 0.0);
        QVERIFY2(
            waitUntil([&]() { return !events.errors.isEmpty() || !events.completed.isEmpty(); }),
            "abort produced no terminal signal");
        QVERIFY2(waitForNoReplies(&service), "aborted reply was not deleted");

        QVERIFY(abortRequested);
        QCOMPARE(events.reasoning, QStringList({QStringLiteral("old reasoning")}));
        QCOMPARE(
            events.content,
            fromContent ? QStringList({QStringLiteral("old content")}) : QStringList());
        QCOMPARE(events.errors, QStringList({QStringLiteral("Aborted by user")}));
        QVERIFY(events.toolNames.isEmpty());
        QVERIFY(events.completed.isEmpty());
    }

    void testAbortFromEofProgressSuppressesCompletion()
    {
        MockHttpServer server;
        QVERIFY(server.listen());

        const json delta = {{"content", "eof content"}};
        server.enqueue(deltaResponse(delta, false, false));

        QLLMService service(nullptr, nullptr);
        service.setModel(endpointFor(server));

        StreamEvents events;
        bool         abortRequested = false;
        recordStreamEvents(&service, &events);
        connect(
            &service,
            &QLLMService::streamChunk,
            this,
            [&](const QString &) {
                if (!abortRequested) {
                    abortRequested = true;
                    service.abortStream();
                }
            },
            Qt::DirectConnection);

        service.sendChatCompletionStream(json::array(), json::array(), 0.0);
        QVERIFY2(
            waitUntil([&]() { return !events.errors.isEmpty() || !events.completed.isEmpty(); }),
            "EOF progress produced no terminal signal");
        QVERIFY2(waitForNoReplies(&service), "EOF reply was not deleted");

        QVERIFY(abortRequested);
        QCOMPARE(events.content, QStringList({QStringLiteral("eof content")}));
        QCOMPARE(events.errors, QStringList({QStringLiteral("Aborted by user")}));
        QVERIFY(events.completed.isEmpty());
    }

    void testReasoningCanRestartWithoutOldStateLeak_data()
    {
        QTest::addColumn<bool>("detailsFormat");
        QTest::newRow("reasoning-content") << false;
        QTest::newRow("reasoning-details") << true;
    }

    void testReasoningCanRestartWithoutOldStateLeak()
    {
        QFETCH(bool, detailsFormat);

        MockHttpServer server;
        QVERIFY(server.listen());

        json delta;
        if (detailsFormat) {
            delta["reasoning_details"] = json::array(
                {{{"text", "old reasoning"}}, {{"text", "must not escape"}}});
        } else {
            delta["reasoning_content"] = "old reasoning";
        }
        delta["tool_calls"] = json::array({toolCall(0, QStringLiteral("old_tool"))});
        server.enqueue(deltaResponse(delta, true, true, true));
        server.enqueue(contentOnlyDoneResponse(QStringLiteral("new content")));

        QLLMService service(nullptr, nullptr);
        service.setModel(endpointFor(server));

        StreamEvents events;
        bool         restarted = false;
        recordStreamEvents(&service, &events);
        connect(
            &service,
            &QLLMService::streamReasoningChunk,
            this,
            [&](const QString &) {
                if (!restarted) {
                    restarted = true;
                    service.sendChatCompletionStream(json::array(), json::array(), 0.0);
                }
            },
            Qt::DirectConnection);

        service.sendChatCompletionStream(json::array(), json::array(), 0.0);
        QVERIFY2(
            waitUntil([&]() { return !events.completed.isEmpty() || !events.errors.isEmpty(); }),
            "reasoning restart did not finish");
        QVERIFY2(waitForNoReplies(&service), "restarted replies were not deleted");

        QVERIFY(restarted);
        QVERIFY2(events.errors.isEmpty(), qPrintable(events.errors.join(QLatin1Char('\n'))));
        QCOMPARE(events.reasoning, QStringList({QStringLiteral("old reasoning")}));
        QVERIFY(events.toolNames.isEmpty());
        QCOMPARE(events.completed.size(), 1);
        QCOMPARE(completionContent(events.completed.first()), QStringLiteral("new content"));
        const json &choice  = events.completed.first()["choices"][0];
        const json &message = choice["message"];
        QVERIFY(!choice.contains("finish_reason"));
        QVERIFY(!message.contains("reasoning_content"));
        QVERIFY(!message.contains("reasoning_details"));
        QVERIFY(!message.contains("tool_calls"));
    }

    void testToolCallCanRestartWithoutFollowingOldTool()
    {
        MockHttpServer server;
        QVERIFY(server.listen());

        json delta;
        delta["tool_calls"] = json::array(
            {toolCall(0, QStringLiteral("first_tool")), toolCall(1, QStringLiteral("second_tool"))});
        server.enqueue(deltaResponse(delta, true, true, true));
        server.enqueue(contentOnlyDoneResponse(QStringLiteral("new content")));

        QLLMService service(nullptr, nullptr);
        service.setModel(endpointFor(server));

        StreamEvents events;
        bool         restarted = false;
        recordStreamEvents(&service, &events);
        connect(
            &service,
            &QLLMService::streamToolCall,
            this,
            [&](const QString &, const QString &, const QString &) {
                if (!restarted) {
                    restarted = true;
                    service.sendChatCompletionStream(json::array(), json::array(), 0.0);
                }
            },
            Qt::DirectConnection);

        service.sendChatCompletionStream(json::array(), json::array(), 0.0);
        QVERIFY2(
            waitUntil([&]() { return !events.completed.isEmpty() || !events.errors.isEmpty(); }),
            "tool-call restart did not finish");
        QVERIFY2(waitForNoReplies(&service), "restarted replies were not deleted");

        QVERIFY(restarted);
        QVERIFY2(events.errors.isEmpty(), qPrintable(events.errors.join(QLatin1Char('\n'))));
        QCOMPARE(events.toolNames, QStringList({QStringLiteral("first_tool")}));
        QCOMPARE(events.completed.size(), 1);
        QCOMPARE(completionContent(events.completed.first()), QStringLiteral("new content"));
        const json &choice  = events.completed.first()["choices"][0];
        const json &message = choice["message"];
        QVERIFY(!choice.contains("finish_reason"));
        QVERIFY(!message.contains("tool_calls"));
    }

    void testProgressCanDeleteServiceDirectly()
    {
        MockHttpServer server;
        QVERIFY(server.listen());

        json delta;
        delta["content"]           = "must not escape";
        delta["reasoning_content"] = "delete service";
        delta["tool_calls"]        = json::array({toolCall(0, QStringLiteral("must_not_run"))});
        server.enqueue(deltaResponse(delta, true, true, true));

        QPointer<QLLMService> service = new QLLMService(nullptr, nullptr);
        service->setModel(endpointFor(server));

        StreamEvents events;
        bool         deleted = false;
        recordStreamEvents(service.data(), &events);
        connect(
            service.data(),
            &QLLMService::streamReasoningChunk,
            this,
            [&](const QString &) {
                if (!deleted) {
                    deleted = true;
                    delete service.data();
                }
            },
            Qt::DirectConnection);

        service->sendChatCompletionStream(json::array(), json::array(), 0.0);
        const bool actionObserved = waitUntil([&]() { return deleted || service.isNull(); });
        if (!service.isNull()) {
            service->abortStream();
            delete service.data();
        }

        QVERIFY2(actionObserved, "progress deletion slot did not run");
        QVERIFY(deleted);
        QVERIFY(service.isNull());
        QCOMPARE(events.reasoning, QStringList({QStringLiteral("delete service")}));
        QVERIFY(events.content.isEmpty());
        QVERIFY(events.toolNames.isEmpty());
        QVERIFY(events.errors.isEmpty());
        QVERIFY(events.completed.isEmpty());
    }

    void testTerminalCanDeleteServiceDirectly_data()
    {
        QTest::addColumn<bool>("fail");
        QTest::newRow("complete") << false;
        QTest::newRow("provider-error") << true;
    }

    void testTerminalCanDeleteServiceDirectly()
    {
        QFETCH(bool, fail);

        MockHttpServer server;
        QVERIFY(server.listen());
        if (fail) {
            server.enqueue(
                {QByteArrayLiteral("text/event-stream"), dataLine({{"error", "provider failed"}})});
        } else {
            server.enqueue(contentOnlyDoneResponse(QStringLiteral("complete")));
        }

        QPointer<QLLMService> service = new QLLMService(nullptr, nullptr);
        service->setModel(endpointFor(server));

        int     completionCount = 0;
        int     errorCount      = 0;
        QString content;
        QString error;
        connect(
            service.data(),
            &QLLMService::streamComplete,
            this,
            [&](const json &response) {
                completionCount++;
                content = completionContent(response);
                delete service.data();
            },
            Qt::DirectConnection);
        connect(
            service.data(),
            &QLLMService::streamError,
            this,
            [&](const QString &message) {
                errorCount++;
                error = message;
                delete service.data();
            },
            Qt::DirectConnection);

        service->sendChatCompletionStream(json::array(), json::array(), 0.0);
        QVERIFY2(
            waitUntil([&]() { return service.isNull(); }), "terminal slot did not delete service");

        if (fail) {
            QCOMPARE(error, QStringLiteral("provider failed"));
            QCOMPARE(errorCount, 1);
            QCOMPARE(completionCount, 0);
        } else {
            QCOMPARE(content, QStringLiteral("complete"));
            QCOMPARE(completionCount, 1);
            QCOMPARE(errorCount, 0);
        }
    }

    void testReplyDeletionFailsOnceAndAllowsRestart()
    {
        MockHttpServer server;
        QVERIFY(server.listen());

        const json delta = {{"content", "delete reply"}};
        server.enqueue(deltaResponse(delta, false, true, true));
        server.enqueue(contentOnlyDoneResponse(QStringLiteral("recovered")));

        QLLMService service(nullptr, nullptr);
        service.setModel(endpointFor(server));

        StreamEvents            events;
        QPointer<QNetworkReply> reply;
        bool                    restarted = false;
        recordStreamEvents(&service, &events);
        connect(
            &service,
            &QLLMService::streamChunk,
            this,
            [&](const QString &chunk) {
                if (chunk != QStringLiteral("delete reply") || !reply.isNull()) {
                    return;
                }
                reply = runningReply(&service);
            },
            Qt::DirectConnection);
        connect(
            &service,
            &QLLMService::streamError,
            this,
            [&](const QString &) {
                if (!restarted) {
                    restarted = true;
                    service.sendChatCompletionStream(json::array(), json::array(), 0.0);
                }
            },
            Qt::DirectConnection);

        service.sendChatCompletionStream(json::array(), json::array(), 0.0);
        QVERIFY2(waitUntil([&]() { return !reply.isNull(); }), "stream reply was not found");
        delete reply.data();
        QVERIFY(reply.isNull());
        QVERIFY2(
            waitUntil([&]() { return !events.completed.isEmpty() || events.errors.size() > 1; }),
            "reply deletion recovery did not finish");
        QVERIFY2(waitForNoReplies(&service), "recovery replies were not deleted");

        QVERIFY(restarted);
        QCOMPARE(events.errors, QStringList({QStringLiteral("[HTTP 0] Network reply destroyed")}));
        QCOMPARE(
            events.content,
            QStringList({QStringLiteral("delete reply"), QStringLiteral("recovered")}));
        QVERIFY(events.reasoning.isEmpty());
        QVERIFY(events.toolNames.isEmpty());
        QCOMPARE(events.completed.size(), 1);
        QCOMPARE(completionContent(events.completed.first()), QStringLiteral("recovered"));
    }

    void testDestroyedStreamErrorDoesNotLeakIntoReplacement()
    {
        MockHttpServer server;
        QVERIFY(server.listen());
        server.enqueue(deltaResponse({{"content", "retired"}}, false, true, true));
        server.enqueue(contentOnlyDoneResponse(QStringLiteral("replacement")));

        QLLMService service(nullptr, nullptr);
        service.setModel(endpointFor(server));

        StreamEvents events;
        bool         replaced = false;
        recordStreamEvents(&service, &events);
        connect(
            &server,
            &MockHttpServer::responseSent,
            this,
            [&](int responseIndex) {
                if (responseIndex != 0 || replaced) {
                    return;
                }
                QNetworkReply *reply = runningReply(&service);
                if (reply == nullptr) {
                    return;
                }
                replaced = true;
                delete reply;
                service.sendChatCompletionStream(json::array(), json::array(), 0.0);
            },
            Qt::DirectConnection);

        service.sendChatCompletionStream(json::array(), json::array(), 0.0);
        QVERIFY2(
            waitUntil([&]() { return !events.completed.isEmpty() || !events.errors.isEmpty(); }),
            "replacement stream did not finish");
        QVERIFY2(waitForNoReplies(&service), "replacement stream replies were not deleted");
        QCoreApplication::processEvents();

        QVERIFY(replaced);
        QVERIFY2(events.errors.isEmpty(), qPrintable(events.errors.join(QLatin1Char('\n'))));
        QCOMPARE(events.completed.size(), 1);
        QCOMPARE(completionContent(events.completed.first()), QStringLiteral("replacement"));
    }

    void testInvalidStreamStartKeepsActiveTerminal()
    {
        MockHttpServer server;
        QVERIFY(server.listen());
        server.enqueue(deltaResponse({{"content", "old stream"}}, false, true, true));

        StreamEvents events;
        QLLMService  service(nullptr, nullptr);
        service.setModel(endpointFor(server));
        recordStreamEvents(&service, &events);

        service.sendChatCompletionStream(json::array(), json::array(), 0.0);
        QVERIFY2(waitUntil([&]() { return runningReply(&service) != nullptr; }), "no active reply");
        QPointer<QNetworkReply> oldReply = runningReply(&service);

        service.clearModel();
        service.sendChatCompletionStream(json::array(), json::array(), 0.0);
        QCOMPARE(events.errors, QStringList({QStringLiteral("No LLM endpoint configured")}));

        delete oldReply.data();
        QVERIFY2(waitUntil([&]() { return events.errors.size() == 2; }), "old stream had no terminal");
        QVERIFY2(waitForNoReplies(&service), "old stream reply was not deleted");
        QCOMPARE(
            events.errors,
            QStringList(
                {QStringLiteral("No LLM endpoint configured"),
                 QStringLiteral("[HTTP 0] Network reply destroyed")}));
        QVERIFY(events.completed.isEmpty());
    }

    void responsesToolRoundTrip()
    {
        MockHttpServer server;
        QVERIFY(server.listen());
        auto       endpoint = endpointFor(server);
        const auto api      = llmApiFromName(QStringLiteral("openai-responses"));
        QVERIFY(api.has_value());
        endpoint.api             = *api;
        endpoint.effort          = QStringLiteral("medium");
        endpoint.maxOutputTokens = 1024;
        QLLMService llm;
        llm.setModel(endpoint);
        StreamEvents events;
        recordStreamEvents(&llm, &events);

        const std::string id = QUuid::createUuid().toString().toStdString();
        const json        reasoning
            = {{"type", "reasoning"},
               {"summary", json::array()},
               {"encrypted_content", QUuid::createUuid().toString().toStdString()}};
        const json note
            = {{"type", "message"},
               {"role", "assistant"},
               {"phase", "commentary"},
               {"content", json::array({{{"type", "output_text"}, {"text", "Checking."}}})}};
        const json call
            = {{"type", "function_call"},
               {"id", "item"},
               {"call_id", id},
               {"name", "lookup"},
               {"arguments", "{}"},
               {"status", "completed"}};
        const json items = json::array({reasoning, note, call});
        const json completed
            = {{"status", "completed"},
               {"output", items},
               {"usage",
                {{"input_tokens", 18},
                 {"output_tokens", 9},
                 {"input_tokens_details", {{"cached_tokens", 4}}}}}};
        const json finalMessage
            = {{"type", "message"},
               {"role", "assistant"},
               {"phase", "final_answer"},
               {"content", json::array({{{"type", "output_text"}, {"text", "Done."}}})}};
        const json finalReply = {{"status", "completed"}, {"output", json::array({finalMessage})}};
        const json tool
            = {{"type", "function"},
               {"function", {{"name", "lookup"}, {"parameters", {{"type", "object"}}}}}};
        const json tools   = json::array({tool});
        json       history = json::array(
            {{{"role", "system"}, {"content", "Use the supplied tools."}},
             {{"role", "user"}, {"content", "Check."}}});
        json start         = call;
        start["arguments"] = "";
        start["status"]    = "in_progress";
        QByteArray stream;
        for (const auto &event : json::array(
                 {{{"type", "response.output_text.delta"}, {"delta", "Checking."}},
                  {{"type", "response.output_item.added"}, {"output_index", 2}, {"item", start}},
                  {{"type", "response.function_call_arguments.delta"},
                   {"output_index", 2},
                   {"delta", "{}"}},
                  {{"type", "response.completed"}, {"response", completed}}}))
            stream += multilineEvent(event, "\n");
        server.enqueue({QByteArrayLiteral("text/event-stream"), stream});
        llm.sendChatCompletionStream(history, tools);
        QVERIFY(waitUntil([&] { return !events.completed.empty() || !events.errors.empty(); }));
        QVERIFY2(events.errors.empty(), qPrintable(events.errors.join(' ')));
        QCOMPARE(events.content.join(""), QStringLiteral("Checking."));
        QCOMPARE(events.completed.size(), 1);
        const json first = server.lastRequest();
        QCOMPARE(first.at("input"), history);
        QCOMPARE(first.at("model"), json(endpoint.model.toStdString()));
        QCOMPARE(first.at("store"), json(false));
        QCOMPARE(first.at("stream"), json(true));
        QCOMPARE(first.at("reasoning").at("effort"), json("medium"));
        QCOMPARE(first.at("max_output_tokens"), json(1024));
        QVERIFY(!first.contains("temperature") && !first.contains("messages"));
        QCOMPARE(first.at("tools").at(0).at("name"), json("lookup"));
        QCOMPARE(first.at("tools").at(0).at("strict"), json(false));
        const json result = events.completed.front();
        QCOMPARE(result.at("usage").at("prompt_tokens_details").at("cached_tokens"), json(4));
        const json assistant = result.at("choices").at(0).at("message");
        QCOMPARE(assistant.at("tool_calls").at(0).at("id"), json(id));
        history.push_back(assistant);

        QImage image(2, 2, QImage::Format_RGB32);
        image.fill(Qt::green);
        QBuffer buffer;
        QVERIFY(buffer.open(QIODevice::WriteOnly));
        QVERIFY(image.save(&buffer, "PNG"));
        const std::string url = "data:image/png;base64," + buffer.data().toBase64().toStdString();
        history.push_back(
            {{"role", "tool"},
             {"tool_call_id", id},
             {"content",
              json::array(
                  {{{"type", "image_url"}, {"image_url", {{"url", url}, {"detail", "low"}}}}})}});
        const MockResponse reply{
            QByteArrayLiteral("application/json"), QByteArray::fromStdString(finalReply.dump())};
        server.enqueue(reply);
        const json second = llm.sendChatCompletion(history, tools);
        QCOMPARE(second.at("choices").at(0).at("message").at("content"), json("Done."));
        const json input = server.lastRequest().at("input");
        for (std::size_t i = 0; i < items.size(); ++i)
            QCOMPARE(input.at(i + 2), items.at(i));
        const json output = input.back();
        QCOMPARE(output.at("type"), json("function_call_output"));
        QCOMPARE(output.at("call_id"), json(id));
        QCOMPARE(output.at("output").at(0).at("image_url"), json(url));

        server.enqueue(
            {QByteArrayLiteral("application/json"), QByteArrayLiteral("{\"input_tokens\":38}")});
        QString    error;
        const auto count = llm.countTokens(endpoint, history, tools, endpoint.effort, {}, &error);
        QVERIFY2(count.has_value(), qPrintable(error));
        QCOMPARE(*count, 38);
        QCOMPARE(server.lastRequest().at("input"), input);
        QVERIFY(!server.lastRequest().contains("stream"));

        endpoint.model += QStringLiteral("-other");
        llm.setModel(endpoint);
        server.enqueue(reply);
        const json switched = llm.sendChatCompletion(history, tools);
        QVERIFY(!switched.contains("error"));
        const json changed = server.lastRequest().at("input");
        QCOMPARE(changed.at(2).at("role"), json("assistant"));
        QCOMPARE(changed.at(3).at("call_id"), json(id));
        QVERIFY(changed.dump().find("encrypted_content") == std::string::npos);

        server.enqueue(reply);
        const auto plain = llm.sendRequest(QStringLiteral("Return JSON."), {}, 0.2, true);
        QVERIFY(plain.success);
        QCOMPARE(plain.content, QStringLiteral("Done."));
        QCOMPARE(server.lastRequest().at("text").at("format").at("type"), json("json_object"));
        server.enqueue(reply);
        bool asyncDone = false;
        llm.sendRequestAsync(QStringLiteral("Check."), [&](const LLMResponse &answer) {
            asyncDone = answer.success && answer.content == QStringLiteral("Done.");
        });
        QVERIFY(waitUntil([&] { return asyncDone; }));
    }

    void responsesHistoryKeepsFinalPhase()
    {
        MockHttpServer server;
        QVERIFY(server.listen());
        auto endpoint = endpointFor(server);
        endpoint.api  = LLMApi::OpenAIResponses;
        QLLMService llm;
        llm.setModel(endpoint);
        const json item
            = {{"type", "message"},
               {"role", "assistant"},
               {"phase", "final_answer"},
               {"content", json::array({{{"type", "output_text"}, {"text", "Done"}}})}};
        const json reply = {{"status", "completed"}, {"output", json::array({item})}};
        const MockResponse
            answer{QByteArrayLiteral("application/json"), QByteArray::fromStdString(reply.dump())};
        server.enqueue(answer);
        server.enqueue(answer);
        QSocToolRegistry registry;
        QSocAgentConfig  config;
        config.autoLoadMemory = false;
        QSocAgent agent(nullptr, &llm, &registry, config);
        QCOMPARE(agent.run(QStringLiteral("First")), QStringLiteral("Done"));
        json history                                   = agent.getMessages();
        json old                                       = history.back();
        old["responses_replay"]["output"][0]["status"] = "incomplete";
        history.push_back(old);
        agent.setMessages(history);
        QCOMPARE(agent.run(QStringLiteral("Second")), QStringLiteral("Done"));
        const auto input = server.lastRequest().at("input");
        QVERIFY(std::find(input.begin(), input.end(), item) != input.end());
        const json text = {{"role", "assistant"}, {"content", "Done"}};
        QVERIFY(std::find(input.begin(), input.end(), text) != input.end());
        const auto &partial = old["responses_replay"]["output"][0];
        QVERIFY(std::find(input.begin(), input.end(), partial) == input.end());
    }

    void responsesIncompleteAssistantMessage()
    {
        MockHttpServer server;
        QVERIFY(server.listen());
        auto endpoint = endpointFor(server);
        endpoint.api  = LLMApi::OpenAIResponses;
        QLLMService llm;
        llm.setModel(endpoint);
        const json item
            = {{"type", "message"},
               {"role", "assistant"},
               {"status", "incomplete"},
               {"content", json::array({{{"type", "output_text"}, {"text", "partial draft"}}})}};
        const json reply = {{"status", "completed"}, {"output", json::array({item})}};
        server.enqueue({QByteArrayLiteral("application/json"), encodedJson(reply)});
        const auto result = sendSyncRequest(&llm, false);
        QVERIFY(result.content.isEmpty());
        QVERIFY2(
            result.error.contains(QStringLiteral("incomplete"), Qt::CaseInsensitive),
            qPrintable(result.error));
    }

    void interruptedProviderStream_data()
    {
        QTest::addColumn<bool>("messagesApi");
        QTest::addColumn<QByteArray>("end");
        QTest::addColumn<QLLMStreamFailure>("expected");
        QTest::newRow("mismatched-output-index")
            << false
            << multilineEvent(
                   {{"type", "response.function_call_arguments.delta"},
                    {"output_index", quint64{1} << 32},
                    {"delta", "{}"}},
                   "\n")
            << QLLMStreamFailure::Other;
        QTest::newRow("responses-eof") << false << QByteArray() << QLLMStreamFailure::Transient;
        QTest::newRow("responses-chat-sentinel")
            << false << QByteArray("data: [DONE]\n\n") << QLLMStreamFailure::Transient;
        QTest::newRow("messages-chat-sentinel")
            << true << QByteArray("data: [DONE]\n\n") << QLLMStreamFailure::Transient;
        QTest::newRow("provider-error")
            << false << multilineEvent({{"type", "error"}, {"message", "unavailable"}}, "\n")
            << QLLMStreamFailure::Other;
        QTest::newRow("incomplete")
            << false
            << multilineEvent(
                   {{"type", "response.incomplete"},
                    {"response",
                     {{"status", "incomplete"},
                      {"incomplete_details", {{"reason", "max_output_tokens"}}}}}},
                   "\n")
            << QLLMStreamFailure::IncompleteToolCall;
        const auto limit
            = multilineEvent(
                  {{"type", "message_delta"}, {"delta", {{"stop_reason", "max_tokens"}}}}, "\n")
              + multilineEvent({{"type", "message_stop"}}, "\n");
        QTest::newRow("messages-text-limit") << true << limit << QLLMStreamFailure::OutputLimit;
        const json tool
            = {{"type", "tool_use"}, {"id", "one"}, {"name", "lookup"}, {"input", json::object()}};
        QTest::newRow("messages-tool-limit")
            << true
            << multilineEvent(
                   {{"type", "content_block_start"}, {"index", 0}, {"content_block", tool}}, "\n")
                   + limit
            << QLLMStreamFailure::IncompleteToolCall;
    }

    void interruptedProviderStream()
    {
        QFETCH(bool, messagesApi);
        QFETCH(QByteArray, end);
        QFETCH(QLLMStreamFailure, expected);
        MockHttpServer server;
        QVERIFY(server.listen());
        const json partial
            = messagesApi
                  ? json{{"type", "message_start"}, {"message", json::object()}}
                  : json{
                        {"type", "response.output_item.added"},
                        {"output_index", 0},
                        {"item",
                         {{"type", "function_call"}, {"name", "lookup"}, {"call_id", "one"}}}};
        server.enqueue(
            {QByteArrayLiteral("text/event-stream"), multilineEvent(partial, "\n") + end});
        QLLMService llm;
        auto        endpoint = endpointFor(server);
        endpoint.api         = messagesApi ? LLMApi::AnthropicMessages : LLMApi::OpenAIResponses;
        llm.setModel(endpoint);
        StreamEvents events;
        recordStreamEvents(&llm, &events);
        auto failure        = QLLMStreamFailure::Other;
        bool hitOutputLimit = false;
        connect(&llm, &QLLMService::streamError, &events, [&](const QString &, QLLMStreamError error) {
            failure        = error.kind;
            hitOutputLimit = error.hitOutputLimit();
        });
        llm.sendChatCompletionStream(json::array(), json::array());
        QVERIFY(waitUntil([&] { return !events.errors.empty() || !events.completed.empty(); }));
        QCOMPARE(events.errors.size(), 1);
        QCOMPARE(failure, expected);
        QCOMPARE(
            hitOutputLimit,
            expected == QLLMStreamFailure::OutputLimit
                || expected == QLLMStreamFailure::IncompleteToolCall);
        QVERIFY(events.completed.empty());
    }

    void multilineSseEvents_data()
    {
        QTest::addColumn<bool>("anthropic");
        QTest::addColumn<QByteArray>("newline");
        QTest::addColumn<int>("split");
        QTest::newRow("chat-lf") << false << QByteArray("\n") << 0;
        QTest::newRow("chat-crlf") << false << QByteArray("\r\n") << 0;
        QTest::newRow("messages-lf") << true << QByteArray("\n") << 0;
        QTest::newRow("messages-crlf") << true << QByteArray("\r\n") << 0;
        QTest::newRow("chat-cr-open") << false << QByteArray("\r") << 2;
        QTest::newRow("messages-cr-open") << true << QByteArray("\r") << 2;
        QTest::newRow("chat-mixed") << false << QByteArray("mixed") << 0;
        QTest::newRow("messages-mixed") << true << QByteArray("mixed") << 0;
        QTest::newRow("chat-crlf-split") << false << QByteArray("\r\n") << 1;
        QTest::newRow("messages-crlf-split") << true << QByteArray("\r\n") << 1;
    }

    void multilineSseEvents()
    {
        QFETCH(bool, anthropic);
        QFETCH(QByteArray, newline);
        QFETCH(int, split);
        MockHttpServer server;
        QVERIFY(server.listen());
        const std::string text = QStringLiteral("clock α").toStdString();
        const std::string id   = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
        json              events;
        if (anthropic) {
            events = json::array(
                {{{"type", "message_start"}, {"message", {{"usage", {{"input_tokens", 12}}}}}},
                 {{"type", "content_block_start"},
                  {"index", 0},
                  {"content_block", {{"type", "text"}, {"text", ""}}}},
                 {{"type", "content_block_delta"},
                  {"index", 0},
                  {"delta", {{"type", "text_delta"}, {"text", text}}}},
                 {{"type", "content_block_stop"}, {"index", 0}},
                 {{"type", "content_block_start"},
                  {"index", 1},
                  {"content_block",
                   {{"type", "tool_use"}, {"id", id}, {"name", "lookup"}, {"input", json::object()}}}},
                 {{"type", "content_block_delta"},
                  {"index", 1},
                  {"delta", {{"type", "input_json_delta"}, {"partial_json", "{\"signal\":"}}}},
                 {{"type", "content_block_delta"},
                  {"index", 1},
                  {"delta", {{"type", "input_json_delta"}, {"partial_json", "\"clk\"}"}}}},
                 {{"type", "content_block_stop"}, {"index", 1}},
                 {{"type", "message_delta"},
                  {"delta", {{"stop_reason", "tool_use"}}},
                  {"usage", {{"output_tokens", 8}}}},
                 {{"type", "message_stop"}}});
        } else {
            events = json::array(
                {{{"choices", json::array({{{"delta", {{"content", text}}}}})}},
                 {{"choices",
                   json::array(
                       {{{"delta",
                          {{"tool_calls",
                            json::array(
                                {{{"index", 0},
                                  {"id", id},
                                  {"type", "function"},
                                  {"function",
                                   {{"name", "lookup"}, {"arguments", "{\"signal\":"}}}}})}}}}})}},
                 {{"choices",
                   json::array(
                       {{{"delta",
                          {{"tool_calls",
                            json::array(
                                {{{"index", 0}, {"function", {{"arguments", "\"clk\"}"}}}}})}}},
                         {"finish_reason", "tool_calls"}}})}},
                 {{"choices", json::array()},
                  {"usage", {{"prompt_tokens", 12}, {"completion_tokens", 8}}}}});
        }
        const QByteArray separator = newline == "mixed" ? QByteArray("\n") : newline;
        QByteArray       body      = QByteArray::fromHex("efbbbf") + ": keepalive" + separator;
        for (const auto &event : events)
            body += multilineEvent(event, separator);
        if (!anthropic)
            body += "data: [DONE]" + separator + separator;
        if (newline == "mixed") {
            QByteArray mixed;
            int        ending = 0;
            for (const char ch : body) {
                if (ch != '\n') {
                    mixed += ch;
                    continue;
                }
                mixed += ending % 3 == 0 ? "\r\n" : ending % 3 == 1 ? "\n" : "\r";
                ++ending;
            }
            body = std::move(mixed);
        }
        MockResponse response{QByteArrayLiteral("text/event-stream"), body};
        response.holdOpen = split == 2;
        if (split == 1) {
            const auto textAt    = body.indexOf(QStringLiteral("α").toUtf8());
            const auto delimiter = body.indexOf("\r\n\r\n", textAt);
            QVERIFY(delimiter >= 0);
            response.splitAt = delimiter + 3;
        } else if (split == 0) {
            response.splitAt = body.indexOf(QStringLiteral("α").toUtf8()) + 1;
        }
        server.enqueue(response);
        QLLMService service;
        auto        endpoint = endpointFor(server);
        endpoint.api         = anthropic ? LLMApi::AnthropicMessages : LLMApi::OpenAIChat;
        service.setModel(endpoint);
        StreamEvents output;
        recordStreamEvents(&service, &output);
        service.sendChatCompletionStream(json::array(), json::array(), 0.0);
        QVERIFY(waitUntil([&] { return server.requestCount() == 1; }));
        if (split != 2) {
            if (split == 1)
                QVERIFY(waitUntil(
                    [&] { return !output.content.isEmpty() || !output.errors.isEmpty(); }));
            QVERIFY(output.errors.isEmpty());
            QVERIFY(output.completed.isEmpty());
            QVERIFY(server.releaseSplit());
        }
        QVERIFY(waitUntil([&] { return !output.completed.isEmpty() || !output.errors.isEmpty(); }));
        QVERIFY2(output.errors.isEmpty(), qPrintable(output.errors.join('\n')));
        QCOMPARE(output.completed.size(), 1);
        const auto &message = output.completed.first()["choices"][0]["message"];
        QCOMPARE(message["content"], json(text));
        QCOMPARE(message["tool_calls"][0]["id"], json(id));
        QCOMPARE(message["tool_calls"][0]["function"]["name"], json("lookup"));
        QCOMPARE(
            json::parse(message["tool_calls"][0]["function"]["arguments"].get<std::string>()),
            json({{"signal", "clk"}}));
        QCOMPARE(output.completed.first()["choices"][0]["finish_reason"], json("tool_calls"));
        QCOMPARE(output.completed.first()["usage"]["prompt_tokens"], json(12));
        if (split == 2)
            QVERIFY(!server.eofSent(0));
        else
            QVERIFY(waitForNoReplies(&service));
    }

    void multilineSseEventLimit()
    {
        MockHttpServer server;
        QVERIFY(server.listen());
        json event = {{"choices", json::array({{{"delta", {{"content", "bounded"}}}}})}};
        for (int i = 0; i < 30; ++i)
            event["extra" + std::to_string(i)] = std::string(16, 'x');
        server.enqueue(
            {QByteArrayLiteral("text/event-stream"), multilineEvent(event, "\n"), 0, true});
        QLLMService service;
        auto        endpoint                  = endpointFor(server);
        endpoint.responseLimits.maxEventBytes = 256;
        service.setModel(endpoint);
        StreamEvents output;
        recordStreamEvents(&service, &output);
        service.sendChatCompletionStream(json::array(), json::array(), 0.0);
        QVERIFY(waitUntil([&] { return !output.errors.isEmpty() || !output.completed.isEmpty(); }));
        QCOMPARE(output.errors.size(), 1);
        QVERIFY(output.errors.first().contains("event limit"));
        QVERIFY(output.content.isEmpty());
        QVERIFY(output.completed.isEmpty());
        QVERIFY(waitForNoReplies(&service));
    }

    void testMalformedStreamFailsAtomically_data()
    {
        QTest::addColumn<QByteArray>("malformedLine");

        QTest::newRow("syntax") << QByteArrayLiteral("data: {\n\n");

        json wrongChoices;
        wrongChoices["choices"] = 1;
        QTest::newRow("choices-type") << dataLine(wrongChoices);

        QTest::newRow("number-range") << QByteArrayLiteral("data: 1e10000\n\n");

        json badToolCall;
        badToolCall["choices"] = json::array();
        badToolCall["choices"].push_back(json::object());
        badToolCall["choices"][0]["delta"]["content"]           = "must not escape";
        badToolCall["choices"][0]["delta"]["reasoning_content"] = "must not escape";
        badToolCall["choices"][0]["delta"]["tool_calls"] = json::array({{{"index", "invalid"}}});
        QTest::newRow("tool-index") << dataLine(badToolCall);

        badToolCall["choices"][0]["delta"]["tool_calls"] = json::array(
            {{{"index", 0}, {"type", "command"}}});
        QTest::newRow("tool-type") << dataLine(badToolCall);

        QByteArray invalidUtf8 = QByteArrayLiteral("data: {\"choices\":[{\"delta\":{\"content\":\"");
        invalidUtf8.append(char(0xff));
        invalidUtf8 += QByteArrayLiteral("\"}}]}\n\n");
        QTest::newRow("invalid-utf8") << invalidUtf8;
    }

    void testMalformedStreamFailsAtomically()
    {
        QFETCH(QByteArray, malformedLine);

        MockHttpServer server;
        QVERIFY(server.listen());

        MockResponse response = contentOnlyDoneResponse(QStringLiteral("must not escape"));
        response.body.prepend(malformedLine);
        server.enqueue(response);

        StreamEvents events;
        QLLMService  service(nullptr, nullptr);
        service.setModel(endpointFor(server));
        recordStreamEvents(&service, &events);

        service.sendChatCompletionStream(json::array(), json::array(), 0.0);
        QVERIFY2(
            waitUntil([&]() { return !events.errors.isEmpty() || !events.completed.isEmpty(); }),
            "malformed stream produced no terminal signal");
        QVERIFY2(waitForNoReplies(&service), "malformed stream reply was not deleted");

        QCOMPARE(
            events.errors, QStringList({QStringLiteral("Malformed streaming response from LLM")}));
        QVERIFY(events.content.isEmpty());
        QVERIFY(events.reasoning.isEmpty());
        QVERIFY(events.toolNames.isEmpty());
        QVERIFY(events.completed.isEmpty());
    }

    void testConflictingStreamToolIdentityFails_data()
    {
        QTest::addColumn<QByteArray>("secondCallBody");

        json call  = toolCall(0, QStringLiteral("runtime_tool"));
        call["id"] = "different_id";
        QTest::newRow("id") << encodedJson(call);

        call                     = toolCall(0, QStringLiteral("runtime_tool"));
        call["function"]["name"] = "different_tool";
        QTest::newRow("name") << encodedJson(call);
    }

    void testConflictingStreamToolIdentityFails()
    {
        QFETCH(QByteArray, secondCallBody);

        MockHttpServer server;
        QVERIFY(server.listen());
        const auto chunk = [](const json &call) {
            return json{
                {"choices", json::array({{{"delta", {{"tool_calls", json::array({call})}}}}})},
            };
        };
        const json secondCall = json::parse(secondCallBody.constBegin(), secondCallBody.constEnd());
        QByteArray body       = dataLine(chunk(toolCall(0, QStringLiteral("runtime_tool"))));
        body += dataLine(chunk(secondCall));
        body += QByteArrayLiteral("data: [DONE]\n\n");
        server.enqueue({QByteArrayLiteral("text/event-stream"), body});

        StreamEvents events;
        QLLMService  service(nullptr, nullptr);
        service.setModel(endpointFor(server));
        recordStreamEvents(&service, &events);

        service.sendChatCompletionStream(json::array(), json::array(), 0.0);
        QVERIFY2(
            waitUntil([&]() { return !events.errors.isEmpty() || !events.completed.isEmpty(); }),
            "conflicting tool identity produced no terminal signal");
        QVERIFY2(waitForNoReplies(&service), "conflicting stream reply was not deleted");

        QCOMPARE(
            events.errors, QStringList({QStringLiteral("Malformed streaming response from LLM")}));
        QCOMPARE(events.toolNames, QStringList({QStringLiteral("runtime_tool")}));
        QVERIFY(events.completed.isEmpty());
    }

    void testNonSseSuccessBodyFails()
    {
        MockHttpServer server;
        QVERIFY(server.listen());
        server.enqueue(jsonResponse(QStringLiteral("must not become an empty reply")));

        StreamEvents events;
        QLLMService  service(nullptr, nullptr);
        service.setModel(endpointFor(server));
        recordStreamEvents(&service, &events);

        service.sendChatCompletionStream(json::array(), json::array(), 0.0);
        QVERIFY2(
            waitUntil([&]() { return !events.errors.isEmpty() || !events.completed.isEmpty(); }),
            "non-SSE response produced no terminal signal");
        QVERIFY2(waitForNoReplies(&service), "non-SSE stream reply was not deleted");

        QCOMPARE(
            events.errors, QStringList({QStringLiteral("Malformed streaming response from LLM")}));
        QVERIFY(events.content.isEmpty());
        QVERIFY(events.completed.isEmpty());
    }

    void testSseControlFieldsAreIgnored()
    {
        MockHttpServer server;
        QVERIFY(server.listen());
        MockResponse response = contentOnlyDoneResponse(QStringLiteral("complete"));
        response.body.prepend(QByteArrayLiteral(
            ": keepalive\n"
            "event\n"
            "id\n"
            "retry\n"
            "data\n"
            "vendor-control: value\n\n"));
        server.enqueue(response);

        StreamEvents events;
        QLLMService  service(nullptr, nullptr);
        service.setModel(endpointFor(server));
        recordStreamEvents(&service, &events);

        service.sendChatCompletionStream(json::array(), json::array(), 0.0);
        QVERIFY2(
            waitUntil([&]() { return !events.errors.isEmpty() || !events.completed.isEmpty(); }),
            "SSE control fields produced no terminal signal");
        QVERIFY2(waitForNoReplies(&service), "SSE control reply was not deleted");

        QVERIFY(events.errors.isEmpty());
        QCOMPARE(events.completed.size(), 1);
        QCOMPARE(completionContent(events.completed.first()), QStringLiteral("complete"));
    }

    void testStreamWithoutAssistantChoiceFails_data()
    {
        QTest::addColumn<QByteArray>("body");

        QTest::newRow("empty") << QByteArray();
        QTest::newRow("control-only")
            << QByteArrayLiteral(": keepalive\nevent: ping\nvendor-control: value\n\n");
        QTest::newRow("usage-only")
            << dataLine(
                   {{"choices", json::array()},
                    {"usage", {{"prompt_tokens", 1}, {"completion_tokens", 0}}}})
                   + QByteArrayLiteral("data: [DONE]\n\n");
        QTest::newRow("done-only") << QByteArrayLiteral("data: [DONE]\n\n");
    }

    void testStreamWithoutAssistantChoiceFails()
    {
        QFETCH(QByteArray, body);

        MockHttpServer server;
        QVERIFY(server.listen());
        server.enqueue({QByteArrayLiteral("text/event-stream"), body});

        StreamEvents events;
        QLLMService  service(nullptr, nullptr);
        service.setModel(endpointFor(server));
        recordStreamEvents(&service, &events);

        service.sendChatCompletionStream(json::array(), json::array(), 0.0);
        QVERIFY2(
            waitUntil([&]() { return !events.errors.isEmpty() || !events.completed.isEmpty(); }),
            "stream without assistant choice produced no terminal signal");
        QVERIFY2(waitForNoReplies(&service), "empty stream reply was not deleted");

        QCOMPARE(
            events.errors, QStringList({QStringLiteral("Malformed streaming response from LLM")}));
        QVERIFY(events.completed.isEmpty());
    }

    void streamFailureClassification_data()
    {
        using Failure = QLLMStreamFailure;
        QTest::addColumn<LLMApi>("api");
        QTest::addColumn<int>("status");
        QTest::addColumn<QByteArray>("body");
        QTest::addColumn<QLLMStreamFailure>("expected");
        const auto chat      = LLMApi::OpenAIChat;
        const auto responses = LLMApi::OpenAIResponses;
        QTest::newRow("responses-empty-eof")
            << responses << 200 << QByteArray() << Failure::Transient;
        QTest::newRow("chat-keepalive-eof")
            << chat << 200 << QByteArray(": ping\n\n") << Failure::Transient;
        QTest::newRow("messages-ping-eof") << LLMApi::AnthropicMessages << 200
                                           << dataLine({{"type", "ping"}}) << Failure::Transient;
        QTest::newRow("done-without-choice")
            << chat << 200 << QByteArray("data: [DONE]\n\n") << Failure::Other;
        QTest::newRow("invalid-json")
            << responses << 200 << QByteArray("data: {\n\n") << Failure::Other;
        QTest::newRow("not-sse") << chat << 200 << QByteArray("not an event") << Failure::Other;
        QTest::newRow("empty-object") << chat << 200 << dataLine(json::object()) << Failure::Other;
        const json error  = {{"code", "server_error"}, {"message", "try later"}};
        const json limit  = {{"code", "rate_limit_exceeded"}, {"message", "try later"}};
        const auto failed = [](const json &detail) {
            return dataLine(
                {{"type", "response.failed"},
                 {"response", {{"status", "failed"}, {"error", detail}}}});
        };
        QTest::newRow("responses-failed")
            << responses << 200 << failed(error) << Failure::Transient;
        QTest::newRow("responses-limited")
            << responses << 200 << failed(limit) << Failure::RateLimited;
        QTest::newRow("responses-error")
            << responses << 200 << dataLine({{"type", "error"}, {"error", error}})
            << Failure::Transient;
        QTest::newRow("responses-bad-input")
            << responses << 200 << failed({{"code", "invalid_request_error"}}) << Failure::Other;
        QTest::newRow("chat-error")
            << chat << 200 << dataLine({{"error", error}}) << Failure::Transient;
        QTest::newRow("chat-limited")
            << chat << 200 << dataLine({{"error", limit}}) << Failure::RateLimited;
        QTest::newRow("http-408") << chat << 408 << QByteArray() << Failure::Transient;
        QTest::newRow("http-400") << chat << 400 << dataLine({{"error", error}}) << Failure::Other;
    }

    void streamFailureClassification()
    {
        QFETCH(LLMApi, api);
        QFETCH(int, status);
        QFETCH(QByteArray, body);
        QFETCH(QLLMStreamFailure, expected);
        MockHttpServer server;
        QVERIFY(server.listen());
        MockResponse response{QByteArrayLiteral("text/event-stream; charset=utf-8"), body};
        response.status = status;
        server.enqueue(response);
        auto endpoint = endpointFor(server);
        endpoint.api  = api;
        QLLMService service;
        service.setModel(endpoint);
        StreamEvents events;
        recordStreamEvents(&service, &events);
        QLLMStreamError details;
        connect(
            &service,
            &QLLMService::streamError,
            &events,
            [&](const QString &, QLLMStreamError failure) { details = failure; });
        service.sendChatCompletionStream(json::array(), json::array(), 0.0);
        QVERIFY(waitUntil([&] { return !events.errors.isEmpty() || !events.completed.isEmpty(); }));
        QCOMPARE(events.errors.size(), 1);
        QVERIFY(events.completed.isEmpty());
        QCOMPARE(details.kind, expected);
        if (status == 200 && body.contains("try later"))
            QCOMPARE(events.errors.first(), QStringLiteral("try later"));
    }

    void billingErrors_data()
    {
        QTest::addColumn<int>("status");
        QTest::addColumn<QString>("code");
        QTest::addColumn<QString>("expected");
        QTest::newRow("credit") << 429 << QStringLiteral("credit_balance_exhausted")
                                << QStringLiteral("Credit balance");
        QTest::newRow("quota") << 429 << QStringLiteral("insufficient_quota")
                               << QStringLiteral("Quota exhausted");
        QTest::newRow("billing") << 402 << QStringLiteral("billing_error")
                                 << QStringLiteral("Billing error");
        QTest::newRow("limit-event") << 200 << QStringLiteral("project_spend_limit_exceeded")
                                     << QStringLiteral("Usage limit");
    }

    void billingErrors()
    {
        QFETCH(int, status);
        QFETCH(QString, code);
        QFETCH(QString, expected);
        MockHttpServer server;
        QVERIFY(server.listen());
        const json event
            = {{"type", "error"}, {"status", 429}, {"error", {{"code", code.toStdString()}}}};
        MockResponse
            response{QByteArrayLiteral("application/json"), QByteArray::fromStdString(event.dump())};
        response.status = status;
        if (status == 200) {
            response.contentType = QByteArrayLiteral("text/event-stream");
            response.body        = dataLine(event);
        }
        server.enqueue(response);
        auto endpoint = endpointFor(server);
        endpoint.api  = LLMApi::OpenAIResponses;
        QLLMService service;
        service.setModel(endpoint);
        StreamEvents events;
        recordStreamEvents(&service, &events);
        QLLMStreamError details;
        connect(
            &service,
            &QLLMService::streamError,
            &events,
            [&](const QString &, QLLMStreamError failure) { details = failure; });
        service.sendChatCompletionStream(json::array(), json::array(), 0.0);
        QVERIFY(waitUntil([&] { return !events.errors.isEmpty(); }));
        QCOMPARE(details.kind, QLLMStreamFailure::Billing);
        QCOMPARE(details.retryAfterMs, -1);
        QVERIFY(events.errors.first().startsWith(expected));
        if (status != 200) {
            server.enqueue(response);
            const auto result = service.sendChatCompletion(json::array(), json::array(), 0.0);
            QVERIFY(
                QString::fromStdString(result.at("error").get<std::string>()).startsWith(expected));
        }
    }

    void responsesStreamError_data()
    {
        QTest::addColumn<int>("status");
        QTest::addColumn<bool>("limited");
        QTest::newRow("nested") << 200 << false;
        QTest::newRow("event-limit") << 200 << true;
        QTest::newRow("http-limit") << 429 << false;
    }

    void responsesStreamError()
    {
        QFETCH(int, status);
        QFETCH(bool, limited);
        MockHttpServer server;
        QVERIFY(server.listen());
        json event = {{"type", "error"}, {"error", {{"message", "provider detail"}}}};
        if (limited)
            event["status"] = 429;
        MockResponse response{QByteArrayLiteral("text/event-stream"), dataLine(event)};
        response.status = status;
        server.enqueue(response);
        auto endpoint = endpointFor(server);
        endpoint.api  = LLMApi::OpenAIResponses;
        QLLMService service;
        service.setModel(endpoint);
        StreamEvents events;
        recordStreamEvents(&service, &events);
        QLLMStreamError details;
        connect(
            &service,
            &QLLMService::streamError,
            &events,
            [&](const QString &, QLLMStreamError failure) { details = failure; });
        service.sendChatCompletionStream(json::array(), json::array(), 0.0);
        QVERIFY(waitUntil([&] { return !events.errors.isEmpty(); }));
        QCOMPARE(events.errors.size(), 1);
        QVERIFY(events.completed.isEmpty());
        QCOMPARE(details.kind == QLLMStreamFailure::RateLimited, limited || status == 429);
        if (status == 429) {
            QVERIFY(events.errors.first().startsWith(QStringLiteral("[HTTP 429]")));
            QCOMPARE(details.retryAfterMs, 45000);
        } else {
            QVERIFY(events.errors.first().endsWith(QStringLiteral("provider detail")));
        }
    }

    void testStreamProviderError_data()
    {
        QTest::addColumn<QByteArray>("errorLine");
        QTest::addColumn<QString>("expectedError");

        QTest::newRow("string") << dataLine({{"error", "service overloaded"}})
                                << QStringLiteral("service overloaded");
        QTest::newRow("blank-string") << dataLine({{"error", "   "}})
                                      << QStringLiteral("LLM provider returned a streaming error");
        QTest::newRow("object-message") << dataLine({{"error", {{"message", "quota exhausted"}}}})
                                        << QStringLiteral("quota exhausted");
        QTest::newRow("object-without-message")
            << dataLine({{"error", {{"code", "runtime_error"}}}})
            << QStringLiteral("LLM provider returned a streaming error");
    }

    void testStreamProviderError()
    {
        QFETCH(QByteArray, errorLine);
        QFETCH(QString, expectedError);

        MockHttpServer server;
        QVERIFY(server.listen());

        MockResponse response = contentOnlyDoneResponse(QStringLiteral("must not escape"));
        response.body.prepend(errorLine);
        server.enqueue(response);

        StreamEvents events;
        QLLMService  service(nullptr, nullptr);
        service.setModel(endpointFor(server));
        recordStreamEvents(&service, &events);

        service.sendChatCompletionStream(json::array(), json::array(), 0.0);
        QVERIFY2(
            waitUntil([&]() { return !events.errors.isEmpty() || !events.completed.isEmpty(); }),
            "provider stream error produced no terminal signal");
        QVERIFY2(waitForNoReplies(&service), "provider error reply was not deleted");

        QCOMPARE(events.errors, QStringList({expectedError}));
        QVERIFY(events.content.isEmpty());
        QVERIFY(events.reasoning.isEmpty());
        QVERIFY(events.toolNames.isEmpty());
        QVERIFY(events.completed.isEmpty());
    }

    void testStreamTransportErrorFailsOnce()
    {
        MockHttpServer server;
        QVERIFY(server.listen());

        StreamEvents events;
        QLLMService  service(nullptr, nullptr);
        service.setModel(endpointFor(server));
        recordStreamEvents(&service, &events);

        service.sendChatCompletionStream(json::array(), json::array(), 0.0);
        QVERIFY2(
            waitUntil([&]() { return !events.errors.isEmpty() || !events.completed.isEmpty(); }),
            "transport failure produced no terminal signal");
        QVERIFY2(waitForNoReplies(&service), "transport failure reply was not deleted");
        QCoreApplication::processEvents();

        QCOMPARE(events.errors.size(), 1);
        QVERIFY(events.errors.first().startsWith(QStringLiteral("[HTTP 0] ")));
        QVERIFY(events.completed.isEmpty());
    }

    void testBufferedChunkPrecedesTransportError_data()
    {
        QTest::addColumn<bool>("split");
        QTest::newRow("single-read") << false;
        QTest::newRow("split-read") << true;
    }

    void testBufferedChunkPrecedesTransportError()
    {
        QFETCH(bool, split);

        MockHttpServer server;
        QVERIFY(server.listen());

        const json   chunk = {{"choices", json::array({{{"delta", {{"content", "received"}}}}})}};
        MockResponse response      = {QByteArrayLiteral("text/event-stream"), dataLine(chunk)};
        response.truncateTransport = true;
        if (split) {
            const qsizetype contentStart = response.body.indexOf("received");
            QVERIFY(contentStart >= 0);
            response.splitAt = contentStart + 3;
        }
        server.enqueue(response);

        StreamEvents events;
        QLLMService  service(nullptr, nullptr);
        service.setModel(endpointFor(server));
        recordStreamEvents(&service, &events);

        QObject                 callbacks;
        QPointer<QNetworkReply> splitReply;
        bool                    firstSegmentConsumed = !split;
        bool                    remainderReleased    = !split;
        connect(
            &server,
            &MockHttpServer::responseSent,
            &callbacks,
            [&](int responseIndex) {
                if (!split || responseIndex != 0 || !splitReply.isNull()) {
                    return;
                }
                splitReply = runningReply(&service);
                if (splitReply.isNull()) {
                    return;
                }
                connect(
                    splitReply.data(),
                    &QNetworkReply::readyRead,
                    &callbacks,
                    [&]() {
                        if (remainderReleased) {
                            return;
                        }
                        firstSegmentConsumed = splitReply->bytesAvailable() == 0;
                        remainderReleased    = server.releaseSplit();
                    },
                    Qt::DirectConnection);
            },
            Qt::DirectConnection);

        QStringList order;
        connect(&service, &QLLMService::streamChunk, this, [&](const QString &) {
            order.append(QStringLiteral("content"));
        });
        connect(&service, &QLLMService::streamError, this, [&](const QString &) {
            order.append(QStringLiteral("error"));
        });

        service.sendChatCompletionStream(json::array(), json::array(), 0.0);
        QVERIFY2(
            waitUntil([&]() { return !events.errors.isEmpty() || !events.completed.isEmpty(); }),
            "truncated stream produced no terminal signal");
        QVERIFY2(waitForNoReplies(&service), "truncated stream reply was not deleted");

        QCOMPARE(events.content, QStringList({QStringLiteral("received")}));
        QCOMPARE(order, QStringList({QStringLiteral("content"), QStringLiteral("error")}));
        QCOMPARE(events.errors.size(), 1);
        QVERIFY(events.completed.isEmpty());
        QVERIFY(firstSegmentConsumed);
        QVERIFY(remainderReleased);
    }

    void testSplitUtf8AndCompactDataFieldComplete()
    {
        MockHttpServer server;
        QVERIFY(server.listen());

        const QString expected = QStringLiteral("汉字🙂");
        MockResponse  response = contentOnlyDoneResponse(expected);
        response.body.replace(QByteArrayLiteral("data: "), QByteArrayLiteral("data:"));
        const QByteArray firstCharacter = QStringLiteral("汉").toUtf8();
        const qsizetype  characterStart = response.body.indexOf(firstCharacter);
        QVERIFY(characterStart >= 0);
        response.splitAt = characterStart + 1;
        server.enqueue(response);

        StreamEvents events;
        QLLMService  service(nullptr, nullptr);
        service.setModel(endpointFor(server));
        recordStreamEvents(&service, &events);

        QObject                 callbacks;
        QPointer<QNetworkReply> splitReply;
        bool                    firstReadyRead       = false;
        bool                    firstSegmentConsumed = false;
        bool                    remainderReleased    = false;
        connect(
            &server,
            &MockHttpServer::responseSent,
            &callbacks,
            [&](int responseIndex) {
                if (responseIndex != 0 || !splitReply.isNull()) {
                    return;
                }
                splitReply = runningReply(&service);
                if (splitReply.isNull()) {
                    return;
                }
                connect(
                    splitReply.data(),
                    &QNetworkReply::readyRead,
                    &callbacks,
                    [&]() {
                        if (remainderReleased) {
                            return;
                        }
                        firstReadyRead       = true;
                        firstSegmentConsumed = splitReply->bytesAvailable() == 0;
                        remainderReleased    = server.releaseSplit();
                    },
                    Qt::DirectConnection);
            },
            Qt::DirectConnection);

        service.sendChatCompletionStream(json::array(), json::array(), 0.0);
        QVERIFY2(
            waitUntil([&]() { return !events.completed.isEmpty() || !events.errors.isEmpty(); }),
            "split UTF-8 stream did not finish");
        QVERIFY2(waitForNoReplies(&service), "split UTF-8 reply was not deleted");

        QVERIFY(firstReadyRead);
        QVERIFY(firstSegmentConsumed);
        QVERIFY(remainderReleased);
        QVERIFY2(events.errors.isEmpty(), qPrintable(events.errors.join(QLatin1Char('\n'))));
        QCOMPARE(events.content, QStringList({expected}));
        QCOMPARE(events.completed.size(), 1);
        QCOMPARE(completionContent(events.completed.first()), expected);
    }

    void testNestedWaitKeepsStreamEventOrder()
    {
        MockHttpServer server;
        QVERIFY(server.listen());

        const json firstChunk = {
            {"choices",
             json::array({{{"delta", {{"content", "one"}, {"reasoning_content", "one"}}}}})}};
        const json secondChunk = {
            {"choices",
             json::array({{{"delta", {{"content", "two"}, {"reasoning_content", "two"}}}}})}};
        const QByteArray firstLine = dataLine(firstChunk);
        MockResponse     stream
            = {QByteArrayLiteral("text/event-stream"),
               firstLine + dataLine(secondChunk) + QByteArrayLiteral("data: [DONE]\n\n")};
        stream.splitAt = firstLine.size();
        server.enqueue(stream);
        server.enqueue(jsonResponse(QStringLiteral("nested complete")));

        QLLMService service(nullptr, nullptr);
        service.setModel(endpointFor(server));

        QStringList eventOrder;
        bool        nestedStarted     = false;
        bool        remainderReleased = false;
        SyncResult  nestedResult;
        connect(
            &service,
            &QLLMService::streamChunk,
            this,
            [&](const QString &content) {
                eventOrder.append(QStringLiteral("content:") + content);
                if (content != QStringLiteral("one") || nestedStarted) {
                    return;
                }
                nestedStarted     = true;
                remainderReleased = server.releaseSplit();
                nestedResult      = sendSyncRequest(&service, true);
            },
            Qt::DirectConnection);
        connect(
            &service,
            &QLLMService::streamReasoningChunk,
            this,
            [&](const QString &reasoning) {
                eventOrder.append(QStringLiteral("reasoning:") + reasoning);
            },
            Qt::DirectConnection);

        StreamEvents events;
        recordStreamEvents(&service, &events);
        service.sendChatCompletionStream(json::array(), json::array(), 0.0);

        QVERIFY2(
            waitUntil([&]() { return !events.completed.isEmpty() || !events.errors.isEmpty(); }),
            "reentrant stream did not finish");
        QVERIFY2(waitForNoReplies(&service), "reentrant stream replies were not deleted");

        QVERIFY(nestedStarted);
        QVERIFY(remainderReleased);
        QVERIFY2(nestedResult.error.isEmpty(), qPrintable(nestedResult.error));
        QCOMPARE(nestedResult.content, QStringLiteral("nested complete"));
        QCOMPARE(
            eventOrder,
            QStringList(
                {QStringLiteral("reasoning:one"),
                 QStringLiteral("content:one"),
                 QStringLiteral("reasoning:two"),
                 QStringLiteral("content:two")}));
        QVERIFY2(events.errors.isEmpty(), qPrintable(events.errors.join(QLatin1Char('\n'))));
        QCOMPARE(events.completed.size(), 1);
        QCOMPARE(completionContent(events.completed.first()), QStringLiteral("onetwo"));
    }

    void testAssistantMessageValidation_data()
    {
        QTest::addColumn<QByteArray>("responseBody");
        QTest::addColumn<bool>("valid");
        QTest::addColumn<QString>("expectedError");

        const auto add = [](const char    *name,
                            const json    &response,
                            bool           valid,
                            const QString &error = QString()) {
            QTest::newRow(name) << encodedJson(response) << valid << error;
        };

        add("root-array", json::array(), false, QStringLiteral("Invalid response from LLM"));
        add("provider-string",
            {{"error", "service unavailable"}},
            false,
            QStringLiteral("service unavailable"));
        add("provider-object",
            {{"error", {{"message", "quota exhausted"}}}},
            false,
            QStringLiteral("quota exhausted"));
        add("provider-generic",
            {{"error", 7}},
            false,
            QStringLiteral("LLM provider returned an error"));
        add("choices-missing", json::object(), false, QStringLiteral("Invalid response from LLM"));
        add("choices-type",
            {{"choices", json::object()}},
            false,
            QStringLiteral("Invalid response from LLM"));
        add("choices-empty",
            {{"choices", json::array()}},
            false,
            QStringLiteral("Invalid response from LLM"));
        add("choice-type",
            {{"choices", json::array({7})}},
            false,
            QStringLiteral("Invalid response from LLM"));
        add("message-missing",
            {{"choices", json::array({json::object()})}},
            false,
            QStringLiteral("Invalid response from LLM"));
        add("message-type",
            {{"choices", json::array({{{"message", 7}}})}},
            false,
            QStringLiteral("Invalid response from LLM"));
        add("content-type",
            assistantResponse({{"content", 7}}),
            false,
            QStringLiteral("Invalid response from LLM"));
        add("content-missing",
            assistantResponse(json::object()),
            false,
            QStringLiteral("Invalid response from LLM"));
        add("content-null",
            assistantResponse({{"content", nullptr}}),
            false,
            QStringLiteral("Invalid response from LLM"));
        add("tool-calls-type",
            assistantResponse({{"content", nullptr}, {"tool_calls", json::object()}}),
            false,
            QStringLiteral("Invalid tool call from LLM"));
        add("tool-call-type",
            assistantResponse({{"content", nullptr}, {"tool_calls", json::array({7})}}),
            false,
            QStringLiteral("Invalid tool call from LLM"));

        json call  = assistantToolCall();
        call["id"] = "";
        add("tool-id-empty",
            assistantResponse({{"content", nullptr}, {"tool_calls", json::array({call})}}),
            false,
            QStringLiteral("Invalid tool call from LLM"));

        call       = assistantToolCall();
        call["id"] = 7;
        add("tool-id-type",
            assistantResponse({{"content", nullptr}, {"tool_calls", json::array({call})}}),
            false,
            QStringLiteral("Invalid tool call from LLM"));

        call         = assistantToolCall();
        call["type"] = "command";
        add("tool-type",
            assistantResponse({{"content", nullptr}, {"tool_calls", json::array({call})}}),
            false,
            QStringLiteral("Invalid tool call from LLM"));

        call             = assistantToolCall();
        call["function"] = 7;
        add("tool-function-type",
            assistantResponse({{"content", nullptr}, {"tool_calls", json::array({call})}}),
            false,
            QStringLiteral("Invalid tool call from LLM"));

        call                     = assistantToolCall();
        call["function"]["name"] = "";
        add("tool-name-empty",
            assistantResponse({{"content", nullptr}, {"tool_calls", json::array({call})}}),
            false,
            QStringLiteral("Invalid tool call from LLM"));

        call                          = assistantToolCall();
        call["function"]["arguments"] = json::object();
        add("tool-arguments-type",
            assistantResponse({{"content", nullptr}, {"tool_calls", json::array({call})}}),
            false,
            QStringLiteral("Invalid tool call from LLM"));

        const json duplicate = assistantToolCall(QStringLiteral("call_0"));
        add("tool-id-duplicate",
            assistantResponse(
                {{"content", nullptr}, {"tool_calls", json::array({duplicate, duplicate})}}),
            false,
            QStringLiteral("Invalid tool call from LLM"));

        add("content-valid", assistantResponse({{"content", "ready"}}), true);
        json validCall = assistantResponse(
            {{"content", nullptr}, {"tool_calls", json::array({assistantToolCall()})}});
        add("tool-call-valid", validCall, true);
        validCall["choices"][0]["finish_reason"] = nullptr;
        add("tool-call-null-finish", validCall, true);
    }

    void testAssistantMessageValidation()
    {
        QFETCH(QByteArray, responseBody);
        QFETCH(bool, valid);
        QFETCH(QString, expectedError);

        const json response = json::parse(responseBody.constBegin(), responseBody.constEnd());
        json       message;
        QString    error;

        QCOMPARE(QLLMService::extractAssistantMessage(response, &message, &error), valid);
        QCOMPARE(error, expectedError);
        if (valid) {
            QVERIFY(message == response.at("choices").front().at("message"));
        }
    }

    void testInvalidCompletedStreamFails_data()
    {
        QTest::addColumn<QByteArray>("toolCallsBody");

        json call  = toolCall(0, QStringLiteral("runtime_tool"));
        call["id"] = "";
        QTest::newRow("empty-id") << encodedJson(json::array({call}));

        call                     = toolCall(0, QStringLiteral("runtime_tool"));
        call["function"]["name"] = "";
        QTest::newRow("empty-name") << encodedJson(json::array({call}));

        call             = toolCall(0, QStringLiteral("first_tool"));
        json secondCall  = toolCall(1, QStringLiteral("second_tool"));
        secondCall["id"] = call["id"];
        QTest::newRow("duplicate-id") << encodedJson(json::array({call, secondCall}));
    }

    void testInvalidCompletedStreamFails()
    {
        QFETCH(QByteArray, toolCallsBody);

        MockHttpServer server;
        QVERIFY(server.listen());

        const json toolCalls = json::parse(toolCallsBody.constBegin(), toolCallsBody.constEnd());
        server.enqueue(deltaResponse({{"tool_calls", toolCalls}}));

        StreamEvents events;
        QLLMService  service(nullptr, nullptr);
        service.setModel(endpointFor(server));
        recordStreamEvents(&service, &events);

        service.sendChatCompletionStream(json::array(), json::array(), 0.0);
        QVERIFY2(
            waitUntil([&]() { return !events.errors.isEmpty() || !events.completed.isEmpty(); }),
            "invalid completed stream produced no terminal signal");
        QVERIFY2(waitForNoReplies(&service), "invalid stream reply was not deleted");

        QCOMPARE(events.errors, QStringList({QStringLiteral("Invalid tool call from LLM")}));
        QVERIFY(events.completed.isEmpty());
    }

    void testSyncToolCallWithNullContentSucceeds()
    {
        MockHttpServer server;
        QVERIFY(server.listen());

        json responseBody;
        responseBody["choices"] = json::array();
        responseBody["choices"].push_back(json::object());
        responseBody["choices"][0]["message"]["content"]    = nullptr;
        responseBody["choices"][0]["message"]["tool_calls"] = json::array(
            {toolCall(0, QStringLiteral("runtime_tool"))});
        server.enqueue(
            {QByteArrayLiteral("application/json"), QByteArray::fromStdString(responseBody.dump())});

        QLLMService service(nullptr, nullptr);
        service.setModel(endpointFor(server));

        const LLMResponse response = service.sendRequest(QStringLiteral("runtime prompt"));
        QVERIFY2(waitForNoReplies(&service), "null-content reply was not deleted");
        QVERIFY2(response.success, qPrintable(response.errorMessage));
        QVERIFY(response.jsonData["choices"][0]["message"]["content"].is_null());
        QVERIFY(response.content.contains(QStringLiteral("tool_calls")));
    }

    void testAsyncMissingManagerReportsFailure()
    {
        MockHttpServer server;
        QVERIFY(server.listen());

        QLLMService service(nullptr, nullptr);
        service.setModel(endpointFor(server));
        QNetworkAccessManager *manager = service.findChild<QNetworkAccessManager *>();
        QVERIFY(manager != nullptr);
        delete manager;

        int     callbackCount = 0;
        QString error;
        service.sendRequestAsync(QStringLiteral("runtime prompt"), [&](const LLMResponse &response) {
            callbackCount++;
            error = response.errorMessage;
        });

        QCOMPARE(callbackCount, 1);
        QCOMPARE(error, QStringLiteral("Network manager destroyed"));
    }

    void testAsyncEmptyCallbackIsSafe()
    {
        const std::function<void(LLMResponse &)> emptyCallback;
        QLLMService                              emptyService(nullptr, nullptr);
        emptyService.sendRequestAsync(QStringLiteral("runtime prompt"), emptyCallback);

        MockHttpServer server;
        QVERIFY(server.listen());
        server.enqueue(jsonResponse(QStringLiteral("ignored")));

        QLLMService service(nullptr, nullptr);
        service.setModel(endpointFor(server));
        service.sendRequestAsync(QStringLiteral("runtime prompt"), emptyCallback);
        QVERIFY(waitForNoReplies(&service));

        delete service.findChild<QNetworkAccessManager *>();
        service.sendRequestAsync(QStringLiteral("runtime prompt"), emptyCallback);
    }

    void testStreamMissingManagerReportsFailure()
    {
        MockHttpServer server;
        QVERIFY(server.listen());

        StreamEvents events;
        QLLMService  service(nullptr, nullptr);
        service.setModel(endpointFor(server));
        recordStreamEvents(&service, &events);

        QNetworkAccessManager *manager = service.findChild<QNetworkAccessManager *>();
        QVERIFY(manager != nullptr);
        delete manager;

        service.sendChatCompletionStream(json::array(), json::array(), 0.0);

        QCOMPARE(events.errors, QStringList({QStringLiteral("Network manager destroyed")}));
        QVERIFY(events.completed.isEmpty());
        QVERIFY(service.findChildren<QNetworkReply *>().isEmpty());
    }

    void testAsyncTerminalPathsCompleteOnce_data()
    {
        QTest::addColumn<QString>("terminalPath");
        QTest::newRow("reply-destroyed") << QStringLiteral("reply");
        QTest::newRow("manager-destroyed") << QStringLiteral("manager");
        QTest::newRow("timeout") << QStringLiteral("timeout");
        QTest::newRow("finished") << QStringLiteral("finished");
    }

    void testAsyncTerminalPathsCompleteOnce()
    {
        QFETCH(QString, terminalPath);

        MockHttpServer server;
        QVERIFY(server.listen());
        if (terminalPath == QStringLiteral("finished")) {
            server.enqueue(jsonResponse(QStringLiteral("async finished")));
        } else {
            server.enqueue(
                {QByteArrayLiteral("application/json"), QByteArrayLiteral("{}"), 0, true});
        }

        QLLMService    service(nullptr, nullptr);
        LLMModelConfig endpoint = endpointFor(server);
        endpoint.timeout        = terminalPath == QStringLiteral("timeout") ? 20 : 500;
        service.setModel(endpoint);

        QObject callbacks;
        bool    actionTaken = false;
        connect(
            &server,
            &MockHttpServer::responseSent,
            &callbacks,
            [&](int responseIndex) {
                if (responseIndex != 0 || actionTaken || terminalPath == QStringLiteral("timeout")
                    || terminalPath == QStringLiteral("finished")) {
                    return;
                }
                actionTaken = true;
                if (terminalPath == QStringLiteral("reply")) {
                    delete runningReply(&service);
                    return;
                }
                delete service.findChild<QNetworkAccessManager *>();
            },
            Qt::DirectConnection);

        int     callbackCount = 0;
        bool    success       = false;
        QString content;
        QString error;
        service.sendRequestAsync(QStringLiteral("runtime prompt"), [&](const LLMResponse &response) {
            callbackCount++;
            success = response.success;
            content = response.content;
            error   = response.errorMessage;
        });

        QVERIFY(waitUntil([&]() { return callbackCount == 1; }));
        QVERIFY(waitForNoReplies(&service));
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QCoreApplication::processEvents();
        QCOMPARE(callbackCount, 1);

        if (terminalPath == QStringLiteral("finished")) {
            QVERIFY(!actionTaken);
            QVERIFY(success);
            QCOMPARE(content, QStringLiteral("async finished"));
            QVERIFY(error.isEmpty());
        } else if (terminalPath == QStringLiteral("timeout")) {
            QVERIFY(!actionTaken);
            QVERIFY(!success);
            QCOMPARE(error, QStringLiteral("Request timeout"));
        } else if (terminalPath == QStringLiteral("manager")) {
            QVERIFY(actionTaken);
            QVERIFY(!success);
            QCOMPARE(error, QStringLiteral("Network reply destroyed"));
        } else {
            QVERIFY(actionTaken);
            QVERIFY(!success);
            QCOMPARE(error, QStringLiteral("Network reply destroyed"));
        }
    }

    void testAsyncCallbackCanDeleteService()
    {
        MockHttpServer server;
        QVERIFY(server.listen());
        server.enqueue(jsonResponse(QStringLiteral("async complete")));

        QPointer<QLLMService> service = new QLLMService(nullptr, nullptr);
        service->setModel(endpointFor(server));

        int     callbackCount = 0;
        bool    success       = false;
        QString content;
        service->sendRequestAsync(QStringLiteral("runtime prompt"), [&](const LLMResponse &response) {
            callbackCount++;
            success = response.success;
            content = response.content;
            delete service.data();
        });

        QVERIFY(waitUntil([&]() { return service.isNull(); }));
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QCoreApplication::processEvents();
        QCOMPARE(callbackCount, 1);
        QVERIFY(success);
        QCOMPARE(content, QStringLiteral("async complete"));
    }

    void testAsyncDestroyedCallbackCanDeleteService_data()
    {
        QTest::addColumn<bool>("deleteManager");
        QTest::newRow("reply") << false;
        QTest::newRow("manager") << true;
    }

    void testAsyncDestroyedCallbackCanDeleteService()
    {
        QFETCH(bool, deleteManager);

        MockHttpServer server;
        QVERIFY(server.listen());
        server.enqueue({QByteArrayLiteral("application/json"), QByteArrayLiteral("{}"), 0, true});

        QPointer<QLLMService> service = new QLLMService(nullptr, nullptr);
        service->setModel(endpointFor(server));

        QObject callbacks;
        bool    actionTaken = false;
        connect(
            &server,
            &MockHttpServer::responseSent,
            &callbacks,
            [&](int responseIndex) {
                if (responseIndex != 0 || actionTaken || service.isNull()) {
                    return;
                }
                actionTaken = true;
                if (deleteManager) {
                    delete service->findChild<QNetworkAccessManager *>();
                } else {
                    delete runningReply(service.data());
                }
            },
            Qt::DirectConnection);

        int     callbackCount = 0;
        QString error;
        service->sendRequestAsync(QStringLiteral("runtime prompt"), [&](const LLMResponse &response) {
            callbackCount++;
            error = response.errorMessage;
            delete service.data();
        });

        QVERIFY(waitUntil([&]() { return service.isNull(); }));
        QCoreApplication::processEvents();
        QVERIFY(actionTaken);
        QCOMPARE(callbackCount, 1);
        QCOMPARE(error, QStringLiteral("Network reply destroyed"));
    }

    void testStreamDestroyedErrorCanDeleteService_data()
    {
        QTest::addColumn<bool>("deleteManager");
        QTest::newRow("reply") << false;
        QTest::newRow("manager") << true;
    }

    void testStreamDestroyedErrorCanDeleteService()
    {
        QFETCH(bool, deleteManager);

        MockHttpServer server;
        QVERIFY(server.listen());
        server.enqueue(deltaResponse({{"content", "pending"}}, false, true, true));

        QPointer<QLLMService> service = new QLLMService(nullptr, nullptr);
        service->setModel(endpointFor(server));

        QObject callbacks;
        bool    actionTaken = false;
        connect(
            &server,
            &MockHttpServer::responseSent,
            &callbacks,
            [&](int responseIndex) {
                if (responseIndex != 0 || actionTaken || service.isNull()) {
                    return;
                }
                actionTaken = true;
                if (deleteManager) {
                    delete service->findChild<QNetworkAccessManager *>();
                } else {
                    delete runningReply(service.data());
                }
            },
            Qt::DirectConnection);

        int     errorCount = 0;
        QString error;
        connect(
            service.data(),
            &QLLMService::streamError,
            &callbacks,
            [&](const QString &message) {
                errorCount++;
                error = message;
                delete service.data();
            },
            Qt::DirectConnection);

        service->sendChatCompletionStream(json::array(), json::array(), 0.0);

        QVERIFY(waitUntil([&]() { return service.isNull(); }));
        QCoreApplication::processEvents();
        QVERIFY(actionTaken);
        QCOMPARE(errorCount, 1);
        QCOMPARE(error, QStringLiteral("[HTTP 0] Network reply destroyed"));
    }

    void testSyncDeletionQuitsNestedWait_data()
    {
        QTest::addColumn<bool>("chatCompletion");
        QTest::addColumn<QString>("deletedObject");

        for (const bool chatCompletion : {false, true}) {
            const QByteArray prefix = chatCompletion ? QByteArrayLiteral("chat-")
                                                     : QByteArrayLiteral("request-");
            QTest::newRow((prefix + "reply").constData())
                << chatCompletion << QStringLiteral("reply");
            QTest::newRow((prefix + "manager").constData())
                << chatCompletion << QStringLiteral("manager");
            QTest::newRow((prefix + "service").constData())
                << chatCompletion << QStringLiteral("service");
        }
    }

    void testSyncDeletionQuitsNestedWait()
    {
        QFETCH(bool, chatCompletion);
        QFETCH(QString, deletedObject);

        MockHttpServer server;
        QVERIFY(server.listen());
        server.enqueue({QByteArrayLiteral("application/json"), QByteArrayLiteral("{"), 0, true});

        QPointer<QLLMService> service  = new QLLMService(nullptr, nullptr);
        LLMModelConfig        endpoint = endpointFor(server);
        endpoint.timeout               = 3000;
        service->setModel(endpoint);

        QObject                         callbacks;
        QPointer<QNetworkReply>         observedReply;
        QPointer<QNetworkAccessManager> observedManager;
        bool                            actionTaken    = false;
        bool                            delayedMarker  = false;
        int                             destroyedCount = 0;
        int                             finishedCount  = 0;
        connect(
            &server,
            &MockHttpServer::responseSent,
            &callbacks,
            [&](int responseIndex) {
                if (responseIndex != 0 || actionTaken || service.isNull()) {
                    return;
                }
                observedReply = runningReply(service.data());
                if (observedReply.isNull()) {
                    return;
                }
                actionTaken = true;
                connect(
                    observedReply.data(),
                    &QNetworkReply::finished,
                    &callbacks,
                    [&]() { finishedCount++; },
                    Qt::DirectConnection);
                connect(
                    observedReply.data(),
                    &QObject::destroyed,
                    &callbacks,
                    [&]() { destroyedCount++; },
                    Qt::DirectConnection);
                QTimer::singleShot(0, &callbacks, [&]() { delayedMarker = true; });

                if (deletedObject == QStringLiteral("reply")) {
                    delete observedReply.data();
                } else if (deletedObject == QStringLiteral("manager")) {
                    observedManager = service->findChild<QNetworkAccessManager *>();
                    delete observedManager.data();
                } else {
                    delete service.data();
                }
            },
            Qt::DirectConnection);

        const SyncResult result = sendSyncRequest(service.data(), chatCompletion);

        QVERIFY(actionTaken);
        QVERIFY2(!delayedMarker, "nested wait did not quit on object destruction");
        QVERIFY(observedReply.isNull());
        QCOMPARE(destroyedCount, 1);
        QCOMPARE(finishedCount, 0);
        if (deletedObject == QStringLiteral("service")) {
            QVERIFY(service.isNull());
            QCOMPARE(result.error, QStringLiteral("LLM service destroyed"));
            return;
        }

        QVERIFY(!service.isNull());
        QVERIFY2(waitForNoReplies(service.data()), "destroyed sync reply remained in the tree");
        if (deletedObject == QStringLiteral("manager")) {
            QVERIFY(observedManager.isNull());
            QCOMPARE(result.error, QStringLiteral("Network manager destroyed"));
        } else {
            QVERIFY(service->findChild<QNetworkAccessManager *>() != nullptr);
            QCOMPARE(result.error, QStringLiteral("Network reply destroyed"));
        }
        delete service.data();
    }

    void testRandomFallbackTriesEachEndpoint_data()
    {
        QTest::addColumn<bool>("chatCompletion");
        QTest::newRow("request") << false;
        QTest::newRow("chat") << true;
    }

    void testSyncCancellationIsRequestScoped()
    {
        QSocTestCapture capture;
        MockHttpServer  primary;
        QVERIFY(primary.listen());

        QLLMService service(nullptr, nullptr);
        service.setModel(endpointFor(primary));

        std::stop_source stopped;
        stopped.request_stop();
        const json preStopped
            = service.sendChatCompletion(json::array(), json::array(), 0.0, stopped.get_token());
        QCOMPARE(
            QString::fromStdString(preStopped.value("error", std::string())),
            QStringLiteral("Request cancelled"));
        QCOMPARE(primary.requestCount(), 0);

        MockResponse held = jsonResponse(QStringLiteral("cancelled response"));
        held.splitAt      = held.body.size() / 2;
        primary.enqueue(held);

        std::stop_source active;
        const auto       connection = connect(
            &primary,
            &MockHttpServer::responseSent,
            this,
            [&](int) { active.request_stop(); },
            Qt::DirectConnection);
        const json cancelled
            = service.sendChatCompletion(json::array(), json::array(), 0.0, active.get_token());
        disconnect(connection);

        QCOMPARE(
            QString::fromStdString(cancelled.value("error", std::string())),
            QStringLiteral("Request cancelled"));
        QCOMPARE(primary.requestCount(), 1);
        QVERIFY(runningReply(&service) != nullptr);
        QVERIFY2(primary.releaseSplit(), "cancelled transport was closed instead of drained");
        QVERIFY2(waitForNoReplies(&service), "cancelled reply was not deleted after drain");

        primary.enqueue(jsonResponse(QStringLiteral("fresh response")));
        std::stop_source fresh;
        const json       response
            = service.sendChatCompletion(json::array(), json::array(), 0.0, fresh.get_token());
        QCOMPARE(completionContent(response), QStringLiteral("fresh response"));
        QCOMPARE(primary.requestCount(), 2);
        QVERIFY2(waitForNoReplies(&service), "fresh reply was not deleted");
        QVERIFY2(
            !capture.text().contains(QStringLiteral("device not open")), qPrintable(capture.text()));
    }

    void testDoneCompletesBeforeEofAndAllowsSyncRequest()
    {
        QSocTestCapture capture;
        MockHttpServer  server;
        QVERIFY(server.listen());
        MockResponse     stream = streamResponse(QStringLiteral("stream complete"), true);
        const QByteArray tail   = QByteArrayLiteral(": transport remains open\n\n");
        stream.body += tail;
        stream.splitAt = stream.body.size() - tail.size();
        server.enqueue(stream);
        server.enqueue(jsonResponse(QStringLiteral("recap complete")));

        {
            QLLMService service(nullptr, nullptr);
            service.setModel(endpointFor(server));

            int        completionCount = 0;
            QString    streamContent;
            json       streamResult;
            bool       completedBeforeEof    = false;
            bool       transportStillRunning = false;
            bool       tailReleased          = false;
            SyncResult recapResult;
            connect(
                &service,
                &QLLMService::streamComplete,
                this,
                [&](const json &response) {
                    completionCount++;
                    streamResult  = response;
                    streamContent = QString::fromStdString(
                        response["choices"][0]["message"]["content"].get<std::string>());
                    completedBeforeEof    = !server.eofSent(0);
                    transportStillRunning = runningReply(&service) != nullptr;
                    recapResult           = sendSyncRequest(&service, true);
                    tailReleased          = server.releaseSplit();
                },
                Qt::DirectConnection);

            service.sendChatCompletionStream(json::array(), json::array(), 0.0);
            QVERIFY2(waitUntil([&]() { return completionCount == 1; }), "stream did not complete");
            QCOMPARE(streamContent, QStringLiteral("stream complete"));
            QCOMPARE(
                QString::fromStdString(
                    streamResult["choices"][0]["finish_reason"].get<std::string>()),
                QStringLiteral("stop"));
            QCOMPARE(streamResult["usage"]["total_tokens"].get<int>(), 15);
            QVERIFY(completedBeforeEof);
            QVERIFY(transportStillRunning);
            QVERIFY2(recapResult.error.isEmpty(), qPrintable(recapResult.error));
            QCOMPARE(recapResult.content, QStringLiteral("recap complete"));
            QVERIFY2(tailReleased, "stream transport closed before recap returned");
            QVERIFY(server.eofSent(0));
            QVERIFY2(
                waitUntil([&]() { return service.findChildren<QNetworkReply *>().isEmpty(); }, 1000),
                "retired network replies were not deleted");
            QCOMPARE(completionCount, 1);
        }

        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        QVERIFY2(
            !capture.text().contains(QStringLiteral("device not open")), qPrintable(capture.text()));
    }

    void testDoneRetirementKeepsRequestsOffHttp2()
    {
        QSocTestCapture capture;
        MockHttpServer  server;
        QVERIFY(server.listen());
        MockResponse stream = streamResponse(QStringLiteral("stream complete"), true);
        stream.holdOpen     = true;
        server.enqueue(stream);
        server.enqueue(jsonResponse(QStringLiteral("recap complete")));

        {
            QLLMService    service(nullptr, nullptr);
            LLMModelConfig endpoint = endpointFor(server);
            endpoint.timeout        = 2000;
            service.setModel(endpoint);

            QPointer<QNetworkReply> retiredReply;
            SyncResult              recapResult;
            int                     completionCount    = 0;
            int                     errorCount         = 0;
            bool                    retiredWasRunning  = false;
            bool                    streamHttp2Allowed = true;
            bool                    recapHttp2Allowed  = true;
            bool                    recapReplyObserved = false;
            QNetworkAccessManager  *manager = service.findChild<QNetworkAccessManager *>();
            QVERIFY(manager != nullptr);
            connect(manager, &QNetworkAccessManager::finished, this, [&](QNetworkReply *reply) {
                if (reply == retiredReply) {
                    return;
                }
                recapReplyObserved = true;
                recapHttp2Allowed  = reply->request()
                                         .attribute(QNetworkRequest::Http2AllowedAttribute, true)
                                         .toBool();
            });
            connect(
                &service,
                &QLLMService::streamComplete,
                this,
                [&](const json &) {
                    completionCount++;
                    retiredReply = runningReply(&service);
                    if (!retiredReply.isNull()) {
                        retiredWasRunning = retiredReply->isRunning();
                        streamHttp2Allowed
                            = retiredReply->request()
                                  .attribute(QNetworkRequest::Http2AllowedAttribute, true)
                                  .toBool();
                    }
                    recapResult = sendSyncRequest(&service, true);
                },
                Qt::DirectConnection);
            connect(&service, &QLLMService::streamError, this, [&](const QString &) {
                errorCount++;
            });

            service.sendChatCompletionStream(json::array(), json::array(), 0.0);
            QVERIFY2(
                waitUntil([&]() { return completionCount == 1 || errorCount > 0; }, 8000),
                "stream did not settle");
            QCOMPARE(errorCount, 0);
            QVERIFY(retiredWasRunning);
            QVERIFY(!streamHttp2Allowed);
            QVERIFY(recapReplyObserved);
            QVERIFY(!recapHttp2Allowed);
            QVERIFY2(recapResult.error.isEmpty(), qPrintable(recapResult.error));
            QCOMPARE(recapResult.content, QStringLiteral("recap complete"));
            QCOMPARE(server.requestCount(), 2);
            QVERIFY2(
                waitUntil([&]() { return retiredReply.isNull(); }, 4000),
                "retired stream reply was not deleted");
            QCOMPARE(completionCount, 1);
        }

        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        QVERIFY2(
            !capture.text().contains(QStringLiteral("device not open")), qPrintable(capture.text()));
    }

    void testCompletionNestedLoopIsSafe()
    {
        QSocTestCapture capture;
        MockHttpServer  server;
        QVERIFY(server.listen());
        server.enqueue(contentOnlyDoneResponse(QStringLiteral("complete")));

        {
            QLLMService service(nullptr, nullptr);
            service.setModel(endpointFor(server));

            int     completionCount = 0;
            int     errorCount      = 0;
            QString content;
            connect(
                &service,
                &QLLMService::streamComplete,
                this,
                [&](const json &response) {
                    completionCount++;
                    content = completionContent(response);
                    QEventLoop loop;
                    QTimer::singleShot(100, &loop, &QEventLoop::quit);
                    loop.exec();
                },
                Qt::DirectConnection);
            connect(&service, &QLLMService::streamError, this, [&](const QString &) {
                errorCount++;
            });

            service.sendChatCompletionStream(json::array(), json::array(), 0.0);
            QVERIFY2(waitUntil([&]() { return completionCount == 1; }), "stream did not complete");
            QCOMPARE(content, QStringLiteral("complete"));
            QCOMPARE(errorCount, 0);
            QVERIFY2(waitForNoReplies(&service), "retired network reply was not deleted");
        }

        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        QVERIFY2(
            !capture.text().contains(QStringLiteral("device not open")), qPrintable(capture.text()));
    }

    void testAbortNestedLoopIsSafe()
    {
        MockHttpServer server;
        QVERIFY(server.listen());
        server.enqueue(deltaResponse({{"content", "pending"}}, false, true, true));

        QLLMService service(nullptr, nullptr);
        service.setModel(endpointFor(server));

        int completionCount = 0;
        int errorCount      = 0;
        connect(&service, &QLLMService::streamComplete, this, [&](const json &) {
            completionCount++;
        });
        connect(
            &service,
            &QLLMService::streamError,
            this,
            [&](const QString &error) {
                QCOMPARE(error, QStringLiteral("Aborted by user"));
                errorCount++;
                QEventLoop loop;
                QTimer::singleShot(20, &loop, &QEventLoop::quit);
                loop.exec();
            },
            Qt::DirectConnection);

        service.sendChatCompletionStream(json::array(), json::array(), 0.0);
        QVERIFY2(waitUntil([&]() { return runningReply(&service) != nullptr; }), "no active reply");
        service.abortStream();

        QCOMPARE(errorCount, 1);
        QCOMPARE(completionCount, 0);
        QVERIFY2(waitForNoReplies(&service), "aborted network reply was not deleted");
    }

    void testFailureNestedLoopIsSafe_data()
    {
        QTest::addColumn<bool>("timeout");
        QTest::addColumn<QString>("expectedError");
        QTest::newRow("provider") << false << QStringLiteral("provider failed");
        QTest::newRow("timeout") << true << QStringLiteral("Request timeout");
    }

    void testFailureNestedLoopIsSafe()
    {
        QFETCH(bool, timeout);
        QFETCH(QString, expectedError);

        MockHttpServer server;
        QVERIFY(server.listen());
        if (timeout) {
            server.enqueue(deltaResponse({{"content", "pending"}}, false, true, true));
        } else {
            server.enqueue(
                {QByteArrayLiteral("text/event-stream"),
                 dataLine({{"error", expectedError.toStdString()}})});
        }

        QLLMService    service(nullptr, nullptr);
        LLMModelConfig endpoint = endpointFor(server);
        endpoint.timeout        = timeout ? 20 : 3000;
        service.setModel(endpoint);

        int     completionCount = 0;
        int     errorCount      = 0;
        QString actualError;
        connect(&service, &QLLMService::streamComplete, this, [&](const json &) {
            completionCount++;
        });
        connect(
            &service,
            &QLLMService::streamError,
            this,
            [&](const QString &error) {
                errorCount++;
                actualError = error;
                QEventLoop loop;
                QTimer::singleShot(20, &loop, &QEventLoop::quit);
                loop.exec();
            },
            Qt::DirectConnection);

        service.sendChatCompletionStream(json::array(), json::array(), 0.0);
        QVERIFY2(waitUntil([&]() { return errorCount == 1; }), "stream did not fail");

        QCOMPARE(actualError, expectedError);
        QCOMPARE(errorCount, 1);
        QCOMPARE(completionCount, 0);
        QVERIFY2(waitForNoReplies(&service), "failed network reply was not deleted");
    }

    void testEofCompletionCanStartNextStreamDirectly()
    {
        MockHttpServer server;
        QVERIFY(server.listen());
        server.enqueue(streamResponse(QStringLiteral("first"), false));
        server.enqueue(streamResponse(QStringLiteral("second"), true, 1000));

        QLLMService service(nullptr, nullptr);
        service.setModel(endpointFor(server));

        QStringList completedContents;
        QStringList errors;
        connect(&service, &QLLMService::streamError, this, [&](const QString &error) {
            errors.append(error);
        });
        connect(
            &service,
            &QLLMService::streamComplete,
            this,
            [&](const json &response) {
                completedContents.append(
                    QString::fromStdString(
                        response["choices"][0]["message"]["content"].get<std::string>()));
                if (completedContents.size() == 1) {
                    service.sendChatCompletionStream(json::array(), json::array(), 0.0);
                }
            },
            Qt::DirectConnection);

        service.sendChatCompletionStream(json::array(), json::array(), 0.0);
        QVERIFY2(
            waitUntil([&]() { return completedContents.size() == 2 || !errors.isEmpty(); }),
            "second stream did not complete after direct re-entry");
        QVERIFY2(errors.isEmpty(), qPrintable(errors.join(QLatin1Char('\n'))));
        QCOMPARE(completedContents, QStringList({QStringLiteral("first"), QStringLiteral("second")}));
    }
};

} // namespace

QSOC_TEST_MAIN(Test)
#include "test_qllmserviceclone.moc"
