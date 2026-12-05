// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

#include "agent/remote/qsocsshexec.h"

#include "agent/remote/qsocsshsession.h"
#include "common/qsocboundedcapture.h"

#include <QScopeGuard>

namespace {

/* Slice length for one poll. Short enough that requestAbort() from
 * another thread takes effect promptly. */
constexpr int kPollSliceMs = 200;

/* Least gap between two reads of the session's abort probe. */
constexpr qint64 kProbeIntervalMs = 50;

/* Courtesy window for releasing a remote handle once the call budget is
 * already spent, so cleanup is bounded rather than skipped. Waiting for the
 * remote process to report its status is not cleanup: it is part of the call
 * budget and must not be squeezed into this. */
constexpr int kCleanupMs = 2000;

const auto kTransportDeadText = QStringLiteral(
    "SSH transport is dead: the remote host stopped responding");

const auto kAbortedText = QStringLiteral("Interrupted by the user");

} // namespace

QSocSshExec::QSocSshExec(QSocSshSession &session)
    : m_session(session)
{}

void QSocSshExec::requestAbort()
{
    m_abort.store(true, std::memory_order_relaxed);
}

bool QSocSshExec::wait()
{
    return waitInternal(true);
}

bool QSocSshExec::waitAbandonable()
{
    return waitInternal(false);
}

bool QSocSshExec::stopRequested()
{
    /* The probe turns the event loop, so a stream of output must not pay for
     * that on every read. */
    if (!m_abort.load(std::memory_order_relaxed)
        && (!m_probeClock.isValid() || m_probeClock.elapsed() >= kProbeIntervalMs)) {
        m_probeClock.start();
        if (m_session.abortRequested()) {
            m_abort.store(true, std::memory_order_relaxed);
        }
    }
    return m_abort.load(std::memory_order_relaxed);
}

void QSocSshExec::noteGaveUp(Result &result) const
{
    if (m_abort.load(std::memory_order_relaxed)) {
        result.aborted = true;
    } else {
        result.timedOut = !m_transportDead;
    }
}

bool QSocSshExec::waitInternal(bool requestInFlight)
{
    /* A stop mid-request strands the exchange just as a timeout does. */
    if (stopRequested() || m_deadline.hasExpired()) {
        if (requestInFlight) {
            m_session.markAbandonedExchange();
        }
        return false;
    }
    const qint64 remaining = m_deadline.remainingTime();
    const int    slice     = remaining < 0
                                 ? kPollSliceMs
                                 : qMax(1, static_cast<int>(qMin<qint64>(remaining, kPollSliceMs)));
    const auto   outcome
        = QSocSshSession::waitSocket(m_session.socketFd(), m_session.rawSession(), slice);
    if (outcome == QSocSshSession::WaitOutcome::Fatal) {
        m_transportDead = true;
        m_session.markTransportDead();
        return false;
    }
    if (m_deadline.hasExpired()) {
        if (requestInFlight) {
            m_session.markAbandonedExchange();
        }
        return false;
    }
    return true;
}

void QSocSshExec::freeChannel(LIBSSH2_CHANNEL *channel)
{
    /* An EAGAIN free released nothing and left the channel registered. The free
     * cannot finish while the remote process outlives the call: it waits for the
     * peer's CHANNEL_CLOSE, the same reply the close handshake gave up on. It
     * shares the call's cleanup window with that handshake, so teardown stays
     * bounded as a whole. */
    while (libssh2_channel_free(channel) == LIBSSH2_ERROR_EAGAIN) {
        if (m_abort.load(std::memory_order_relaxed) || !waitAbandonable()) {
            /* Handing it to the session rather than forgetting it. A channel
             * nobody frees stays registered and keeps taking delivery of packets
             * nobody reads for as long as the session lives. The session retries
             * the release before the next command, by which time the peer has
             * usually confirmed the close. */
            m_session.noteStrandedChannel(channel);
            qWarning(
                "SSH exec could not release the channel of a command that outlived its "
                "budget; the release is queued on the session");
            return;
        }
    }
}

struct QSocSshExec::Capture
{
    Capture(Result &result, qint64 limit)
        : result(result)
        , limit(limit)
        , out(limit)
        , err(limit)
    {}

    void stdoutData(QByteArrayView data)
    {
        if (limit > 0) {
            out.append(data);
        } else {
            result.stdoutBytes.append(data);
        }
    }

    void stderrData(QByteArrayView data)
    {
        if (limit > 0) {
            err.append(data);
        } else {
            result.stderrBytes.append(data);
        }
    }

    void finish()
    {
        if (limit > 0) {
            result.stdoutBytes = out.bytes();
            result.stderrBytes = err.bytes();
        }
    }

    Result            &result;
    qint64             limit;
    QSocBoundedCapture out;
    QSocBoundedCapture err;
};

