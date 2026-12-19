// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

/**
 * @file test_qsocagentdaemon.cpp
 * @brief Tests for the qsoc-agentd wire protocol.
 * @details Spawns the real daemon binary on a private socket and drives it
 *          like a frontend would: greeting, open, status, command, events,
 *          shutdown.
 */

#include "agent/protocol/qsocagentruntimeevent.h"
#include "common/qsoclocalendpoint.h"
#include "common/qsoclocalpeer.h"
#include "qsoc_resource_process_test.h"
#include "qsoc_test.h"

#include <nlohmann/json.hpp>

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QProcess>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QtTest>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

#ifdef Q_OS_LINUX
#include <pwd.h>
#include <unistd.h>
#endif

using json = nlohmann::json;

namespace {

constexpr int kHeaderBytes = 8;

QByteArray frame(const QJsonObject &object)
{
    const QByteArray payload = QJsonDocument(object).toJson(QJsonDocument::Compact);
    return QByteArray::number(payload.size(), 16).rightJustified(kHeaderBytes, '0') + payload;
}

class DaemonClient
{
public:
    explicit DaemonClient(const QString &socketPath)
        : m_socketPath(socketPath)
    {
        m_socket.connectToServer(QSocLocalEndpoint::resolve(socketPath));
        if (!m_socket.waitForConnected(5000)) {
            m_error = m_socket.errorString();
        }
    }

    ~DaemonClient() { m_socket.disconnectFromServer(); }

    [[nodiscard]] bool                connected() const { return m_error.isEmpty(); }
    [[nodiscard]] const QLocalSocket &socket() const { return m_socket; }
    [[nodiscard]] QString             error() const { return m_error; }

    void send(const QJsonObject &object)
    {
        m_socket.write(frame(object));
        m_socket.flush();
    }

    QJsonObject receive(int timeoutMs = 10000)
    {
        if (!m_error.isEmpty()) {
            return {};
        }
        QByteArray buffer;
        buffer.swap(m_buffer);
        while (buffer.size() < kHeaderBytes) {
            if (!m_socket.waitForReadyRead(timeoutMs)) {
                m_error = m_socket.errorString();
                return {};
            }
            buffer += m_socket.readAll();
        }
        const int length = buffer.left(kHeaderBytes).toInt(nullptr, 16);
        while (buffer.size() < kHeaderBytes + length) {
            if (!m_socket.waitForReadyRead(timeoutMs)) {
                m_error = m_socket.errorString();
                return {};
            }
            buffer += m_socket.readAll();
        }
        const QByteArray payload = buffer.mid(kHeaderBytes, length);
        m_buffer                 = buffer.mid(kHeaderBytes + length);
        const QJsonDocument doc  = QJsonDocument::fromJson(payload);
        if (!doc.isObject()) {
            m_error = QStringLiteral("malformed frame");
            return {};
        }
        return doc.object();
    }

    QJsonObject receiveWithEvents(int timeoutMs = 10000)
    {
        if (!m_error.isEmpty()) {
            return {};
        }
        QDeadlineTimer deadline(timeoutMs);
        while (m_buffer.size() < kHeaderBytes) {
            m_buffer.append(m_socket.readAll());
            if (m_buffer.size() >= kHeaderBytes) {
                break;
            }
            if (deadline.hasExpired()) {
                m_error = QStringLiteral("timed out waiting for header");
                return {};
            }
            QTest::qWait(10);
        }
        const int length = m_buffer.left(kHeaderBytes).toInt(nullptr, 16);
        while (m_buffer.size() < kHeaderBytes + length) {
            m_buffer.append(m_socket.readAll());
            if (m_buffer.size() >= kHeaderBytes + length) {
                break;
            }
            if (deadline.hasExpired()) {
                m_error = QStringLiteral("timed out waiting for payload");
                return {};
            }
            QTest::qWait(10);
        }
        const QByteArray payload = m_buffer.mid(kHeaderBytes, length);
        m_buffer                 = m_buffer.mid(kHeaderBytes + length);
        const QJsonDocument doc  = QJsonDocument::fromJson(payload);
        if (!doc.isObject()) {
            m_error = QStringLiteral("malformed frame");
            return {};
        }
        return doc.object();
    }

    /** Receive frames until one carries a reply for @p id. */
    QJsonObject waitForReply(qint64 id, int timeoutMs = 10000)
    {
        for (int round = 0; round < 200; ++round) {
            const QJsonObject frameObject = receive(timeoutMs);
            if (frameObject.isEmpty()) {
                return {};
            }
            if (frameObject.contains(QStringLiteral("id"))) {
                if (static_cast<qint64>(frameObject.value(QStringLiteral("id")).toDouble()) == id) {
                    return frameObject;
                }
            }
        }
        m_error = QStringLiteral("reply never arrived");
        return {};
    }

    /** Receive one event frame. */
    QJsonObject receiveEvent(int timeoutMs = 10000)
    {
        for (int round = 0; round < 200; ++round) {
            const QJsonObject frameObject = receive(timeoutMs);
            if (frameObject.isEmpty()) {
                return {};
            }
            if (frameObject.contains(QStringLiteral("event"))) {
                return frameObject.value(QStringLiteral("event")).toObject();
            }
        }
        return {};
    }

private:
    QString      m_socketPath;
    QLocalSocket m_socket;
    QByteArray   m_buffer;
    QString      m_error;
};

} // namespace

class TestQSocAgentDaemon : public QObject
{
    Q_OBJECT

private slots:

    void initTestCase()
    {
        m_daemonPath = QStringLiteral(QSOC_AGENTD_PATH);
        QVERIFY2(QFile::exists(m_daemonPath), "qsoc-agentd was not built");
    }

#ifdef Q_OS_LINUX
    void defaultEndpointUsesPrivateRuntime_data()
    {
        QTest::addColumn<QString>("runtimeState");
        QTest::addColumn<bool>("explicitEndpoint");
        QTest::newRow("valid-runtime") << QStringLiteral("valid") << false;
        QTest::newRow("missing-runtime") << QStringLiteral("missing") << false;
        QTest::newRow("invalid-runtime-and-fallback") << QStringLiteral("invalid") << false;
        QTest::newRow("explicit-endpoint") << QStringLiteral("invalid") << true;
    }

    void defaultEndpointUsesPrivateRuntime()
    {
        QFETCH(QString, runtimeState);
        QFETCH(bool, explicitEndpoint);
        QTemporaryDir fixture;
        QVERIFY(fixture.isValid());
        const auto *user = ::getpwuid(::geteuid());
        QVERIFY(user != nullptr);
        const QString qtFallback = fixture.filePath(
            QStringLiteral("runtime-") + QString::fromLocal8Bit(user->pw_name));
        QProcessEnvironment env = isolatedEnvironment(fixture.path());
        env.insert(QStringLiteral("TMPDIR"), fixture.path());
        QString socketPath = fixture.filePath(QStringLiteral("qsoc/agentd.sock"));
        if (runtimeState == QStringLiteral("missing")) {
            env.remove(QStringLiteral("XDG_RUNTIME_DIR"));
            env.remove(QStringLiteral("QT_FATAL_WARNINGS"));
            socketPath = QDir(qtFallback).filePath(QStringLiteral("qsoc/agentd.sock"));
        } else if (runtimeState == QStringLiteral("invalid")) {
            QFile invalidRuntime(fixture.filePath(QStringLiteral("invalid-runtime")));
            QFile invalidFallback(qtFallback);
            QVERIFY(invalidRuntime.open(QIODevice::WriteOnly));
            QVERIFY(invalidFallback.open(QIODevice::WriteOnly));
            env.insert(QStringLiteral("XDG_RUNTIME_DIR"), invalidRuntime.fileName());
            env.remove(QStringLiteral("QT_FATAL_WARNINGS"));
            socketPath = fixture.filePath(
                QStringLiteral("qsoc-%1/agentd.sock").arg(static_cast<qulonglong>(::geteuid())));
        }
        QStringList arguments;
        if (explicitEndpoint) {
            socketPath = fixture.filePath(QStringLiteral("explicit.sock"));
            arguments << QStringLiteral("--socket") << socketPath;
        }
        QProcess daemon;
        daemon.setProcessEnvironment(env);
        daemon.setWorkingDirectory(fixture.path());
        daemon.start(m_daemonPath, arguments);
        QVERIFY(daemon.waitForStarted(5000));
        const bool       listening     = waitForSocket(socketPath, 5000);
        const QByteArray startupErrors = daemon.readAllStandardError();
        QVERIFY2(listening, startupErrors.constData());
        DaemonClient client(socketPath);
        QVERIFY(client.connected());
        QCOMPARE(client.receive().value("protocol").toInt(), 1);
        client.send({{"id", 1}, {"method", "shutdown"}});
        QVERIFY(client.waitForReply(1).value("result").toObject().value("bye").toBool());
        QVERIFY(daemon.waitForFinished(5000));
        QCOMPARE(daemon.exitStatus(), QProcess::NormalExit);
        QCOMPARE(daemon.exitCode(), 0);
        QVERIFY(daemon.readAllStandardOutput().contains(
            QSocLocalEndpoint::resolve(socketPath).toLocal8Bit()));
        const QByteArray errors = startupErrors + daemon.readAllStandardError();
        if (runtimeState == QStringLiteral("valid") || explicitEndpoint) {
            QVERIFY2(errors.isEmpty(), errors.constData());
        } else {
            QVERIFY(errors.contains("QStandardPaths:"));
            for (const QByteArray &line : errors.split('\n')) {
                QVERIFY2(line.isEmpty() || line.startsWith("QStandardPaths:"), errors.constData());
            }
        }
    }
#endif

    void resourcesDoNotStartASession_data()
    {
        QTest::addColumn<bool>("customPolicy");
        QTest::newRow("default-policy") << false;
        QTest::newRow("owner-policy") << true;
    }

    void resourcesDoNotStartASession()
    {
        QFETCH(bool, customPolicy);
        QTemporaryDir fixture;
        QVERIFY(fixture.isValid());
        const auto socketPath = fixture.filePath("resources.sock");
        QProcess   daemon;
        daemon.setProcessEnvironment(isolatedEnvironment(fixture.path()));
        daemon.setWorkingDirectory(fixture.path());
        QStringList arguments{"--socket", socketPath};
        if (customPolicy)
            arguments << "--smt-memory-reserve-mib" << "256" << "--smt-memory-strict";
        daemon.start(m_daemonPath, arguments);
        QVERIFY(daemon.waitForStarted(5000));
        QVERIFY(waitForSocket(socketPath, 5000));
        DaemonClient client(socketPath);
        QVERIFY(client.connected());
        const auto greeting = client.receive();
        QVERIFY(greeting.value("capabilities").toArray().contains("resources"));
        client.send(
            {{"id", 1},
             {"method", "resources"},
             {"params", QJsonObject{{"paths", QJsonArray{"relative"}}}}});
        QVERIFY(client.waitForReply(1).contains("error"));
        client.send({{"id", 2}, {"method", "resources"}, {"params", QJsonArray{}}});
        QVERIFY(client.waitForReply(2).contains("error"));
        client.send(
            {{"id", 3},
             {"method", "resources"},
             {"params", QJsonObject{{"paths", QJsonArray{fixture.path()}}}}});
        const auto result = client.waitForReply(3).value("result").toObject();
        QCOMPARE(result.value("scope").toString(), QStringLiteral("local_daemon"));
        QVERIFY(!result.value("system").toObject().isEmpty());
        const auto smt = result.value("smt").toObject();
        QCOMPARE(
            smt.value("host_reserve_bytes").toInteger(),
            qint64(customPolicy ? 256 : 512) * 1024 * 1024);
        QCOMPARE(smt.value("strict_sampling").toBool(), customPolicy);
        const auto processes    = result.value("processes").toArray();
        const auto processError = QSocTest::resourceProcessError(
            processes, daemon.processId(), m_daemonPath, m_daemonPath);
        QVERIFY2(processError.isEmpty(), qPrintable(processError));
        const auto storage = result.value("storage").toArray();
        QCOMPARE(storage.size(), 1);
        QVERIFY(storage.first().toObject().value("valid").toBool());
        client.send({{"id", 4}, {"method", "shutdown"}});
        QVERIFY(client.waitForReply(4).value("result").toObject().value("bye").toBool());
        QVERIFY(daemon.waitForFinished(5000));
        QCOMPARE(daemon.exitCode(), 0);
        const auto errors = daemon.readAllStandardError();
        QVERIFY2(errors.isEmpty(), errors.constData());
    }