void QSocSshExec::drainOutput(LIBSSH2_CHANNEL *channel, Capture &capture)
{
    char buffer[4096];
    for (ssize_t n = 0; (n = libssh2_channel_read(channel, buffer, sizeof(buffer))) > 0;) {
        capture.stdoutData(QByteArrayView(buffer, n));
    }
    for (ssize_t n = 0; (n = libssh2_channel_read_stderr(channel, buffer, sizeof(buffer))) > 0;) {
        capture.stderrData(QByteArrayView(buffer, n));
    }
}

bool QSocSshExec::sendInput(LIBSSH2_CHANNEL *channel, const QByteArray &input, Capture &capture)
{
    Result   &result = capture.result;
    qsizetype offset = 0;
    while (offset < input.size()) {
        if (m_abort.load(std::memory_order_relaxed)) {
            result.aborted = true;
            return false;
        }
        const ssize_t sent = libssh2_channel_write(
            channel, input.constData() + offset, static_cast<size_t>(input.size() - offset));
        if (sent > 0) {
            offset += sent;
            continue;
        }
        if (sent != LIBSSH2_ERROR_EAGAIN) {
            m_transportDead  = m_session.notePossibleTransportError(static_cast<int>(sent));
            result.errorText = m_transportDead ? kTransportDeadText
                                               : QStringLiteral("Failed to send command input");
            return false;
        }
        drainOutput(channel, capture);
        if (!waitAbandonable()) {
            noteGaveUp(result);
            return false;
        }
    }
    int rc = 0;
    while ((rc = libssh2_channel_send_eof(channel)) == LIBSSH2_ERROR_EAGAIN) {
        if (m_abort.load(std::memory_order_relaxed)) {
            result.aborted = true;
            return false;
        }
        if (!waitAbandonable()) {
            noteGaveUp(result);
            return false;
        }
    }
    if (rc != 0) {
        m_transportDead  = m_session.notePossibleTransportError(rc);
        result.errorText = m_transportDead ? kTransportDeadText
                                           : QStringLiteral("Failed to close command input");
        return false;
    }
    return true;
}