    void greetingCarriesDaemonIdentity()
    {
        QTemporaryDir fixture(QDir::tempPath() + QStringLiteral("/agentd_greet_XXXXXX"));
        QVERIFY(fixture.isValid());
        const QString socketPath = QDir(fixture.path()).filePath(QStringLiteral("d.sock"));

        QProcess daemon;
        daemon.setProcessEnvironment(isolatedEnvironment(fixture.path()));
        daemon.start(m_daemonPath, {QStringLiteral("-s"), socketPath});
        QVERIFY2(daemon.waitForStarted(5000), qPrintable(daemon.errorString()));
        QVERIFY2(waitForSocket(socketPath, 5000), "daemon socket never appeared");

        DaemonClient client(socketPath);
        QVERIFY2(client.connected(), qPrintable(client.error()));
        const QJsonObject greeting = client.receive();
        QVERIFY(!greeting.isEmpty());
        QCOMPARE(greeting.value(QStringLiteral("daemon")).toString(), QStringLiteral("qsoc-agentd"));
        QVERIFY(!greeting.value(QStringLiteral("version")).toString().isEmpty());
        QVERIFY(greeting.value(QStringLiteral("pid")).toDouble() > 0);
        QVERIFY(greeting.value(QStringLiteral("capabilities")).toArray().contains("agents"));
        QVERIFY(QSocLocalPeer::sameUser(client.socket()));
        const qint64 servedBy = QSocLocalPeer::processId(client.socket());
        QVERIFY(servedBy == -1 || servedBy == daemon.processId());

        client.send({{"id", 1}, {"method", QStringLiteral("shutdown")}});
        const QJsonObject bye = client.waitForReply(1);
        QVERIFY(
            bye.value(QStringLiteral("result")).toObject().value(QStringLiteral("bye")).toBool());
        QVERIFY(daemon.waitForFinished(5000));
    }

    void peersReportBothEndsAndRejectDisconnectedSockets()
    {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        QLocalServer server;
        server.setSocketOptions(QLocalServer::UserAccessOption);
        QVERIFY(server.listen(QSocLocalEndpoint::resolve(directory.filePath("peer.sock"))));
        QLocalSocket client;
        QVERIFY(!QSocLocalPeer::sameUser(client));
        QCOMPARE(QSocLocalPeer::processId(client), qint64(-1));
        client.connectToServer(server.fullServerName());
        QVERIFY(client.waitForConnected(5000));
        QTRY_VERIFY(server.hasPendingConnections());
        std::unique_ptr<QLocalSocket> accepted(server.nextPendingConnection());
        QVERIFY(QSocLocalPeer::sameUser(client));
        QVERIFY(QSocLocalPeer::sameUser(*accepted));
        QCOMPARE(QSocLocalPeer::processId(client), QCoreApplication::applicationPid());
        QCOMPARE(QSocLocalPeer::processId(*accepted), QCoreApplication::applicationPid());
    }

    void rejectsSharedSocketDirectories()
    {
#ifdef Q_OS_UNIX
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        QVERIFY(
            QFile::setPermissions(
                directory.path(),
                QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner | QFile::ReadOther
                    | QFile::ExeOther));
        QString error;
        QVERIFY(!QSocLocalEndpoint::prepareDirectory(directory.filePath("agent.sock"), &error));
        QVERIFY(error.contains("private"));
#endif
    }

    void longEndpointUsesTheSamePrivateAddressOnBothSides()
    {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const QString requested = directory.filePath(QString(160, QLatin1Char('x')) + "/agent.sock");
        const QString resolved = QSocLocalEndpoint::resolve(requested);
#ifdef Q_OS_UNIX
        QVERIFY(QFile::encodeName(resolved).size() < 104);
        QVERIFY(resolved != requested);
#endif
        QProcess daemon;
        daemon.setProcessEnvironment(isolatedEnvironment(directory.path()));
        daemon.start(m_daemonPath, {"--socket", requested});
        QVERIFY(daemon.waitForStarted(5000));
        QVERIFY(waitForSocket(requested, 5000));
        DaemonClient client(requested);
        QVERIFY(client.connected());
        QCOMPARE(client.receive().value("protocol").toInt(), 1);
        client.send({{"id", 1}, {"method", "shutdown"}});
        QVERIFY(!client.waitForReply(1).isEmpty());
        QVERIFY(daemon.waitForFinished(5000));
    }

    void modelEffortMetadataAndValidationOverTheSocket()
    {
        QTemporaryDir fixture(QDir::tempPath() + QStringLiteral("/test_qsoc_effort_rpc_XXXXXX"));
        QVERIFY(fixture.isValid());
        QFile file(fixture.filePath(QStringLiteral(".qsoc.yml")));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(
            "llm:\n"
            "  model: strict\n"
            "  models:\n"
            "    strict:\n"
            "      name: Test Model\n"
            "      url: http://127.0.0.1:9/v1/messages\n"
            "      effort: high\n"
            "      effort_levels: [high, max]\n");
        file.close();
        const QString socketPath = fixture.filePath(QStringLiteral("agent.sock"));
        QProcess      daemon;
        daemon.setProcessEnvironment(isolatedEnvironment(fixture.path()));
        daemon.setWorkingDirectory(fixture.path());
        daemon.start(m_daemonPath, {"--socket", socketPath});
        QVERIFY(daemon.waitForStarted(5000));
        QVERIFY(waitForSocket(socketPath, 5000));
        DaemonClient client(socketPath);
        QVERIFY(client.connected());
        QVERIFY(!client.receive().isEmpty());
        client.send(
            {{"id", 1},
             {"method", "open"},
             {"params", QJsonObject{{"project_directory", fixture.path()}}}});
        const auto opened = client.waitForReply(1).value("result").toObject();
        QVERIFY(opened.value("ok").toBool());
        const auto snapshot = opened.value("snapshot").toObject();
        QCOMPARE(snapshot.value("model").toString(), QStringLiteral("strict"));
        QCOMPARE(snapshot.value("model_name").toString(), QStringLiteral("Test Model"));
        QCOMPARE(snapshot.value("effort_levels").toArray(), QJsonArray({"high", "max"}));
        client.send({{"id", 2}, {"method", "effort"}, {"params", QJsonObject{{"level", "off"}}}});
        const auto invalid = client.waitForReply(2).value("result").toObject();
        QVERIFY(!invalid.value("ok").toBool(true));
        QVERIFY(invalid.value("error").toString().contains("high, max"));
        client.send({{"id", 3}, {"method", "effort"}, {"params", QJsonObject{{"level", "max"}}}});
        QVERIFY(client.waitForReply(3).value("result").toObject().value("ok").toBool());
        client.send({{"id", 4}, {"method", "status"}});
        QCOMPARE(
            client.waitForReply(4).value("result").toObject().value("effort").toString(),
            QStringLiteral("max"));
        client.send({{"id", 5}, {"method", "shutdown"}});
        QVERIFY(!client.waitForReply(5).isEmpty());
        QVERIFY(daemon.waitForFinished(5000));
    }