QSocSshExec::Result QSocSshExec::run(
    const QString &command, int timeoutMs, const QByteArray &input, qint64 captureBytes)
{
    Result result;
    /* Pumping the event loop while waiting lets a timer or a peer request run
     * here; libssh2 state is not re-entrant, so a nested call is refused. */
    if (m_session.inOperation()) {
        result.errorText = QStringLiteral("SSH session is busy with another operation");
        return result;
    }
    const QSocSshSession::Operation operation(m_session);
    const auto clearAbort = qScopeGuard([this] { m_abort.store(false, std::memory_order_relaxed); });
    m_transportDead = false;
    m_probeClock.invalidate();
    /* One deadline for the whole call. Starting it here rather than at the
     * first read is what stops a vanished host from parking the caller in
     * the channel-open loop forever. */
    m_deadline = timeoutMs > 0 ? QDeadlineTimer(timeoutMs)
                               : QDeadlineTimer(QDeadlineTimer::Forever);

    LIBSSH2_SESSION *session = m_session.rawSession();
    const qintptr    sockFd  = m_session.socketFd();
    if (session == nullptr || sockFd < 0) {
        result.errorText = QStringLiteral("SSH session is not connected");
        return result;
    }
    if (!m_session.isConnected()) {
        result.errorText     = m_session.unusableText();
        result.transportDead = m_session.isTransportDead();
        return result;
    }

    /* One non-blocking attempt at whatever an earlier command could not
     * release. Nothing waits on it: the free either finds the peer's close
     * already delivered and completes, or keeps its place for next time. */
    m_session.releaseStrandedChannels();

    LIBSSH2_CHANNEL *channel = nullptr;
    while ((channel = libssh2_channel_open_session(session)) == nullptr) {
        const int err = libssh2_session_last_errno(session);
        if (err != LIBSSH2_ERROR_EAGAIN) {
            m_transportDead      = m_session.notePossibleTransportError(err);
            result.transportDead = m_transportDead;
            result.errorText     = m_transportDead ? kTransportDeadText
                                                   : QStringLiteral("Failed to open exec channel");
            return result;
        }
        if (!wait()) {
            noteGaveUp(result);
            result.transportDead = m_transportDead;
            result.errorText     = m_transportDead ? kTransportDeadText
                                   : result.aborted
                                       ? kAbortedText
                                       : QStringLiteral("Timed out waiting to open channel");
            return result;
        }
    }

    const QByteArray cmdBytes = command.toUtf8();
    int              rc       = 0;
    while ((rc = libssh2_channel_exec(channel, cmdBytes.constData())) == LIBSSH2_ERROR_EAGAIN) {
        if (!wait()) {
            noteGaveUp(result);
            freeChannel(channel);
            result.transportDead = m_transportDead;
            result.errorText = m_transportDead  ? kTransportDeadText
                               : result.aborted ? kAbortedText
                                                : QStringLiteral("Timed out sending exec request");
            return result;
        }
    }
    if (rc != 0) {
        m_transportDead = m_session.notePossibleTransportError(rc);
        freeChannel(channel);
        result.transportDead = m_transportDead;
        result.errorText     = m_transportDead ? kTransportDeadText
                                               : QStringLiteral("Remote exec failed to start");
        return result;
    }

    Capture    capture(result, captureBytes);
    const bool inputSent = sendInput(channel, input, capture);
    char       buffer[4096];
    while (inputSent) {
        if (stopRequested()) {
            result.aborted = true;
            break;
        }
        if (m_deadline.hasExpired()) {
            result.timedOut = true;
            break;
        }

        const ssize_t nout = libssh2_channel_read(channel, buffer, sizeof(buffer));
        if (nout > 0) {
            capture.stdoutData(QByteArrayView(buffer, nout));
            continue;
        }

        const ssize_t nerr = libssh2_channel_read_stderr(channel, buffer, sizeof(buffer));
        if (nerr > 0) {
            capture.stderrData(QByteArrayView(buffer, nerr));
            continue;
        }

        if (nout == 0 && nerr == 0) {
            /* CHANNEL_EOF only says no more channel data is coming. The
             * remote process can outlive it by any amount, and its
             * exit-status arrives later, so nothing about its fate is known
             * here. */
            if (libssh2_channel_eof(channel) != 0) {
                break;
            }
            if (!waitAbandonable()) {
                noteGaveUp(result);
                break;
            }
            continue;
        }

        if (nout == LIBSSH2_ERROR_EAGAIN || nerr == LIBSSH2_ERROR_EAGAIN) {
            if (!waitAbandonable()) {
                noteGaveUp(result);
                break;
            }
            continue;
        }

        /* Genuine read error. Whether it kills the session depends on the
         * code: a socket failure poisons it, a channel-level refusal does
         * not. */
        const int readErr = static_cast<int>(nout < 0 ? nout : nerr);
        m_transportDead   = m_session.notePossibleTransportError(readErr) || m_transportDead;
        result.errorText  = m_transportDead ? kTransportDeadText
                                            : QStringLiteral("Remote read error during exec");
        break;
    }
    capture.finish();

    /* The close handshake is where the remote status arrives, so it runs on
     * whatever is left of the call budget. Only a budget already spent falls
     * back to the courtesy window, which keeps a still-live session from
     * leaking the remote handle. */
    if (m_deadline.hasExpired()) {
        m_deadline = QDeadlineTimer(kCleanupMs);
    }
    int closeRc = 0;
    while ((closeRc = libssh2_channel_close(channel)) == LIBSSH2_ERROR_EAGAIN) {
        if (m_abort.load(std::memory_order_relaxed)) {
            result.aborted = true;
            break;
        }
        if (!waitAbandonable()) {
            noteGaveUp(result);
            break;
        }
    }
    if (closeRc != 0) {
        m_transportDead = m_session.notePossibleTransportError(closeRc) || m_transportDead;
    }

    /* exit_signal is a pointer libssh2 leaves null until the packet arrives,
     * so a name here is proof on its own and needs no gate. A signalled
     * process sends no exit-status, and exitCode stays -1. */
    char  *signalName = nullptr;
    size_t signalLen  = 0;
    if (libssh2_channel_get_exit_signal(
            channel, &signalName, &signalLen, nullptr, nullptr, nullptr, nullptr)
        == 0) {
        if (signalName != nullptr && signalLen > 0) {
            result.exitSignal = QString::fromUtf8(signalName, static_cast<int>(signalLen));
        }
        /* libssh2 hands back a freshly allocated buffer for each of the
         * out-parameters it filled; the caller owns them. */
        if (signalName != nullptr) {
            libssh2_free(session, signalName);
        }
    }
    /* exit_status is a bare int that reads as 0 on a channel which never
     * received one, so only the arrival flag proves a status was sent. A clean
     * CHANNEL_CLOSE does not: OpenSSH under `ChannelTimeout session:*=N`
     * force-closes the channel with EOF and CHANNEL_CLOSE and no status while
     * the command keeps running, so trusting the close reported a command that
     * had not finished as a clean exit 0. */
#if defined(LIBSSH2_VERSION_NUM) && LIBSSH2_VERSION_NUM >= 0x010c00
    if (libssh2_channel_has_exit_status(channel) != 0) {
        result.exitCode = libssh2_channel_get_exit_status(channel);
    }
#else
    result.exitCode = libssh2_channel_get_exit_status(channel);
#endif
    freeChannel(channel);

    result.transportDead = m_transportDead;
    if (m_transportDead && result.errorText.isEmpty()) {
        result.errorText = kTransportDeadText;
    }
    return result;
}