    void openTurnLifecycleOverTheSocket()
    {
        QTemporaryDir fixture(QDir::tempPath() + QStringLiteral("/agentd_life_XXXXXX"));
        QVERIFY(fixture.isValid());
        const QString socketPath = QDir(fixture.path()).filePath(QStringLiteral("d.sock"));
        const QString project    = QDir(fixture.path()).filePath(QStringLiteral("project"));
        QVERIFY(QDir().mkpath(project));

        QProcess daemon;
        daemon.setProcessEnvironment(isolatedEnvironment(fixture.path()));
        daemon.start(m_daemonPath, {QStringLiteral("-s"), socketPath});
        QVERIFY2(daemon.waitForStarted(5000), qPrintable(daemon.errorString()));
        QVERIFY2(waitForSocket(socketPath, 5000), "daemon socket never appeared");

        DaemonClient client(socketPath);
        QVERIFY2(client.connected(), qPrintable(client.error()));
        QVERIFY(!client.receive().isEmpty()); /* greeting */

        /* open: creates a session in the project. */
        client.send(
            {{"id", 1},
             {"method", QStringLiteral("open")},
             {"params", QJsonObject{{"project_directory", project}}}});
        QJsonObject reply = client.waitForReply(1);
        QVERIFY(reply.contains(QStringLiteral("result")));
        const QJsonObject openResult = reply.value(QStringLiteral("result")).toObject();
        QVERIFY(openResult.value(QStringLiteral("ok")).toBool());
        const QString sessionId = openResult.value(QStringLiteral("session_id")).toString();
        QVERIFY(!sessionId.isEmpty());
        /* Sessions are lazy: the JSONL appears only after the first durable
         * record, so the id (not the file) is the observable contract here. */
        QVERIFY(!sessionId.contains(QLatin1Char('/')));

        /* status reflects the session. */
        client.send({{"id", 2}, {"method", QStringLiteral("status")}});
        reply                    = client.waitForReply(2);
        const QJsonObject status = reply.value(QStringLiteral("result")).toObject();
        QCOMPARE(status.value(QStringLiteral("session_id")).toString(), sessionId);
        QCOMPARE(status.value(QStringLiteral("running")).toBool(), false);
        QVERIFY(status.contains(QStringLiteral("model")));

        client.send({{"id", 20}, {"method", "interrupt_state"}});
        const auto interrupt = client.waitForReply(20).value("result").toObject();
        QVERIFY(interrupt.contains("operation"));
        QVERIFY(!interrupt.value("running").toBool(true));

        /* command: /status output streams as events, then the reply. */
        client.send(
            {{"id", 3},
             {"method", QStringLiteral("command")},
             {"params", QJsonObject{{"input", QStringLiteral("/status")}}}});
        bool        sawModelLine = false;
        QJsonObject commandReply;
        for (int round = 0; round < 100; ++round) {
            const QJsonObject frameObject = client.receive();
            if (frameObject.isEmpty()) {
                break;
            }
            if (frameObject.contains(QStringLiteral("event"))) {
                const QJsonObject event = frameObject.value(QStringLiteral("event")).toObject();
                if (event.value(QStringLiteral("kind")).toString() == QStringLiteral("output")
                    && event.value(QStringLiteral("text"))
                           .toString()
                           .contains(QStringLiteral("Model:"))) {
                    sawModelLine = true;
                }
            } else {
                commandReply = frameObject;
                break;
            }
        }
        QVERIFY(sawModelLine);
        QVERIFY(commandReply.value(QStringLiteral("result"))
                    .toObject()
                    .value(QStringLiteral("handled"))
                    .toBool());

        client.send({{"id", 21}, {"method", "abort"}, {"params", interrupt}});
        QVERIFY(!client.waitForReply(21).value("result").toObject().value("ok").toBool(true));
        client.send({{"id", 22}, {"method", "interrupt_state"}});
        const auto current = client.waitForReply(22).value("result").toObject();
        QVERIFY(current.value("operation") != interrupt.value("operation"));
        client.send({{"id", 23}, {"method", "abort"}, {"params", current}});
        QVERIFY(!client.waitForReply(23).value("result").toObject().value("ok").toBool(true));

        /* sessions listing answers with a (possibly empty) array: sessions
         * are lazy, so nothing is listed until a durable record exists. */
        client.send({{"id", 4}, {"method", QStringLiteral("sessions")}});
        reply                 = client.waitForReply(4);
        const QJsonArray rows = reply.value(QStringLiteral("result"))
                                    .toObject()
                                    .value(QStringLiteral("sessions"))
                                    .toArray();
        QCOMPARE(rows.size(), 0);

        /* sub-agent RPCs answer for a run that does not exist. */
        client.send(
            {{"id", 10},
             {"method", QStringLiteral("task_send")},
             {"params", QJsonObject{{"id", "a404"}, {"message", "hello"}}}});
        const QJsonObject sent = client.waitForReply(10).value("result").toObject();
        QCOMPARE(sent.value("ok").toBool(true), false);
        QCOMPARE(sent.value("error").toString(), QStringLiteral("not_resumable"));
        client.send(
            {{"id", 11},
             {"method", QStringLiteral("task_tail")},
             {"params", QJsonObject{{"source", "agent"}, {"id", "a404"}, {"format", "history"}}}});
        QCOMPARE(
            client.waitForReply(11).value("result").toObject().value("found").toBool(true), false);
        client.send(
            {{"id", 12},
             {"method", QStringLiteral("task_tail")},
             {"params", QJsonObject{{"source", "agent"}, {"id", "a404"}, {"offset", 0}}}});
        const QJsonObject paged = client.waitForReply(12).value("result").toObject();
        QVERIFY(paged.value("eof").toBool());
        QVERIFY(paged.value("text").toString().isEmpty());

        /* unknown method is an error, not a crash. */
        client.send({{"id", 5}, {"method", QStringLiteral("nope")}});
        reply = client.waitForReply(5);
        QVERIFY(reply.contains(QStringLiteral("error")));

        client.send({{"id", 6}, {"method", QStringLiteral("shutdown")}});
        QVERIFY(!client.waitForReply(6).isEmpty());
        QVERIFY(daemon.waitForFinished(5000));
        QCOMPARE(daemon.exitStatus(), QProcess::NormalExit);
    }

    void shutdownSurvivesSessionDisconnects()
    {
        for (int round = 0; round < 32; ++round) {
            QTemporaryDir fixture;
            QVERIFY(fixture.isValid());
            const QString socketPath = fixture.filePath("daemon.sock");
            QProcess      daemon;
            daemon.setProcessEnvironment(isolatedEnvironment(fixture.path()));
            daemon.start(m_daemonPath, {"--socket", socketPath});
            QVERIFY(daemon.waitForStarted(5000));
            QVERIFY(waitForSocket(socketPath, 5000));
            {
                DaemonClient disconnected(socketPath);
                QVERIFY(disconnected.connected());
                QVERIFY(!disconnected.receive().isEmpty());
                disconnected.send({{"id", 1}, {"method", "status"}});
                QVERIFY(!disconnected.waitForReply(1).isEmpty());
            }
            DaemonClient control(socketPath);
            QVERIFY(control.connected());
            QVERIFY(!control.receive().isEmpty());
            if (round % 2) {
                control.send({{"id", 1}, {"method", "status"}});
                QVERIFY(!control.waitForReply(1).isEmpty());
            }
            control.send({{"id", 2}, {"method", "shutdown"}});
            QVERIFY(control.waitForReply(2).value("result").toObject().value("bye").toBool());
            QVERIFY(daemon.waitForFinished(5000));
            QCOMPARE(daemon.exitStatus(), QProcess::NormalExit);
            QCOMPARE(daemon.exitCode(), 0);
        }
    }

    void shutdownClosesOtherLiveSessions()
    {
        for (int round = 0; round < 5; ++round) {
            QTemporaryDir fixture;
            QVERIFY(fixture.isValid());
            const QString socketPath = fixture.filePath("daemon.sock");
            QProcess      daemon;
            daemon.setProcessEnvironment(isolatedEnvironment(fixture.path()));
            daemon.start(m_daemonPath, {"--socket", socketPath});
            QVERIFY(daemon.waitForStarted(5000));
            QVERIFY(waitForSocket(socketPath, 5000));
            DaemonClient active(socketPath);
            QVERIFY(active.connected());
            QVERIFY(!active.receive().isEmpty());
            active.send({{"id", 1}, {"method", "status"}});
            QVERIFY(!active.waitForReply(1).isEmpty());
            DaemonClient control(socketPath);
            QVERIFY(control.connected());
            QVERIFY(!control.receive().isEmpty());
            control.send({{"id", 1}, {"method", "shutdown"}});
            QVERIFY(control.waitForReply(1).value("result").toObject().value("bye").toBool());
            QVERIFY(daemon.waitForFinished(5000));
            QCOMPARE(daemon.exitStatus(), QProcess::NormalExit);
            QCOMPARE(daemon.exitCode(), 0);
        }
    }

    void incompleteFramesShareABoundedBudget()
    {
        QTemporaryDir fixture;
        QVERIFY(fixture.isValid());
        const QString socketPath = fixture.filePath("daemon.sock");
        QProcess      daemon;
        daemon.setProcessEnvironment(isolatedEnvironment(fixture.path()));
        daemon.start(m_daemonPath, {"--socket", socketPath});
        QVERIFY(daemon.waitForStarted(5000));
        QVERIFY(waitForSocket(socketPath, 5000));
        QList<std::shared_ptr<QLocalSocket>> sockets;
        for (int i = 0; i < 5; ++i) {
            auto socket = std::make_shared<QLocalSocket>();
            socket->connectToServer(QSocLocalEndpoint::resolve(socketPath));
            QVERIFY(socket->waitForConnected(5000));
            QVERIFY(socket->waitForReadyRead(5000));
            socket->readAll();
            const int bytes = (i < 4 ? 15 : 5) * 1024 * 1024;
            socket->write(QByteArray("01000000") + QByteArray(bytes, ' '));
            QDeadlineTimer deadline(10000);
            while (socket->bytesToWrite() && !deadline.hasExpired()
                   && socket->state() == QLocalSocket::ConnectedState)
                socket->waitForBytesWritten(100);
            if (i < 4) {
                QCOMPARE(socket->bytesToWrite(), qint64(0));
                QCOMPARE(socket->state(), QLocalSocket::ConnectedState);
            } else if (socket->state() == QLocalSocket::ConnectedState) {
                QVERIFY(socket->waitForDisconnected(5000));
            }
            sockets.append(socket);
        }
        QCOMPARE(sockets.last()->state(), QLocalSocket::UnconnectedState);
        for (const auto &socket : sockets)
            socket->abort();
        QTest::qWait(100);
        DaemonClient client(socketPath);
        QVERIFY(client.connected());
        QVERIFY(!client.receive().isEmpty());
        client.send({{"id", 1}, {"method", "shutdown"}});
        QVERIFY(!client.waitForReply(1).isEmpty());
        QVERIFY(daemon.waitForFinished(5000));
    }

    void smtRequestsDoNotRequireAnAgentSession()
    {
        QTemporaryDir fixture;
        QVERIFY(fixture.isValid());
        const QString socketPath = fixture.filePath("daemon.sock");
        QProcess      daemon;
        daemon.setProcessEnvironment(isolatedEnvironment(fixture.path()));
        daemon.start(m_daemonPath, {"--socket", socketPath});
        QVERIFY(daemon.waitForStarted(5000));
        QVERIFY(waitForSocket(socketPath, 5000));
        DaemonClient client(socketPath);
        QVERIFY(client.connected());
        const auto hello = client.receive();
        QVERIFY(hello.value("capabilities").toArray().contains("smt"));
        QCOMPARE(hello.value("pid").toDouble(), static_cast<double>(daemon.processId()));
        client.send(
            {{"id", 1},
             {"method", "smt.solve"},
             {"params", QJsonObject{{"smtlib", "(assert true)"}, {"mode", "check"}}}});
        client.send(
            {{"id", 2},
             {"method", "smt.solve"},
             {"params", QJsonObject{{"smtlib", "(assert false)"}, {"mode", "check"}}}});
        QHash<int, QJsonObject> replies;
        for (int i = 0; i < 2; ++i) {
            const auto response = client.receive();
            QVERIFY2(!response.isEmpty(), qPrintable(client.error()));
            replies.insert(response.value("id").toInt(), response.value("result").toObject());
        }
        QCOMPARE(replies.value(1).value("execution").toString(), "completed");
        QCOMPARE(replies.value(1).value("solver_status").toString(), "sat");
        QCOMPARE(replies.value(2).value("execution").toString(), "completed");
        QCOMPARE(replies.value(2).value("solver_status").toString(), "unsat");
        client.send(
            {{"id", 3}, {"method", "smt.cancel"}, {"params", QJsonObject{{"request_id", 1}}}});
        QCOMPARE(client.waitForReply(3).value("result").toObject().value("canceled").toBool(), false);
        client.send({{"id", 4}, {"method", "shutdown"}});
        QVERIFY(!client.waitForReply(4).isEmpty());
        QVERIFY(daemon.waitForFinished(5000));
    }

    void turnWithoutOpenIsRefused()
    {
        QTemporaryDir fixture(QDir::tempPath() + QStringLiteral("/agentd_noopen_XXXXXX"));
        QVERIFY(fixture.isValid());
        const QString socketPath = QDir(fixture.path()).filePath(QStringLiteral("d.sock"));

        QProcess daemon;
        daemon.setProcessEnvironment(isolatedEnvironment(fixture.path()));
        daemon.start(m_daemonPath, {QStringLiteral("-s"), socketPath});
        QVERIFY(daemon.waitForStarted(5000));
        QVERIFY(waitForSocket(socketPath, 5000));

        DaemonClient client(socketPath);
        QVERIFY(client.connected());
        QVERIFY(!client.receive().isEmpty()); /* greeting */
        client.send(
            {{"id", 1},
             {"method", QStringLiteral("turn")},
             {"params", QJsonObject{{"input", QStringLiteral("hi")}}}});
        const QJsonObject reply = client.waitForReply(1);
        QVERIFY(reply.contains(QStringLiteral("error")));
        QVERIFY(reply.value(QStringLiteral("error")).toString().contains(QStringLiteral("open")));

        client.send({{"id", 2}, {"method", QStringLiteral("shutdown")}});
        QVERIFY(!client.waitForReply(2).isEmpty());
        QVERIFY(daemon.waitForFinished(5000));
    }

    void submitRoutesCommandsAndFallsBackToTurn()
    {
        QTcpServer                      server;
        QList<QByteArray>               capturedBodies;
        QHash<QTcpSocket *, QByteArray> buffers;
        QObject::connect(&server, &QTcpServer::newConnection, &server, [&]() {
            while (server.hasPendingConnections()) {
                QTcpSocket *socket = server.nextPendingConnection();
                QObject::connect(socket, &QTcpSocket::readyRead, socket, [&, socket]() {
                    buffers[socket].append(socket->readAll());
                    const int sep = buffers[socket].indexOf("\r\n\r\n");
                    if (sep < 0)
                        return;
                    const QByteArray head = buffers[socket].left(sep);
                    qint64           len  = 0;
                    const int        idx  = head.indexOf("Content-Length: ");
                    if (idx >= 0) {
                        const int end = head.indexOf("\r\n", idx);
                        len           = head.mid(idx + 16, end - idx - 16).toLongLong();
                    }
                    if (buffers[socket].size() < sep + 4 + len)
                        return;
                    const QByteArray reqBody = buffers[socket].mid(sep + 4, len);
                    buffers[socket].clear();
                    const bool streaming = reqBody.contains("\"stream\":true")
                                           || reqBody.contains("\"stream\": true");
                    if (streaming)
                        capturedBodies.append(reqBody);
                    QByteArray response;
                    if (streaming) {
                        const QByteArray body
                            = "data: {\"id\":\"1\",\"object\":\"chat.completion.chunk\","
                              "\"choices\":[{\"index\":0,\"delta\":{\"role\":"
                              "\"assistant\",\"content\":\"PATH_OK\"},"
                              "\"finish_reason\":null}]}\n\n"
                              "data: {\"id\":\"1\",\"object\":\"chat.completion.chunk\","
                              "\"choices\":[{\"index\":0,\"delta\":{},"
                              "\"finish_reason\":\"stop\"}]}\n\n"
                              "data: [DONE]\n\n";
                        response = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                                   "Content-Length: "
                                   + QByteArray::number(body.size())
                                   + "\r\nConnection: close\r\n\r\n" + body;
                    } else {
                        const QByteArray body
                            = R"({"id":"1","object":"chat.completion","choices":[{"index":0,"message":{"role":"assistant","content":"ok"},"finish_reason":"stop"}]})";
                        response = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                                   "Content-Length: "
                                   + QByteArray::number(body.size())
                                   + "\r\nConnection: close\r\n\r\n" + body;
                    }
                    socket->write(response);
                    socket->flush();
                    QObject::connect(
                        socket,
                        &QTcpSocket::bytesWritten,
                        socket,
                        [socket](qint64 written) {
                            if (socket->bytesToWrite() == 0 && written > 0)
                                socket->disconnectFromHost();
                        },
                        Qt::QueuedConnection);
                });
                QObject::connect(socket, &QTcpSocket::disconnected, socket, &QTcpSocket::deleteLater);
            }
        });
        QVERIFY(server.listen(QHostAddress::LocalHost));

        QTemporaryDir fixture(QDir::tempPath() + QStringLiteral("/agentd_submit_XXXXXX"));
        QVERIFY(fixture.isValid());
        const QString project = QDir(fixture.path()).filePath(QStringLiteral("project"));
        QVERIFY(QDir().mkpath(project));
        const QString cfgDir = QDir(fixture.path()).filePath(QStringLiteral("config/qsoc"));
        QVERIFY(QDir().mkpath(cfgDir));
        QFile cfg(QDir(cfgDir).filePath(QStringLiteral("qsoc.yml")));
        QVERIFY(cfg.open(QIODevice::WriteOnly | QIODevice::Text));
        cfg.write(QStringLiteral(
                      "llm:\n"
                      "  model: mock\n"
                      "  models:\n"
                      "    mock:\n"
                      "      name: Mock\n"
                      "      model: mock-model\n"
                      "      url: http://127.0.0.1:%1/v1/chat/completions\n"
                      "      key: placeholder\n"
                      "      timeout: 10000\n"
                      "      context: 32768\n"
                      "      max_output_tokens: 1024\n"
                      "proxy:\n"
                      "  type: none\n")
                      .arg(server.serverPort())
                      .toUtf8());
        cfg.close();

        const QString socketPath = QDir(fixture.path()).filePath(QStringLiteral("d.sock"));
        QProcess      daemon;
        const auto    stopDaemon = qScopeGuard([&daemon]() {
            if (daemon.state() != QProcess::NotRunning) {
                daemon.kill();
                daemon.waitForFinished(5000);
            }
        });
        daemon.setProcessEnvironment(isolatedEnvironment(fixture.path()));
        daemon.start(m_daemonPath, {QStringLiteral("-s"), socketPath});
        QVERIFY(daemon.waitForStarted(5000));
        QVERIFY(waitForSocket(socketPath, 5000));

        DaemonClient client(socketPath);
        QVERIFY(client.connected());
        const QJsonObject hello = client.receiveWithEvents();
        QVERIFY(
            hello.value(QStringLiteral("capabilities")).toArray().contains(QStringLiteral("submit")));

        client.send(
            {{"id", 1},
             {"method", QStringLiteral("open")},
             {"params", QJsonObject{{"project_directory", project}, {"single_query", false}}}});
        QJsonObject openReply;
        for (int round = 0; round < 100; ++round) {
            const QJsonObject frameObj = client.receiveWithEvents();
            QVERIFY2(!frameObj.isEmpty(), qPrintable(client.error()));
            if (frameObj.value(QStringLiteral("id")).toInt() == 1) {
                openReply = frameObj;
                break;
            }
        }
        QVERIFY(openReply.value(QStringLiteral("result"))
                    .toObject()
                    .value(QStringLiteral("ok"))
                    .toBool());

        /* Known command through submit echoes UserMessage and returns handled=true. */
        client.send(
            {{"id", 2},
             {"method", QStringLiteral("submit")},
             {"params", QJsonObject{{"input", QStringLiteral("/status")}}}});
        bool        sawEcho   = false;
        bool        sawOutput = false;
        QJsonObject statusReply;
        for (int round = 0; round < 100; ++round) {
            const QJsonObject frameObj = client.receiveWithEvents();
            QVERIFY2(!frameObj.isEmpty(), qPrintable(client.error()));
            if (frameObj.contains(QStringLiteral("event"))) {
                const QJsonObject event = frameObj.value(QStringLiteral("event")).toObject();
                if (event.value(QStringLiteral("kind")).toString() == QStringLiteral("user_message")
                    && event.value(QStringLiteral("text")).toString() == QStringLiteral("/status"))
                    sawEcho = true;
                if (event.value(QStringLiteral("kind")).toString() == QStringLiteral("output")
                    && event.value(QStringLiteral("text"))
                           .toString()
                           .contains(QStringLiteral("Model:")))
                    sawOutput = true;
            } else if (frameObj.value(QStringLiteral("id")).toInt() == 2) {
                statusReply = frameObj;
                break;
            }
        }
        QVERIFY(sawEcho);
        QVERIFY(sawOutput);
        QVERIFY(statusReply.value(QStringLiteral("result"))
                    .toObject()
                    .value(QStringLiteral("handled"))
                    .toBool());
        QCOMPARE(capturedBodies.size(), 0);

        const auto waitForTurnResult = [&](QJsonObject *outReply,
                                           QString     *seenUserMessage = nullptr) {
            for (int round = 0; round < 300; ++round) {
                const QJsonObject frameObj = client.receiveWithEvents();
                if (frameObj.isEmpty())
                    return false;
                if (frameObj.contains(QStringLiteral("event"))) {
                    const QJsonObject event = frameObj.value(QStringLiteral("event")).toObject();
                    if (seenUserMessage != nullptr
                        && event.value(QStringLiteral("kind")).toString()
                               == QStringLiteral("user_message")) {
                        *seenUserMessage = event.value(QStringLiteral("text")).toString();
                    }
                    continue;
                }
                const QJsonObject res = frameObj.value(QStringLiteral("result")).toObject();
                if (res.contains(QStringLiteral("final_text"))) {
                    *outReply = frameObj;
                    return true;
                }
            }
            return false;
        };

        const auto hasCapturedSince = [&](int startIndex, const QByteArray &needle) {
            for (int i = startIndex; i < capturedBodies.size(); ++i) {
                if (capturedBodies.at(i).contains(needle))
                    return true;
            }
            return false;
        };

        /* POSIX path starting with `/` falls through to a normal LLM turn. */
        const QString pathPrompt = QStringLiteral("/dev/shm/xxxx check this path");
        client.send(
            {{"id", 3},
             {"method", QStringLiteral("submit")},
             {"params", QJsonObject{{"input", pathPrompt}}}});
        QString     seenPathMessage;
        QJsonObject turnReply;
        QVERIFY2(waitForTurnResult(&turnReply, &seenPathMessage), qPrintable(client.error()));
        QCOMPARE(seenPathMessage, pathPrompt);
        const QJsonObject turnResult = turnReply.value(QStringLiteral("result")).toObject();
        QVERIFY(!turnResult.contains(QStringLiteral("handled")));
        QCOMPARE(turnResult.value(QStringLiteral("final_text")).toString(), QStringLiteral("PATH_OK"));
        QVERIFY(hasCapturedSince(0, "/dev/shm/xxxx check this path"));

        /* Unknown single-token slash input also falls through to a normal turn. */
        const int beforeUnknown = capturedBodies.size();
        client.send(
            {{"id", 4},
             {"method", QStringLiteral("submit")},
             {"params", QJsonObject{{"input", QStringLiteral("/notacommand")}}}});
        QJsonObject unknownReply;
        QVERIFY2(waitForTurnResult(&unknownReply), qPrintable(client.error()));
        QCOMPARE(
            unknownReply.value(QStringLiteral("result"))
                .toObject()
                .value(QStringLiteral("final_text"))
                .toString(),
            QStringLiteral("PATH_OK"));
        QVERIFY(hasCapturedSince(beforeUnknown, "/notacommand"));

        /* Leading whitespace escapes even a known slash command. */
        const int beforeEscaped = capturedBodies.size();
        client.send(
            {{"id", 5},
             {"method", QStringLiteral("submit")},
             {"params", QJsonObject{{"input", QStringLiteral(" /status")}}}});
        QJsonObject escapedReply;
        QVERIFY2(waitForTurnResult(&escapedReply), qPrintable(client.error()));
        QCOMPARE(
            escapedReply.value(QStringLiteral("result"))
                .toObject()
                .value(QStringLiteral("final_text"))
                .toString(),
            QStringLiteral("PATH_OK"));
        QVERIFY(hasCapturedSince(beforeEscaped, " /status"));

        client.send({{"id", 6}, {"method", QStringLiteral("shutdown")}});
        QVERIFY(!client.waitForReply(6).isEmpty());
        QVERIFY(daemon.waitForFinished(5000));
    }

    void testStreamingPassthroughSplitAndCoalescedFrames()
    {
        QStringList expectedChunks;
        for (int i = 0; i < 40; ++i) {
            expectedChunks.append(QStringLiteral("片段%1🚀|").arg(i));
        }
        /* Larger than the 64 KiB socket read buffer so the proxy must reassemble split reads. */
        expectedChunks.append(QString(100 * 1024, QLatin1Char('A')));
        expectedChunks.append(QStringLiteral("尾声"));
        const QString expectedText = expectedChunks.join(QString());

        QByteArray sseBody;
        for (const QString &piece : expectedChunks) {
            const json chunk
                = {{"id", "1"},
                   {"object", "chat.completion.chunk"},
                   {"choices",
                    json::array({{{"index", 0}, {"delta", {{"content", piece.toStdString()}}}}})}};
            sseBody += "data: " + QByteArray::fromStdString(chunk.dump()) + "\n\n";
        }
        sseBody += "data: {\"id\":\"1\",\"object\":\"chat.completion.chunk\","
                   "\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}]}\n\n"
                   "data: [DONE]\n\n";

        QTcpServer server;
        QObject::connect(&server, &QTcpServer::newConnection, &server, [&server, sseBody]() {
            while (QTcpSocket *socket = server.nextPendingConnection()) {
                auto buffer = std::make_shared<QByteArray>();
                QObject::connect(socket, &QTcpSocket::readyRead, socket, [socket, buffer, sseBody]() {
                    buffer->append(socket->readAll());
                    const int headerEnd = buffer->indexOf("\r\n\r\n");
                    if (headerEnd < 0)
                        return;
                    const QByteArray header = buffer->left(headerEnd);
                    int              cl     = 0;
                    for (const QByteArray &line : header.split('\n')) {
                        if (line.toLower().startsWith("content-length:"))
                            cl = line.mid(15).trimmed().toInt();
                    }
                    if (buffer->size() < headerEnd + 4 + cl)
                        return;
                    const QByteArray response
                        = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                          "Content-Length: "
                          + QByteArray::number(sseBody.size()) + "\r\nConnection: close\r\n\r\n"
                          + sseBody;
                    socket->write(response);
                    socket->flush();
                    QObject::connect(
                        socket,
                        &QTcpSocket::bytesWritten,
                        socket,
                        [socket](qint64 written) {
                            if (socket->bytesToWrite() == 0 && written > 0)
                                socket->disconnectFromHost();
                        },
                        Qt::QueuedConnection);
                });
                QObject::connect(socket, &QTcpSocket::disconnected, socket, &QTcpSocket::deleteLater);
            }
        });
        QVERIFY(server.listen(QHostAddress::LocalHost));

        QTemporaryDir fixture(QDir::tempPath() + QStringLiteral("/agentd_stream_XXXXXX"));
        QVERIFY(fixture.isValid());
        const QString project = QDir(fixture.path()).filePath(QStringLiteral("project"));
        QVERIFY(QDir().mkpath(project));
        const QString cfgDir = QDir(fixture.path()).filePath(QStringLiteral("config/qsoc"));
        QVERIFY(QDir().mkpath(cfgDir));
        QFile cfg(QDir(cfgDir).filePath(QStringLiteral("qsoc.yml")));
        QVERIFY(cfg.open(QIODevice::WriteOnly | QIODevice::Text));
        cfg.write(QStringLiteral(
                      "llm:\n"
                      "  model: mock\n"
                      "  models:\n"
                      "    mock:\n"
                      "      name: Mock\n"
                      "      model: mock-model\n"
                      "      url: http://127.0.0.1:%1/v1/chat/completions\n"
                      "      key: placeholder\n"
                      "      timeout: 10000\n"
                      "      context: 65536\n"
                      "      max_output_tokens: 4096\n"
                      "agent:\n"
                      "  predict_input: false\n"
                      "  session_title: false\n"
                      "  away_summary: false\n"
                      "  memory_extract: false\n"
                      "  memory_dream: false\n"
                      "proxy:\n"
                      "  type: none\n")
                      .arg(server.serverPort())
                      .toUtf8());
        cfg.close();

        const QString socketPath = QDir(fixture.path()).filePath(QStringLiteral("d.sock"));
        QProcess      daemon;
        const auto    stopDaemon = qScopeGuard([&daemon]() {
            if (daemon.state() != QProcess::NotRunning) {
                daemon.kill();
                daemon.waitForFinished(5000);
            }
        });
        daemon.setProcessEnvironment(isolatedEnvironment(fixture.path()));
        daemon.start(m_daemonPath, {QStringLiteral("-s"), socketPath});
        QVERIFY(daemon.waitForStarted(5000));
        QVERIFY(waitForSocket(socketPath, 5000));

        DaemonClient client(socketPath);
        QVERIFY(client.connected());
        QVERIFY(!client.receiveWithEvents().isEmpty());

        client.send(
            {{"id", 1},
             {"method", QStringLiteral("open")},
             {"params", QJsonObject{{"project_directory", project}, {"streaming", true}}}});
        QJsonObject openReply;
        for (int round = 0; round < 100; ++round) {
            const QJsonObject frameObj = client.receiveWithEvents();
            QVERIFY2(!frameObj.isEmpty(), qPrintable(client.error()));
            if (frameObj.value(QStringLiteral("id")).toInt() == 1) {
                openReply = frameObj;
                break;
            }
        }
        QVERIFY(openReply.value(QStringLiteral("result"))
                    .toObject()
                    .value(QStringLiteral("ok"))
                    .toBool());

        client.send(
            {{"id", 2},
             {"method", QStringLiteral("turn")},
             {"params", QJsonObject{{"input", QStringLiteral("stream burst")}}}});
        QString     streamed;
        int         chunkEvents = 0;
        QJsonObject turnReply;
        for (int round = 0; round < 500; ++round) {
            const QJsonObject frameObj = client.receiveWithEvents();
            QVERIFY2(!frameObj.isEmpty(), qPrintable(client.error()));
            if (frameObj.contains(QStringLiteral("event"))) {
                const QJsonObject event = frameObj.value(QStringLiteral("event")).toObject();
                if (event.value(QStringLiteral("kind")).toString()
                    == QStringLiteral("content_chunk")) {
                    streamed += event.value(QStringLiteral("text")).toString();
                    ++chunkEvents;
                }
                continue;
            }
            if (frameObj.value(QStringLiteral("id")).toInt() == 2) {
                turnReply = frameObj;
                break;
            }
        }
        QVERIFY(chunkEvents >= expectedChunks.size());
        QCOMPARE(streamed, expectedText);
        QCOMPARE(
            turnReply.value(QStringLiteral("result"))
                .toObject()
                .value(QStringLiteral("final_text"))
                .toString(),
            expectedText);

        client.send({{"id", 3}, {"method", QStringLiteral("shutdown")}});
        QVERIFY(!client.waitForReply(3).isEmpty());
        QVERIFY(daemon.waitForFinished(5000));
    }

private:
    static QProcessEnvironment isolatedEnvironment(const QString &home)
    {
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("HOME"), home);
        env.insert(QStringLiteral("XDG_CONFIG_HOME"), QDir(home).filePath(QStringLiteral("config")));
        env.insert(QStringLiteral("XDG_RUNTIME_DIR"), home);
        env.insert(QStringLiteral("QSOC_HOME"), QDir(home).filePath(QStringLiteral("config/qsoc")));
        env.remove(QStringLiteral("http_proxy"));
        env.remove(QStringLiteral("https_proxy"));
        env.remove(QStringLiteral("HTTP_PROXY"));
        env.remove(QStringLiteral("HTTPS_PROXY"));
        return env;
    }

    static bool waitForSocket(const QString &socketPath, int timeoutMs)
    {
        QDeadlineTimer deadline(timeoutMs);
        while (!deadline.hasExpired()) {
            DaemonClient probe(socketPath);
            if (probe.connected()
                && probe.receive(static_cast<int>(deadline.remainingTime())).value("protocol").toInt()
                       == 1)
                return true;
            QTest::qWait(20);
        }
        return false;
    }

    QString m_daemonPath;
};

QSOC_TEST_MAIN(TestQSocAgentDaemon)
#include "test_qsocagentdaemon.moc"
