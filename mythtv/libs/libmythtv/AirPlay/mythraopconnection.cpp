#include <algorithm>
#include <cmath>
#include <cstring>
#include <thread>
#include <utility>

#include <QTcpSocket>
#include <QTextStream>
#include <QTimer>
#include <QtEndian>
#include <QRegularExpression>
#include <QStringConverter>

#include "libmythbase/mythlogging.h"
#include "libmythbase/mythcorecontext.h"
#include "libmythbase/mythdirs.h"
#include "libmythbase/serverpool.h"

#include "libmythtv/audio/audiooutput.h"

#include "mythraopdevice.h"
#include "mythraopconnection.h"
#include "mythairplayserver.h"
#include "libmythbase/mythchrono.h"

#include "libmythui/mythmainwindow.h"

// OpenSSL 3.0.0 release
// 8 bits major, 8 bits minor 24 bits patch, 4 bits release flag.
#if OPENSSL_VERSION_NUMBER < 0x030000000L
#define EVP_PKEY_get_id EVP_PKEY_id
#define EVP_PKEY_get_size EVP_PKEY_size
#endif

#define LOC QString("RAOP Conn: ")
static constexpr size_t MAX_PACKET_SIZE { 2048 };
// The decoder may read past the end of the data
static constexpr size_t MAX_PAYLOAD_SIZE { MAX_PACKET_SIZE - AV_INPUT_BUFFER_PADDING_SIZE };
static constexpr size_t SYNC_PACKET_SIZE { 20 };
static constexpr size_t TIMING_PACKET_SIZE { 32 };

EVP_PKEY *MythRAOPConnection::g_devPrivKey = nullptr;
QString MythRAOPConnection::g_rsaLastError;

// RAOP RTP packet type
static constexpr uint8_t TIMING_REQUEST   { 0x52 };
static constexpr uint8_t TIMING_RESPONSE  { 0x53 };
static constexpr uint8_t SYNC             { 0x54 };
static constexpr uint8_t FIRSTSYNC        { 0x54 | 0x80 };
static constexpr uint8_t RANGE_RESEND     { 0x55 };
static constexpr uint8_t AUDIO_RESEND     { 0x56 };
static constexpr uint8_t AUDIO_DATA       { 0x60 };
static constexpr uint8_t FIRSTAUDIO_DATA  { 0x60 | 0x80 };

// Size (in ms) of audio buffered in audio card
static constexpr std::chrono::milliseconds AUDIOCARD_BUFFER { 500ms };
// How frequently we may call ProcessAudio (via QTimer)
// ideally 20ms, but according to documentation
// anything lower than 50ms on windows, isn't reliable
static constexpr std::chrono::milliseconds AUDIO_BUFFER { 100ms };
// How often to ask the client for its clock
static constexpr std::chrono::milliseconds TIME_REQUEST_INTERVAL { 3s };
// How many clock measurements to choose from
static constexpr size_t MAX_CLOCK_SAMPLES { 8 };
static constexpr std::chrono::milliseconds MAX_TIME_RTT { 500ms };
static constexpr std::chrono::seconds CLOCK_SAMPLE_AGE { 30s };
static constexpr double MAX_CLOCK_RATE { 0.001 };
// Some clients expect the receiver to add this many frames (250ms) to the
// latency in SYNC packets. The value comes from Shairport Sync.
static constexpr int FIXED_LATENCY_FRAMES { 11025 };
// The oldest a SYNC packet may be before its NTP time is considered bogus
static constexpr std::chrono::milliseconds MAX_SYNC_AGE { 2s };
static constexpr std::chrono::milliseconds MAX_SYNC_FUTURE { 5ms };
// Bound both queued PCM and the largest plausible sender latency.
static constexpr std::chrono::seconds MAX_QUEUE_TIME { 10s };
static constexpr qsizetype MAX_QUEUE_PACKETS { 2048 };
static constexpr uint16_t MAX_RESEND_PACKETS { 512 };
static constexpr qsizetype MAX_RESEND_REQUESTS { 1024 };
static constexpr std::chrono::milliseconds RESEND_INTERVAL { 100ms };
static constexpr int MAX_RESEND_ATTEMPTS { 4 };
// How much audio to queue while waiting for the first SYNC packet. This is
// the normal latency of an AirPlay stream.
static constexpr std::chrono::milliseconds MAX_SYNC_WAIT { 2s };
// Skip audio or insert silence if playback is further out than this
static constexpr std::chrono::milliseconds MAX_SYNC_ERROR { 50ms };
// Start again instead if it is further out than this
static constexpr std::chrono::milliseconds MAX_REALIGN { 1s };
// The minimum time between doing so
static constexpr std::chrono::milliseconds REALIGN_INTERVAL { 10s };
// The latency of the sound card can be different each time that playback
// starts, so once it can be measured allow a single, more precise, adjustment.
static constexpr std::chrono::milliseconds START_SETTLE { 3s };
static constexpr std::chrono::milliseconds MAX_START_ERROR { 10ms };
// Time constant of the playback-error filter (about 64 ordinary packets).
// Arrival bursts must not change the effective filter bandwidth.
static constexpr std::chrono::milliseconds SYNC_ERROR_TIME { 512ms };
// Remove any playback error over about this many ms.
static constexpr double DRIFT_CORRECT_TIME { 30000.0 };
// How quickly, in ms, to learn the difference between the clocks. Four times
// the above is as fast as possible without oscillating.
static constexpr double DRIFT_LEARN_TIME { 4 * DRIFT_CORRECT_TIME };
// Never change the length of the audio by more than this (1000ppm).
static constexpr double MAX_DRIFT_RATE { 0.001 };
// How long to wait after starting or adjusting playback for the measured
// error to settle.
static constexpr std::chrono::milliseconds DRIFT_SETTLE { 3s };

// All timing is relative, so use a clock that never jumps when the
// system time is adjusted.
template <typename T>
static T clockNow()
{
    return std::chrono::duration_cast<T>(
        std::chrono::steady_clock::now().time_since_epoch());
}

class RaopNetStream
{
public:
    explicit RaopNetStream(QIODevice *device) : m_q(new QTextStream(device))
    {
        m_q->setEncoding(QStringConverter::Utf8);
    };
    ~RaopNetStream()
    {
        delete m_q;
    }
    RaopNetStream &operator<<(const QString &str)
    {
        LOG(VB_PLAYBACK, LOG_DEBUG,
            LOC + QString("Sending(%1): ").arg(str.length()) + str.trimmed());
        *m_q << str;
        return *this;
    };
    void flush() { m_q->flush(); }

private:
    QTextStream *m_q {nullptr};
};

MythRAOPConnection::MythRAOPConnection(QObject *parent, QTcpSocket *socket,
                                       QByteArray id, int port)
  : QObject(parent),
    m_socket(socket),
    m_hardwareId(std::move(id)),
    m_dataPort(port),
    m_cctx(EVP_CIPHER_CTX_new()),
    m_id(GetNotificationCenter()->Register(this))
{
#if OPENSSL_VERSION_NUMBER < 0x030000000L
    m_cipher = EVP_aes_128_cbc();
#else
    //NOLINTNEXTLINE(cppcoreguidelines-prefer-member-initializer)
    m_cipher = EVP_CIPHER_fetch(nullptr, "AES-128-CBC", nullptr);
#endif
}

MythRAOPConnection::~MythRAOPConnection()
{
    CleanUp();

    for (QTcpSocket *client : std::as_const(m_eventClients))
    {
        client->close();
        client->deleteLater();
    }
    m_eventClients.clear();

    if (m_eventServer)
    {
        m_eventServer->disconnect();
        m_eventServer->close();
        m_eventServer->deleteLater();
        m_eventServer = nullptr;
    }

    // delete main socket
    if (m_socket)
    {
        m_socket->disconnect();
        m_socket->close();
        m_socket->deleteLater();
        m_socket = nullptr;
    }

    if (m_textStream)
    {
        delete m_textStream;
        m_textStream = nullptr;
    }

    if (m_id > 0)
    {
        auto *nc = GetNotificationCenter();
        if (nc)
            nc->UnRegister(this, m_id);
    }

    EVP_CIPHER_CTX_free(m_cctx);
    m_cctx = nullptr;
#if OPENSSL_VERSION_NUMBER >= 0x030000000L
    EVP_CIPHER_free(m_cipher);
#endif
    m_cipher = nullptr;
}

void MythRAOPConnection::CleanUp(void)
{
    // delete audio timer
    StopAudioTimer();

    // stop and delete watchdog timer
    if (m_watchdogTimer)
    {
        m_watchdogTimer->stop();
        delete m_watchdogTimer;
        m_watchdogTimer = nullptr;
    }

    if (m_dequeueAudioTimer)
    {
        m_dequeueAudioTimer->stop();
        delete m_dequeueAudioTimer;
        m_dequeueAudioTimer = nullptr;
    }

    if (m_timeRequestTimer)
    {
        m_timeRequestTimer->stop();
        delete m_timeRequestTimer;
        m_timeRequestTimer = nullptr;
    }

    if (m_clientTimingSocket)
    {
        m_clientTimingSocket->disconnect();
        m_clientTimingSocket->close();
        delete m_clientTimingSocket;
        m_clientTimingSocket = nullptr;
    }

    // delete data socket
    if (m_dataSocket)
    {
        m_dataSocket->disconnect();
        m_dataSocket->close();
        m_dataSocket->deleteLater();
        m_dataSocket = nullptr;
    }

    // client control socket
    if (m_clientControlSocket)
    {
        m_clientControlSocket->disconnect();
        m_clientControlSocket->close();
        m_clientControlSocket->deleteLater();
        m_clientControlSocket = nullptr;
    }

    // close audio decoder
    DestroyDecoder();

    // free decoded audio buffer
    ResetAudio();

    // close audio device
    CloseAudioDevice();
    // Tell listeners we're done
    if (m_playbackStarted)
    {
        gCoreContext->emitTVPlaybackStopped();
    }
}

bool MythRAOPConnection::Init(void)
{
    // connect up the request socket
    m_textStream = new RaopNetStream(m_socket);
    if (!connect(m_socket, &QIODevice::readyRead, this, &MythRAOPConnection::readClient))
    {
        LOG(VB_PLAYBACK, LOG_ERR, LOC + "Failed to connect client socket signal.");
        return false;
    }

    // create the data socket
    m_dataSocket = new ServerPool();
    if (!connect(m_dataSocket, &ServerPool::newDatagram,
                 this,         &MythRAOPConnection::udpDataReady))
    {
        LOG(VB_PLAYBACK, LOG_ERR, LOC + "Failed to connect data socket signal.");
        return false;
    }

    // try a few ports in case the first is in use
    m_dataPort = m_dataSocket->tryBindingPort(m_dataPort, RAOP_PORT_RANGE);
    if (m_dataPort < 0)
    {
        LOG(VB_PLAYBACK, LOG_ERR, LOC + "Failed to bind to a port for data.");
        return false;
    }

    LOG(VB_PLAYBACK, LOG_INFO, LOC +
        QString("Bound to port %1 for incoming data").arg(m_dataPort));

    // load the private key
    if (!LoadKey())
        return false;

    // use internal volume control
    m_allowVolumeControl = gCoreContext->GetBoolSetting("MythControlsVolume", true);

    // start the watchdog timer to auto delete the client after a period of inactivity
    m_watchdogTimer = new QTimer();
    connect(m_watchdogTimer, &QTimer::timeout, this, &MythRAOPConnection::timeout);
    m_watchdogTimer->start(10s);

    m_dequeueAudioTimer = new QTimer();
    connect(m_dequeueAudioTimer, &QTimer::timeout, this, &MythRAOPConnection::ProcessAudio);

    m_timeRequestTimer = new QTimer();
    connect(m_timeRequestTimer, &QTimer::timeout, this, &MythRAOPConnection::SendTimeRequest);

    return true;
}

/**
 * Socket incoming data signal handler
 * use for audio, control and timing socket
 */
void MythRAOPConnection::udpDataReady(QByteArray buf, const QHostAddress& peer,
                                      quint16 /*port*/)
{
    if (m_peerAddress.isNull() || !peer.isEqual(m_peerAddress))
        return;

    if (buf.isEmpty())
    {
        LOG(VB_PLAYBACK, LOG_DEBUG, LOC + "Ignoring empty UDP datagram");
        return;
    }

    // restart the idle timer. Don't count the replies to our own periodic
    // timing requests as activity.
    bool isTiming = buf.size() > 1 &&
        (static_cast<uint8_t>(buf[1]) & ~0x80) == TIMING_RESPONSE;
    if (m_watchdogTimer && !isTiming)
        m_watchdogTimer->start(10s);

    uint8_t  type = 0;
    uint16_t seq = 0;
    uint32_t rtptime = 0;

    if (!GetPacketType(buf, type, seq, rtptime))
    {
        LOG(VB_PLAYBACK, LOG_DEBUG, LOC +
            QString("Packet doesn't start with valid Rtp Header (0x%1)")
            .arg((uint8_t)buf[0], 0, 16));
        return;
    }

    // Timing exchanges do not depend on the decoder or the audio device.
    if (type == TIMING_RESPONSE)
    {
        if (sender() == m_clientTimingSocket)
            ProcessTimeResponse(buf);
        return;
    }
    if (!m_audio || !m_codec || !m_codecContext)
        return;

    switch (type)
    {
        case SYNC:
        case FIRSTSYNC:
            ProcessSync(buf);
            ProcessAudio();
            return;

        case FIRSTAUDIO_DATA:
        case AUDIO_DATA:
        case AUDIO_RESEND:
            break;

        default:
            LOG(VB_PLAYBACK, LOG_DEBUG, LOC +
                QString("Packet type (0x%1) not handled")
                .arg(type, 0, 16));
            return;
    }

    auto timestamp = extendTimestamp(rtptime);
    // An old datagram from before RECORD/FLUSH must not establish the new
    // sequence or alter the RTP wrap reference.
    if (m_haveMinFrame && timestamp < m_minFrame)
        return;

    auto maxAhead = timeToFrames(MAX_QUEUE_TIME);
    if ((m_haveSync && timestamp > targetFrame(clockNow<std::chrono::microseconds>()) + maxAhead) ||
        (!m_haveSync && !m_audioQueue.isEmpty() &&
         std::abs(timestamp - m_audioQueue.firstKey()) > maxAhead))
        return;

    bool isResend = type == AUDIO_RESEND;
    // Negative if this packet is older than one already received.
    auto missed = m_haveNextSequence ? static_cast<int16_t>(seq - m_nextSequence) : 0;
    if (!isResend && (!m_haveNextSequence || missed >= 0))
    {
        m_nextSequence = seq + 1;
        m_haveNextSequence = true;
    }

    // Once later audio has been sent to the sound card it's too late, even if
    // that audio hasn't been heard yet.
    if ((m_haveSync && timestamp < m_syncFrame) ||
        (m_audioStarted && timestamp < m_lastSubmittedFrame))
    {
        LOG(VB_PLAYBACK, LOG_DEBUG, LOC +
            QString("Received packet %1 too late, ignoring")
            .arg(seq));
        m_resends.remove(seq);
        return;
    }
    if (m_audioQueue.contains(timestamp))
    {
        LOG(VB_PLAYBACK, LOG_DEBUG, LOC +
            QString("Received duplicate packet %1, ignoring").arg(seq));
        return;
    }
    if (m_audioQueue.size() >= MAX_QUEUE_PACKETS)
        return;
    noteRtpFrame(timestamp);

    // regular data packet
    if (!isResend)
    {
        if (missed > 0)
            SendResendRequest(timestamp, seq - missed, seq);
        m_streamingStarted = true;
    }

    if (!m_streamingStarted)
        return;

    // Check that the audio packet is valid, do so by decoding it. If an error
    // occurs, ask to resend it
    AudioPacket frames { .seq=seq, .samples={} };
    if (!decodeAudioPacket(type, buf, frames.samples))
    {
        LOG(VB_PLAYBACK, LOG_ERR, LOC + "Error decoding audio");
        // The request API takes the timestamp of the packet following
        // the gap. Keep any existing pending request and its retry count.
        SendResendRequest(timestamp + m_framesPerPacket, seq, seq+1);
        m_dequeueAudioTimer->start(AUDIO_BUFFER);
        return;
    }
    m_resends.remove(seq);
    m_audioQueue[timestamp] = std::move(frames);
    ProcessAudio();
}

/**
 * NeedsFixedLatency:
 * iTunes, and some versions of AirPlay, leave the fixed part of the receiver's
 * latency out of their SYNC packets and expect the receiver to add it. These
 * are the same tests that Shairport Sync uses to recognize them.
 * \param flags The second pair of bytes in the SYNC packet.  This is 7 for
 *              iTunes and 4 for AirPlay.
 */
bool MythRAOPConnection::NeedsFixedLatency(uint16_t flags) const
{
    return flags == 7 ||
        (m_airPlayVersion > 0 && (m_airPlayVersion <= 353 || m_airPlayVersion >= 371));
}

void MythRAOPConnection::ProcessSync(const QByteArray &buf)
{
    auto arrival = clockNow<std::chrono::microseconds>();
    if (static_cast<size_t>(buf.size()) < SYNC_PACKET_SIZE)
        return;

    const char *req = buf.constData();
    auto flags = qFromBigEndian<uint16_t>(req + 2);
    auto current = qFromBigEndian<uint32_t>(req + 4);
    auto next = qFromBigEndian<uint32_t>(req + 16);
    // Subtract in the 32-bit RTP domain before extending the timestamps.
    int64_t senderLatency = next - current;
    int64_t latency = senderLatency +
        (NeedsFixedLatency(flags) ? FIXED_LATENCY_FRAMES : 0);
    if (latency > timeToFrames(MAX_QUEUE_TIME))
        return;
    int64_t nextFrame = extendTimestamp(next);
    int64_t syncFrame = nextFrame - latency;
    auto sec = qFromBigEndian<uint32_t>(req + 8);
    auto ticks = qFromBigEndian<uint32_t>(req + 12);
    bool haveRemote = sec != 0 || ticks != 0;
    auto remote = NTPToLocal(sec, ticks);
    if (m_haveRemoteSync && (!haveRemote || remote <= m_lastSyncRemote))
        return; // duplicate or reordered SYNC

    auto sent = arrival;
    bool mapped = false;
    if (haveRemote && !m_clockSamples.isEmpty() &&
        arrival - m_clockSamples.last().measured < CLOCK_SAMPLE_AGE)
    {
        auto candidate = ClientTimeToLocal(remote);
        if (candidate > arrival + MAX_SYNC_FUTURE || arrival - candidate > MAX_SYNC_AGE)
        {
            // Never undo a valid reference by accepting an implausible
            // mapped timestamp as though it had been sent on arrival.
            // Also ignore a packet sent before the last FLUSH.
            if (m_haveRealSync ||
                (m_haveRemoteSync && candidate < m_flushTime - m_networkLatency - 10ms))
                return;
        }
        else
        {
            sent = candidate;
            mapped = true;
        }
    }
    else if (m_haveRealSync && m_haveRemoteSync && haveRemote)
    {
        // Hold over the last anchor if the timing socket stops responding.
        auto remoteElapsed = (remote - m_lastSyncRemote).count();
        auto candidate = m_timeLastSync + std::chrono::microseconds(
            std::llround(remoteElapsed / (1.0 + m_clockRate)));
        if (candidate <= arrival + MAX_SYNC_FUTURE && arrival - candidate <= MAX_SYNC_AGE)
        {
            sent = candidate;
            mapped = true;
        }
    }
    if (m_haveRealSync && sent <= m_timeLastSync)
        return;
    // Sent before the last FLUSH, but not processed until after it.
    if (mapped && sent < m_flushTime - m_networkLatency - 10ms)
        return;

    bool discontinuity = m_haveRealSync &&
        std::abs(syncFrame - targetFrame(sent)) > timeToFrames(MAX_QUEUE_TIME);
    // The RECORD/FLUSH fence rejects old UDP packets, but must not prevent
    // recovery from a new, independently timed RTP epoch.
    if (m_haveMinFrame && nextFrame < m_minFrame &&
        !(discontinuity && mapped))
        return;

    // A real SYNC supersedes an artificial startup reference immediately.
    if (m_haveSync && !m_haveRealSync)
    {
        m_audioStarted = false;
        m_realign = 0ms;
    }
    else if (discontinuity)
    {
        LOG(VB_PLAYBACK, LOG_WARNING, LOC + "RTP discontinuity, resetting audio");
        ResetAudio();
        m_streamingStarted = false;
        m_haveNextSequence = false;
        m_haveMinFrame = false;
        m_haveRtpFrame = false;
        m_rtpRate = 0.0;
    }
    else if (m_haveRealSync && m_haveRemoteSync && haveRemote)
    {
        // Estimate the RTP frequency relative to the client's NTP clock.
        // Using remote intervals avoids measuring network-arrival jitter.
        auto elapsed = remote - m_lastSyncRemote;
        if (elapsed >= 500ms && elapsed <= MAX_QUEUE_TIME)
        {
            double nominal = elapsed.count() * (m_frameRate / 1000000.0);
            double rate = ((syncFrame - m_syncFrame) / nominal) - 1.0;
            if (std::abs(rate) <= MAX_CLOCK_RATE)
                m_rtpRate += (rate - m_rtpRate) / 4.0;
        }
    }

    noteRtpFrame(nextFrame);
    m_syncFrame = syncFrame;
    m_bufferFrames = latency;
    m_timeLastSync = sent;
    m_haveSync = m_haveRealSync = true;
    m_haveRemoteSync = haveRemote;
    m_lastSyncRemote = remote;

    if (static_cast<int32_t>(current - m_progressStart) > 0)
    {
        m_progressCurrent = next;
        SendNotification(true);
    }

    LOG(VB_PLAYBACK, LOG_DEBUG, LOC +
        QString("SYNC flags=%1 cur:%2 next:%3 sender latency=%4 added=%5 frames age=%6us")
        .arg(flags).arg(syncFrame).arg(nextFrame).arg(senderLatency)
        .arg(latency - senderLatency).arg((arrival - sent).count()));
    LOG(VB_PLAYBACK, LOG_DEBUG, LOC +
        QString("Queue=%1 packets card=%2ms sync error=%3ms")
        .arg(m_audioQueue.size()).arg(m_audio->GetAudioBufferedTime().count())
        .arg(m_syncError, 0, 'f', 1));
}

/**
 * Track missing sequence numbers and estimated source-frame positions.
 * The timestamp is that of the first packet after the gap.
 */
void MythRAOPConnection::SendResendRequest(int64_t timestamp,
                                           uint16_t expected, uint16_t got)
{
    auto missed = static_cast<uint16_t>(got - expected);
    if (missed == 0 || missed > INT16_MAX)
        return;
    // A discontinuity is not a request to retransmit the entire stream.
    missed = std::min(missed, MAX_RESEND_PACKETS);
    expected = got - missed;

    for (uint16_t i = 0; i < missed; ++i)
    {
        if (m_resends.size() >= MAX_RESEND_REQUESTS)
            break;
        auto sequence = static_cast<uint16_t>(expected + i);
        auto frame = timestamp - (static_cast<int64_t>(missed - i) * m_framesPerPacket);
        if ((m_haveMinFrame && frame < m_minFrame) ||
            (m_audioStarted && frame < m_lastSubmittedFrame))
            continue;
        if (!m_resends.contains(sequence))
            m_resends.insert(sequence, { .frame=frame });
    }
    RetryResendRequests();
}

void MythRAOPConnection::TransmitResendRequest(uint16_t first, uint16_t count)
{
    if (!m_clientControlSocket)
        return;
    std::array<uint8_t,8> req { 0x80, RANGE_RESEND | 0x80};
    qToBigEndian<uint16_t>(m_seqNum++, req.data() + 2);
    qToBigEndian<uint16_t>(first, req.data() + 4);
    qToBigEndian<uint16_t>(count, req.data() + 6);
    if (m_clientControlSocket->writeDatagram(reinterpret_cast<const char *>(req.data()),
                                             req.size(), m_peerAddress, m_clientControlPort) !=
        static_cast<qint64>(req.size()))
        LOG(VB_PLAYBACK, LOG_DEBUG, LOC + "Failed to send resend request");
}

void MythRAOPConnection::RetryResendRequests(void)
{
    if (m_resends.isEmpty() || !m_clientControlSocket)
        return;
    auto now = clockNow<std::chrono::microseconds>();

    // A retransmission must still be useful. Once the output ring contains
    // later audio, a missing packet can no longer be inserted into it.
    m_resends.removeIf([this, now](auto it) {
        auto frame = it.value().frame;
        return (m_haveMinFrame && frame < m_minFrame) ||
               (m_audioStarted && frame < m_lastSubmittedFrame) ||
               (m_haveSync && frame + m_framesPerPacket <= targetFrame(now));
    });

    // Coalesce adjacent sequence numbers; split at rollover rather than
    // requesting a large unsigned range. Count failed sends as attempts too.
    auto ready = [now](const ResendRequest &request) {
        return request.attempts < MAX_RESEND_ATTEMPTS &&
               (request.attempts == 0 || now - request.lastRequest >= RESEND_INTERVAL);
    };
    auto it = m_resends.begin();
    while (it != m_resends.end())
    {
        if (!ready(it.value()))
        {
            ++it;
            continue;
        }
        uint16_t first = it.key();
        uint16_t count = 0;
        while (it != m_resends.end() &&
               static_cast<unsigned>(it.key()) == static_cast<unsigned>(first) + count &&
               count < MAX_RESEND_PACKETS && ready(it.value()))
        {
            it.value().lastRequest = now;
            ++it.value().attempts;
            ++count;
            ++it;
        }
        TransmitResendRequest(first, count);
    }
}

/**
 * SendTimeRequest:
 * Send a time request to the RAOP client.
 */
void MythRAOPConnection::SendTimeRequest(void)
{
    if (!m_clientTimingSocket) // should never happen
        return;

    uint32_t ntpSec {0};
    uint32_t ntpTicks {0};
    auto usecs = clockNow<std::chrono::microseconds>();
    microsecondsToNTP(usecs, ntpSec, ntpTicks);

    std::array<uint8_t,32> req {
        0x80, TIMING_REQUEST | 0x80,
        // this is always 0x00 0x07 according to http://blog.technologeek.org/airtunes-v2
        // no other value works
        0x00, 0x07,
    };
    qToBigEndian<uint32_t>(ntpSec, req.data() + 24);
    qToBigEndian<uint32_t>(ntpTicks, req.data() + 28);

    m_timeRequestPending = false;

    if (m_clientTimingSocket->writeDatagram((char *)req.data(), req.size(), m_peerAddress,
                                            m_clientTimingPort) != (qint64)req.size())
    {
        LOG(VB_PLAYBACK, LOG_ERR, LOC + "Failed to send resend time request.");
        return;
    }
    m_timeRequestStamp = (static_cast<uint64_t>(ntpSec) << 32) | ntpTicks;
    m_timeRequestSent = usecs;
    m_timeRequestPending = true;
    LOG(VB_PLAYBACK, LOG_DEBUG, LOC +
        QString("Requesting master time (Local %1.%2)")
        .arg(ntpSec,8,16,QChar('0')).arg(ntpTicks,8,16,QChar('0')));
}

/**
 * ProcessTimeResponse:
 * Calculate the network latency, and the offset between the client's clock
 * and ours. The latency is half the time elapsed between the request and the
 * response. Any delay in the network makes the offset less accurate, so use
 * the recent response that had the shortest round trip.
 */
void MythRAOPConnection::ProcessTimeResponse(const QByteArray &buf)
{
    auto time4 = clockNow<std::chrono::microseconds>();
    if (static_cast<size_t>(buf.size()) < TIMING_PACKET_SIZE ||
        !m_timeRequestPending ||
        qFromBigEndian<uint64_t>(buf.constData() + 8) != m_timeRequestStamp)
        return;

    auto time1 = m_timeRequestSent;
    m_timeRequestPending = false;
    auto roundTrip = time4 - time1;
    if (roundTrip < 0us || roundTrip > MAX_TIME_RTT)
        return;

    const char *req = buf.constData();
    auto receiveSec    = qFromBigEndian<uint32_t>(req + 16);
    auto receiveTicks  = qFromBigEndian<uint32_t>(req + 20);
    auto transmitSec   = qFromBigEndian<uint32_t>(req + 24);
    auto transmitTicks = qFromBigEndian<uint32_t>(req + 28);
    if (transmitSec == 0 && transmitTicks == 0)
        return;
    auto time2 = NTPToLocal(receiveSec, receiveTicks);
    auto time3 = NTPToLocal(transmitSec, transmitTicks);
    if (receiveSec == 0 && receiveTicks == 0)
        time2 = time3; // compatibility with senders omitting the receive time
    if (time3 < time2 || time3 - time2 > roundTrip)
        return;

    auto latency = (roundTrip - (time3 - time2)) / 2;
    auto skew = ((time2 - time1) + (time3 - time4)) / 2;
    auto measured = time1 + roundTrip / 2;

    const bool hadClockModel = !m_clockSamples.isEmpty();
    m_clockSamples.removeIf([measured](const ClockSample &sample) {
        return measured - sample.measured > CLOCK_SAMPLE_AGE;
    });
    // A client clock step makes earlier offset/rate measurements stale.
    auto predicted = m_clockSkew + std::chrono::microseconds(
        static_cast<int64_t>((measured - m_clockReference).count() * m_clockRate));
    // If all samples expired during an outage, the previous model still
    // provides the reference for detecting a step. Allow for the uncertainty
    // of both timing exchanges when the new path has a larger delay.
    auto stepThreshold = std::max(100000us, latency + m_networkLatency + 10ms);
    if (hadClockModel &&
        (m_clockSamples.isEmpty() || latency < m_networkLatency + 10ms) &&
        std::chrono::abs(skew - predicted) > stepThreshold)
    {
        m_clockSamples.clear();
        m_clockRate = 0.0;
        m_rtpRate = 0.0;
        m_haveRemoteSync = false;
    }
    m_clockSamples.append({ .latency=latency, .skew=skew, .measured=measured });
    if (static_cast<size_t>(m_clockSamples.size()) > MAX_CLOCK_SAMPLES)
        m_clockSamples.removeFirst();

    // Prefer the newest measurement when RTTs are identical.
    const ClockSample *best = &m_clockSamples.last();
    for (const auto &sample : std::as_const(m_clockSamples))
        if (sample.latency <= best->latency)
            best = &sample;

    // Estimate client/local frequency difference from low-delay samples.
    // Work with relative values so a large difference in epochs is harmless.
    double sumX = 0.0;
    double sumY = 0.0;
    double sumXX = 0.0;
    double sumXY = 0.0;
    int count = 0;
    auto first = measured;
    auto last = best->measured;
    for (const auto &sample : std::as_const(m_clockSamples))
    {
        if (sample.latency > best->latency + 1ms)
            continue;
        double x = (sample.measured - best->measured).count();
        double y = (sample.skew - best->skew).count();
        sumX += x;
        sumY += y;
        sumXX += x * x;
        sumXY += x * y;
        first = std::min(first, sample.measured);
        last = std::max(last, sample.measured);
        ++count;
    }
    double denominator = (count * sumXX) - (sumX * sumX);
    if (count >= 3 && last - first >= 6s && denominator > 0.0)
    {
        double rate = ((count * sumXY) - (sumX * sumY)) / denominator;
        if (std::abs(rate) <= MAX_CLOCK_RATE)
            m_clockRate = (m_clockRate + rate) / 2.0;
    }

    m_networkLatency = best->latency;
    m_clockSkew = best->skew;
    m_clockReference = best->measured;

    // The last SYNC packet must agree with the new clock model. Otherwise the
    // client's clock was changed, and new SYNC packets may look like old ones.
    if (m_haveRemoteSync &&
        std::chrono::abs(ClientTimeToLocal(m_lastSyncRemote) - m_timeLastSync) > MAX_SYNC_AGE)
    {
        m_clockRate = 0.0;
        m_rtpRate = 0.0;
        m_haveRemoteSync = false;
    }

    LOG(VB_PLAYBACK, LOG_DEBUG, LOC +
        QString("Network latency: %1us clock skew: %2us rate: %3ppm")
        .arg(m_networkLatency.count()).arg(m_clockSkew.count())
        .arg(m_clockRate * 1000000.0, 0, 'f', 1));
}

std::chrono::microseconds MythRAOPConnection::ClientTimeToLocal(
    std::chrono::microseconds remote) const
{
    // remote = local + skew + rate * (local - reference)
    double difference = (remote - m_clockSkew - m_clockReference).count();
    return m_clockReference + std::chrono::microseconds(
        static_cast<int64_t>(std::llround(difference / (1.0 + m_clockRate))));
}

// Timestamps in Airplay packets are stored using the format designed
// for NTP: a 32-bit seconds field and a 32-bit fractional seconds
// field, based on a zero value meaning January 1st 1900. This
// constant handles the conversion between that epoch base, and the
// unix epoch base time of January 1st, 1970.
static constexpr int64_t CLOCK_EPOCH {0x83aa7e80};
std::chrono::microseconds MythRAOPConnection::NTPToLocal(uint32_t sec, uint32_t ticks)
{
    return std::chrono::microseconds(((static_cast<int64_t>(sec) - CLOCK_EPOCH) * 1000000LL) +
                                     ((static_cast<int64_t>(ticks) * 1000000LL) >> 32));
}
void MythRAOPConnection::microsecondsToNTP(std::chrono::microseconds usec,
                                           uint32_t &ntpSec, uint32_t &ntpTicks)
{
    ntpSec = duration_cast<std::chrono::seconds>(usec).count() + CLOCK_EPOCH;
    ntpTicks = ((usec % 1s).count() << 32) / 1000000;
}
void MythRAOPConnection::timevalToNTP(timeval t, uint32_t &ntpSec, uint32_t &ntpTicks)
{
    auto micros = durationFromTimeval<std::chrono::microseconds>(t);
    microsecondsToNTP(micros, ntpSec, ntpTicks);
}


///
/// \param buf       A pointer to the received data.
/// \param type      The type of this packet.
/// \param seq       The sequence number of this packet. This value is not
///                  always set.
/// \param timestamp The frame number of the first frame in this
///                  packet.  NOT milliseconds. This value is not
///                  always set.
/// \returns true if the packet header was successfully parsed.
bool MythRAOPConnection::GetPacketType(const QByteArray &buf, uint8_t &type,
                                       uint16_t &seq, uint32_t &timestamp)
{
    // All RAOP packets start with | 0x80/0x90 (first sync) | PACKET_TYPE |
    if (buf.size() < 2)
        return false;

    if ((uint8_t)buf[0] != 0x80 && (uint8_t)buf[0] != 0x90)
    {
        return false;
    }

    type = buf[1];
    // Is it first sync packet?
    if ((uint8_t)buf[0] == 0x90 && type == FIRSTSYNC)
    {
        return true;
    }
    if (type != FIRSTAUDIO_DATA)
    {
        type &= ~0x80;
    }

    if (type != AUDIO_DATA && type != FIRSTAUDIO_DATA && type != AUDIO_RESEND)
        return true;

    // Audio packets have a 12-byte RTP header; resend packets add four bytes.
    if (buf.size() < (type == AUDIO_RESEND ? 16 : 12))
        return false;

    const char *ptr = buf.constData();
    if (type == AUDIO_RESEND)
    {
        ptr += 4;
    }
    seq = qFromBigEndian<uint16_t>(ptr + 2);
    timestamp = qFromBigEndian<uint32_t>(ptr + 4);
    return true;
}

// Audio decode / playback related routines

bool MythRAOPConnection::decodeAudioPacket(uint8_t type, const QByteArray &buf,
                                               std::vector<int16_t> &samples)
{
    int header = (type == AUDIO_RESEND) ? 16 : 12;
    if (buf.size() <= header || buf.size() - header > static_cast<qsizetype>(MAX_PAYLOAD_SIZE))
        return false;
    const char *data = buf.constData() + header;
    int len = buf.size() - header;

    std::array<uint8_t,MAX_PACKET_SIZE> decrypted {};
    if (m_sessionKey.empty() && m_aesIV.isEmpty())
    {
        std::copy(data, data + len, decrypted.data());
    }
    else
    {
        if (!m_cctx || !m_cipher || m_sessionKey.size() != 16 || m_aesIV.size() != 16)
            return false;

        int aeslen = len & ~0xf;
        int outlen1 = 0;
        int outlen2 = 0;
        EVP_CIPHER_CTX_reset(m_cctx);
        if (
#if OPENSSL_VERSION_NUMBER < 0x030000000L
            EVP_DecryptInit_ex(m_cctx, m_cipher, nullptr, m_sessionKey.data(),
                               reinterpret_cast<const uint8_t *>(m_aesIV.constData()))
#else
            EVP_DecryptInit_ex2(m_cctx, m_cipher, m_sessionKey.data(),
                                reinterpret_cast<const uint8_t *>(m_aesIV.constData()),
                                nullptr)
#endif
            != 1 ||
            EVP_CIPHER_CTX_set_padding(m_cctx, 0) != 1 ||
            EVP_DecryptUpdate(m_cctx, decrypted.data(), &outlen1,
                              reinterpret_cast<const uint8_t *>(data), aeslen) != 1 ||
            EVP_DecryptFinal_ex(m_cctx, decrypted.data() + outlen1, &outlen2) != 1 ||
            outlen1 + outlen2 != aeslen)
            return false;

        // AirTunes encrypts complete AES blocks only.
        std::copy(data + aeslen, data + len, decrypted.data() + aeslen);
    }

    // ALAC packets are independent. Submit this packet and consume its
    // output until EAGAIN, rather than using the receive-before-send wrapper
    // and draining/resetting the codec after every packet.
    AVPacket *packet = av_packet_alloc();
    AVFrame *frame = av_frame_alloc();
    if (!packet || !frame)
    {
        av_packet_free(&packet);
        av_frame_free(&frame);
        return false;
    }
    packet->data = decrypted.data();
    packet->size = len;

    int ret = avcodec_send_packet(m_codecContext, packet);
    if (ret == 0)
    {
        ret = avcodec_receive_frame(m_codecContext, frame);
        while (ret == 0)
        {
            if (frame->ch_layout.nb_channels != m_channels ||
                frame->nb_samples <= 0 ||
                frame->nb_samples > m_framesPerPacket ||
                (samples.size() / m_channels) + frame->nb_samples >
                    static_cast<size_t>(m_framesPerPacket) ||
                (frame->format != AV_SAMPLE_FMT_S16P && frame->format != AV_SAMPLE_FMT_S16))
            {
                ret = AVERROR_INVALIDDATA;
                break;
            }
            size_t offset = samples.size();
            samples.resize(offset + (static_cast<size_t>(frame->nb_samples) * m_channels));
            if (frame->format == AV_SAMPLE_FMT_S16P)
            {
                for (int ch = 0; ch < m_channels; ++ch)
                {
                    const auto *src = reinterpret_cast<const int16_t *>(frame->extended_data[ch]);
                    for (int i = 0; i < frame->nb_samples; ++i)
                        samples[offset + (static_cast<size_t>(i) * m_channels) + ch] = src[i];
                }
            }
            else
            {
                memcpy(samples.data() + offset, frame->extended_data[0],
                       (samples.size() - offset) * sizeof(int16_t));
            }
            av_frame_unref(frame);
            ret = avcodec_receive_frame(m_codecContext, frame);
        }
    }
    av_packet_free(&packet);
    av_frame_free(&frame);

    if (ret != AVERROR(EAGAIN) || samples.empty())
    {
        // On a failed send/receive discard any partial result and restore
        // the decoder to a known state for the retransmission.
        avcodec_flush_buffers(m_codecContext);
        samples.clear();
        return false;
    }
    return true;
}

void MythRAOPConnection::ProcessAudio()
{
    if (!m_streamingStarted || !m_audio)
        return;

    // Keep retrying due audio and missing packets when incoming traffic stops.
    m_dequeueAudioTimer->start(AUDIO_BUFFER);
    RetryResendRequests();

    auto now = clockNow<std::chrono::microseconds>();
    auto deviceLatency = std::clamp(m_cardLatency, 0ms, AUDIOCARD_BUFFER);
    auto ahead = std::max(AUDIOCARD_BUFFER, deviceLatency + AUDIO_BUFFER);
    if (m_bufferFrames > 0)
        ahead = std::min(ahead, std::max(deviceLatency + AUDIO_BUFFER,
                                        framesToMs(m_bufferFrames * 2 / 3)));
    int64_t aheadFrames = timeToFrames(ahead);
    int64_t maxGap = timeToFrames(MAX_REALIGN);

    if (!m_haveSync)
    {
        if (m_audioQueue.isEmpty() ||
            m_audioQueue.lastKey() - m_audioQueue.firstKey() + m_framesPerPacket <
                timeToFrames(MAX_SYNC_WAIT))
            return;
        LOG(VB_PLAYBACK, LOG_WARNING, LOC +
            "No SYNC packet received, starting playback without one.");
        // Start with lead-in time, not by declaring the first packet overdue.
        m_syncFrame = m_audioQueue.firstKey() - aheadFrames;
        m_timeLastSync = now;
        m_haveSync = true;
        m_haveRealSync = false;
    }

    if (m_audio->IsPaused())
        m_audio->Pause(false);

    int64_t target = targetFrame(clockNow<std::chrono::microseconds>());
    auto buffered = m_audioStarted ? m_audio->GetAudioBufferedTime() : 0ms;
    CheckSync(target, buffered);
    int64_t bufferedFrames = m_audioStarted ? timeToFrames(buffered) : 0;

    bool discarded = false;
    while (!m_audioQueue.isEmpty())
    {
        // Packets are removed once handled, so the next is always first.
        auto it = m_audioQueue.begin();
        int64_t timestamp = it.key();
        if (timestamp > target + aheadFrames)
            break;
        AudioPacket &packet = it.value();
        int sourceFrames = static_cast<int>(packet.samples.size() / m_channels);

        if (m_audioStarted && timestamp < m_lastSubmittedFrame)
        {
            m_resends.remove(packet.seq);
            m_audioQueue.remove(timestamp);
            continue;
        }

        int64_t gap = m_audioStarted ? timestamp - m_lastSubmittedFrame : 0;
        if (m_audioStarted && (gap > maxGap || timestamp < target - maxGap))
        {
            // Do not allocate huge silence or submit an arbitrarily old
            // backlog after a stall or timestamp discontinuity.
            m_audioStarted = false;
            m_realign = 0ms;
            bufferedFrames = 0;
            discarded = false;
        }

        if (!m_audioStarted && !discarded)
        {
            m_audio->Discard();
            discarded = true;
            // Discard may have waited for a device write to finish.
            target = targetFrame(clockNow<std::chrono::microseconds>());
        }

        int64_t silence = m_audioStarted ?
            gap + timeToFrames(m_realign) :
            timestamp - target - timeToFrames(deviceLatency);
        if (silence < 0)
        {
            m_resends.remove(packet.seq);
            m_audioQueue.remove(timestamp);
            continue;
        }
        if (silence > maxGap)
        {
            m_audioStarted = false;
            m_realign = 0ms;
            bufferedFrames = 0;
            discarded = false;
            // Re-evaluate the same packet without the previous audio tail.
            continue;
        }

        // Apply correction to a temporary copy. A full output ring must not
        // permanently change the queued source PCM or consume the drift state.
        double previousRate = m_driftRate;
        double previousAccumulator = m_driftAccumulator;
        int correction = m_audioStarted && m_realign == 0ms && sourceFrames >= 4 ?
            DriftCorrection(sourceFrames) : 0;
        std::vector<int16_t> adjusted;
        auto *samples = &packet.samples;
        if (silence != 0 || correction != 0)
        {
            adjusted = packet.samples;
            if (correction != 0)
                AdjustFrames(adjusted, correction);
            adjusted.insert(adjusted.begin(), static_cast<size_t>(silence) * m_channels, 0);
            samples = &adjusted;
        }

        auto outputFrames = static_cast<int64_t>(samples->size() / m_channels);
        // Ordinary submissions are limited to the desired lead, even after
        // a stall. Allow bounded extra space for explicit gap correction.
        int64_t budget = aheadFrames + m_framesPerPacket;
        if (silence != 0 && m_audioStarted)
            budget += maxGap;
        if (m_audioStarted && bufferedFrames + outputFrames > budget)
        {
            m_driftRate = previousRate;
            m_driftAccumulator = previousAccumulator;
            break;
        }

        // Silence and audio are one AddData call so a rejected packet never
        // leaves orphaned silence in the output ring.
        if (!m_audio->AddData(samples->data(),
                              static_cast<int>(samples->size() * sizeof(int16_t)),
                              framesToMs(timestamp - silence),
                              static_cast<int>(outputFrames)))
        {
            m_driftRate = previousRate;
            m_driftAccumulator = previousAccumulator;
            break; // no source frames committed; retry this packet
        }

        if (!m_audioStarted)
        {
            m_audioStarted = true;
            m_checkStart = true;
            m_alignTime = clockNow<std::chrono::milliseconds>();
            m_lastErrorSample = 0us;
            m_syncError = 0.0;
        }
        else if (m_realign != 0ms)
        {
            // Start the settling/holdoff periods when the output accepted the
            // correction, not when it was requested.
            m_alignTime = clockNow<std::chrono::milliseconds>();
            m_lastErrorSample = 0us;
            m_syncError = 0.0;
        }
        else if (m_lastSequence != packet.seq)
        {
            LOG(VB_PLAYBACK, LOG_DEBUG, LOC +
                QString("Audio discontinuity: played %1 expected %2")
                .arg(packet.seq).arg(m_lastSequence));
        }
        m_realign = 0ms;
        m_lastSequence = packet.seq + 1;
        m_lastSubmittedFrame = timestamp + sourceFrames;
        bufferedFrames += outputFrames;
        m_resends.remove(packet.seq);
        m_audioQueue.remove(timestamp);
    }
    // Remove any remaining requests which became useless during submission.
    RetryResendRequests();
}

/**
 * CheckSync:
 * Measure how far playback is from where it should be, and arrange for
 * ProcessAudio to correct it if necessary.
 * \param target The timestamp of the audio that should be playing now.
 */
void MythRAOPConnection::CheckSync(int64_t target, std::chrono::milliseconds buffered)
{
    if (!m_audioStarted)
        return;

    // The buffered time may never reach zero after an underrun. Some backends
    // only play whole fragments, and some devices, such as PipeWire, always
    // report a small delay. Also check whether all of the audio that was sent
    // should have finished playing by now.
    if (buffered <= 0ms || target >= m_lastSubmittedFrame)
    {
        LOG(VB_PLAYBACK, LOG_DEBUG, LOC + "Audio card ran dry, restarting");
        m_audioStarted = false;
        m_realign = 0ms;
        return;
    }

    // The position reported by the sound card moves in steps, so average it
    // over elapsed time, not the number of datagrams received.
    auto played = m_audio->GetAudiotime();
    if (played == 0ms)
        return;
    auto now = clockNow<std::chrono::microseconds>();
    auto error = played - framesToMs(target);
    if (m_lastErrorSample == 0us)
    {
        m_syncError = error.count();
    }
    else
    {
        double dt = (now - m_lastErrorSample).count();
        double tau = std::chrono::duration_cast<std::chrono::microseconds>(SYNC_ERROR_TIME).count();
        double alpha = -std::expm1(-dt / tau);
        m_syncError += alpha * (error.count() - m_syncError);
    }
    m_lastErrorSample = now;

    // A discontinuity must not wait for the normal realignment holdoff.
    // Ignore invalid/uninitialised audio clocks (handled above).
    if (std::chrono::abs(error) > MAX_REALIGN &&
        std::abs(m_syncError) > MAX_REALIGN.count() &&
        (error > 0ms) == (m_syncError > 0.0))
    {
        m_audioStarted = false;
        m_realign = 0ms;
        return;
    }

    // Wait for a correction to be successfully submitted and heard.
    auto holdoff = m_checkStart ? START_SETTLE : REALIGN_INTERVAL;
    if (m_realign != 0ms ||
        clockNow<std::chrono::milliseconds>() - m_alignTime < holdoff)
        return;

    auto maxError = m_checkStart ? MAX_START_ERROR : MAX_SYNC_ERROR;
    m_checkStart = false;
    if (std::abs(m_syncError) < maxError.count() ||
        std::chrono::abs(error) < maxError ||
        (error > 0ms) != (m_syncError > 0.0) ||
        std::abs(m_syncError) > MAX_REALIGN.count())
        return;

    // A single device-clock reading can be noisy. Correct the sustained
    // error, not the latest instantaneous deviation.
    m_realign = std::chrono::milliseconds(std::llround(m_syncError));
    LOG(VB_PLAYBACK, LOG_INFO, LOC + QString("Playback is %1ms %2, adjusting")
        .arg(std::chrono::abs(m_realign).count()).arg(m_realign > 0ms ? "early" : "late"));
}

/**
 * DriftCorrection:
 * The client's clock and the sound card's clock never run at exactly the same
 * rate. Decide whether the next packet needs to be changed to compensate.
 * This is a proportional-integral controller. The proportional part removes
 * the current error. The integral part learns the difference between the
 * clocks, so that no error is needed to keep correcting it.
 * \returns The signed number of frames to add to the packet.
 */
int MythRAOPConnection::DriftCorrection(int sourceFrames)
{
    double rate = m_driftRate;

    // While the measured error settles, only use what has been learned.
    if (clockNow<std::chrono::milliseconds>() - m_alignTime >= DRIFT_SETTLE)
    {
        double wanted = m_driftRate + (m_syncError / DRIFT_CORRECT_TIME);
        rate = std::clamp(wanted, -MAX_DRIFT_RATE, MAX_DRIFT_RATE);
        // A large error comes from something like a stall, not from drift, so
        // don't learn from it.
        if (std::abs(wanted) < MAX_DRIFT_RATE)
        {
            double packetTime = 1000.0 * sourceFrames / m_frameRate;
            m_driftRate += (m_syncError / DRIFT_CORRECT_TIME) *
                (packetTime / DRIFT_LEARN_TIME);
        }
    }

    // Positive means that playback is early, so audio needs to be added.
    m_driftAccumulator += rate * sourceFrames;
    int correction = static_cast<int>(m_driftAccumulator);
    m_driftAccumulator -= correction;
    return correction;
}

/**
 * AdjustFrames:
 * Add or remove one frame in the middle of a block of 16-bit audio. The
 * frame at that point is the average of its neighbors to hide the join.
 * \param data       The interleaved PCM samples to change.
 * \param correction The signed number of frames to add.
 */
void MythRAOPConnection::AdjustFrames(std::vector<int16_t> &data, int correction) const
{
    size_t frames = data.size() / m_channels;
    if (frames < 4 || correction == 0)
        return;

    int count = std::abs(correction);
    for (int n = 0; n < count; ++n)
    {
        // At ordinary AirTunes packet sizes count is at most one.
        // Spread multiple corrections through larger packets.
        size_t middle = ((frames * (n + 1)) / (count + 1)) * m_channels;
        if (correction > 0)
        {
            size_t oldSize = data.size();
            data.resize(oldSize + m_channels);
            std::copy_backward(data.begin() + middle, data.begin() + oldSize, data.end());
            for (int i = 0; i < m_channels; ++i)
                data[middle + i] = (data[middle + i - m_channels] +
                                    data[middle + i + m_channels]) / 2;
            ++frames;
        }
        else
        {
            for (int i = 0; i < m_channels; ++i)
                data[middle + i] = (data[middle + i] + data[middle + i + m_channels]) / 2;
            auto removed = data.begin() + middle + m_channels;
            std::copy(removed + m_channels, data.end(), removed);
            data.resize(data.size() - m_channels);
            --frames;
        }
    }
}

void MythRAOPConnection::ResetAudio(void)
{
    if (m_audio)
    {
        m_audio->Discard();
    }
    m_audioQueue.clear();
    m_resends.clear();
    if (m_dequeueAudioTimer)
        m_dequeueAudioTimer->stop();
    m_audioStarted = false;
    m_realign = 0ms;
    m_syncError = 0.0;
    m_lastErrorSample = 0us;
    m_driftAccumulator = 0.0;
}

void MythRAOPConnection::timeout(void)
{
    LOG(VB_PLAYBACK, LOG_INFO, LOC + "Closing connection after inactivity.");
    m_socket->disconnectFromHost();
}

void MythRAOPConnection::audioRetry(void)
{
    if (!m_audio && OpenAudioDevice())
    {
        if (m_cardLatency < 0ms)
            m_cardLatency = AudioCardLatency();
        CreateDecoder();
    }

    if (m_audio && m_codec && m_codecContext)
    {
        StopAudioTimer();
    }
}

/**
 * readClient: signal handler for RAOP client connection
 * Handle initialisation of session
 */
void MythRAOPConnection::readClient(void)
{
    auto *socket = qobject_cast<QTcpSocket *>(sender());
    if (!socket)
        return;

    QByteArray data = socket->readAll();
    if (VERBOSE_LEVEL_CHECK(VB_PLAYBACK, LOG_DEBUG))
    {
        QByteArray printable = data.left(32);
        LOG(VB_PLAYBACK, LOG_DEBUG, LOC + QString("readClient(%1): %2%3")
            .arg(data.size())
            .arg(printable.toHex().toUpper().data(),
                 data.size() > 32 ? "..." : ""));
    }
    // For big content, we may be called several times for a single packet
    if (!m_incomingPartial)
    {
        m_incomingHeaders.clear();
        m_incomingContent.clear();
        m_incomingSize = 0;

        QTextStream stream(data);
        QString line = stream.readLine();
        while (!line.isEmpty())
        {
            LOG(VB_PLAYBACK, LOG_DEBUG, LOC + QString("Header(%1) = %2")
                .arg(m_socket->peerAddress().toString(), line));
            m_incomingHeaders.append(line);
            if (line.contains("Content-Length:"))
            {
                m_incomingSize = QStringView(line).mid(line.indexOf(" ") + 1).toInt();
            }
            line = stream.readLine();
        }

        if (m_incomingHeaders.empty())
            return;

        if (!stream.atEnd())
        {
            int pos = stream.pos();
            if (pos > 0)
            {
                m_incomingContent.append(data.mid(pos));
            }
        }
    }
    else
    {
        m_incomingContent.append(data);
    }

    // If we haven't received all the content yet, wait (see when receiving
    // coverart
    if (m_incomingContent.size() < m_incomingSize)
    {
        m_incomingPartial = true;
        return;
    }
    m_incomingPartial = false;
    LOG(VB_PLAYBACK, LOG_DEBUG, LOC + QString("Content(%1) = %2")
        .arg(m_incomingContent.size()).arg(m_incomingContent.constData()));

    ProcessRequest(m_incomingHeaders, m_incomingContent);
}

void MythRAOPConnection::ProcessRequest(const QStringList &header,
                                        const QByteArray &content)
{
    if (header.isEmpty())
        return;

    RawHash tags = FindTags(header);

    if (!tags.contains("CSeq"))
    {
        LOG(VB_PLAYBACK, LOG_ERR, LOC + "ProcessRequest: Didn't find CSeq");
        return;
    }

    QString option = header[0].left(header[0].indexOf(" "));

    // process RTP-info field
    bool gotRTPseq = false;
    bool gotRTPtimestamp = false;
    uint16_t RTPseq = 0;
    uint32_t RTPtimestamp = 0;
    if (tags.contains("RTP-Info"))
    {
        QString data = tags["RTP-Info"];
        QStringList items = data.split(";");
        for (const QString& item : std::as_const(items))
        {
            if (item.startsWith("seq"))
            {
                RTPseq = item.mid(item.indexOf("=") + 1).trimmed().toUShort(&gotRTPseq);
            }
            else if (item.startsWith("rtptime"))
            {
                RTPtimestamp = item.mid(item.indexOf("=") + 1).trimmed().toUInt(&gotRTPtimestamp);
            }
        }
        LOG(VB_PLAYBACK, LOG_INFO, LOC + QString("RTP-Info: seq=%1 rtptime=%2")
            .arg(RTPseq).arg(RTPtimestamp));
    }

    if (gCoreContext->GetBoolSetting("AirPlayPasswordEnabled", false))
    {
        if (m_nonce.isEmpty())
        {
            m_nonce = GenerateNonce();
        }
        if (!tags.contains("Authorization"))
        {
            // 60 seconds to enter password.
            m_watchdogTimer->start(1min);
            FinishAuthenticationResponse(m_textStream, m_socket, tags["CSeq"]);
            return;
        }

        QByteArray auth;
        if (DigestMd5Response(tags["Authorization"], option, m_nonce,
                              gCoreContext->GetSetting("AirPlayPassword"),
                              auth) == auth)
        {
            LOG(VB_PLAYBACK, LOG_INFO, LOC + "RAOP client authenticated");
        }
        else
        {
            LOG(VB_PLAYBACK, LOG_INFO, LOC + "RAOP authentication failed");
            FinishAuthenticationResponse(m_textStream, m_socket, tags["CSeq"]);
            return;
        }
    }
    // Validate the SDP before sending a successful response or changing the
    // audio format. The output and drift correction both consume S16 stereo.
    if (option == "ANNOUNCE")
    {
        QList<int> params;
        bool valid = false;
        QStringList lines = splitLines(content);
        for (const QString &line : std::as_const(lines))
        {
            if (!line.startsWith("a=fmtp:"))
                continue;
            const auto fields = line.mid(7).simplified().split(' ');
            if (!params.isEmpty() || fields.size() != 12)
            {
                valid = false;
                break;
            }
            valid = true;
            for (const QString &field : fields)
            {
                bool ok = false;
                int value = field.toInt(&ok);
                if (!ok || value < 0)
                {
                    valid = false;
                    break;
                }
                params.append(value);
            }
            if (!valid)
                break;
        }

        // Keep the worst-case uncompressed S16 stereo packet (plus ALAC
        // framing) within the decoder's payload buffer. At least 216 frames
        // fit ten seconds of 44.1kHz audio in the 2048-packet queue.
        static constexpr int kMinFrames { 216 };
        static constexpr int kMaxFrames { (MAX_PAYLOAD_SIZE - 64) / 4 };
        if (!valid || params.size() != 12 ||
            params.at(0) != AUDIO_DATA ||
            params.at(1) < kMinFrames || params.at(1) > kMaxFrames ||
            params.at(2) != 0 || params.at(3) != 16 ||
            params.at(4) > 255 || params.at(5) > 255 ||
            params.at(6) > 31 || params.at(7) != 2 ||
            params.at(8) > UINT16_MAX || params.at(11) != 44100)
        {
            LOG(VB_PLAYBACK, LOG_ERR, LOC + "Invalid or unsupported ALAC format");
            *m_textStream << "RTSP/1.0 415 Unsupported Media Type\r\n";
            QString response;
            FinishResponse(m_textStream, m_socket, option, tags["CSeq"], response);
            return;
        }

        m_audioFormat     = params;
        m_framesPerPacket = params.at(1);
        m_sampleSize      = params.at(3);
        m_channels        = params.at(7);
        m_frameRate       = params.at(11);
    }
    else if (option == "SETUP" && m_audioFormat.isEmpty())
    {
        *m_textStream << "RTSP/1.0 455 Method Not Valid in This State\r\n";
        QString response;
        FinishResponse(m_textStream, m_socket, option, tags["CSeq"], response);
        return;
    }

    *m_textStream << "RTSP/1.0 200 OK\r\n";

    if (tags.contains("Apple-Challenge"))
    {
        LOG(VB_PLAYBACK, LOG_DEBUG, LOC + QString("Received Apple-Challenge"));

        *m_textStream << "Apple-Response: ";
        if (!LoadKey())
            return;
        size_t tosize = EVP_PKEY_size(g_devPrivKey);
        std::vector<uint8_t>to;
        to.resize(tosize);

        QByteArray challenge =
        QByteArray::fromBase64(tags["Apple-Challenge"].toLatin1());
        int challenge_size = challenge.size();
        if (challenge_size != 16)
        {
            LOG(VB_PLAYBACK, LOG_ERR, LOC +
                QString("Base64 decoded challenge size %1, expected 16")
                .arg(challenge_size));
            challenge_size = std::min(challenge_size, 16);
        }

        int i = 0;
        std::array<uint8_t,38> from {};
        std::copy(challenge.cbegin(), challenge.cbegin() + challenge_size,
                  from.data());
        i += challenge_size;
        if (m_socket->localAddress().protocol() ==
            QAbstractSocket::IPv4Protocol)
        {
            uint32_t ip = m_socket->localAddress().toIPv4Address();
            ip = qToBigEndian(ip);
            memcpy(&from[i], &ip, 4);
            i += 4;
        }
        else if (m_socket->localAddress().protocol() ==
                 QAbstractSocket::IPv6Protocol)
        {
            Q_IPV6ADDR ip = m_socket->localAddress().toIPv6Address();
            if(memcmp(&ip,
                      "\x00\x00\x00\x00" "\x00\x00\x00\x00" "\x00\x00\xff\xff",
                      12) == 0)
            {
                memcpy(&from[i], &ip[12], 4);
                i += 4;
            }
            else
            {
                memcpy(&from[i], &ip, 16);
                i += 16;
            }
        }
        if (m_hardwareId.size() == AIRPLAY_HARDWARE_ID_SIZE)
        {
            memcpy(&from[i], m_hardwareId.constData(), AIRPLAY_HARDWARE_ID_SIZE);
            i += AIRPLAY_HARDWARE_ID_SIZE;
        }
        else
        {
            LOG(VB_PLAYBACK, LOG_ERR, LOC +
                QString("Hardware MAC address size %1, expected %2")
                .arg(m_hardwareId.size()).arg(AIRPLAY_HARDWARE_ID_SIZE));
        }

        int pad = 32 - i;
        if (pad > 0)
        {
            memset(&from[i], 0, pad);
            i += pad;
        }

        LOG(VB_PLAYBACK, LOG_DEBUG, LOC +
            QString("Full base64 response: '%1' size %2")
            .arg(QByteArray((char *)from.data(), i).toBase64().constData())
            .arg(i));

        auto *pctx = EVP_PKEY_CTX_new(g_devPrivKey, nullptr);
        if (nullptr == pctx)
        {
            LOG(VB_PLAYBACK, LOG_WARNING, LOC +
                QString("Cannot create ENV_PKEY_CTX from key. (%1)")
                .arg(ERR_error_string(ERR_get_error(), nullptr)));
        }
        else if (EVP_PKEY_sign_init(pctx) <= 0)
        {
            LOG(VB_PLAYBACK, LOG_WARNING, LOC +
                QString("EVP_PKEY_sign_init failed. (%1)")
                .arg(ERR_error_string(ERR_get_error(), nullptr)));
        }
        else if (EVP_PKEY_CTX_set_rsa_padding(pctx, RSA_PKCS1_PADDING) <= 0)
        {
            LOG(VB_PLAYBACK, LOG_WARNING, LOC +
                QString("Cannot set RSA_PKCS1_PADDING on context. (%1)")
                .arg(ERR_error_string(ERR_get_error(), nullptr)));
        }
        else if (EVP_PKEY_sign(pctx, to.data(), &tosize,
                          from.data(), i) <= 0)
        {
            LOG(VB_PLAYBACK, LOG_WARNING, LOC +
                QString("EVP_PKEY_sign failed. (%1)")
                .arg(ERR_error_string(ERR_get_error(), nullptr)));
        }

        QByteArray base64 = QByteArray((const char *)to.data(), tosize).toBase64();

        for (int pos = base64.size() - 1; pos > 0; pos--)
        {
            if (base64[pos] == '=')
                base64[pos] = ' ';
            else
                break;
        }
        LOG(VB_PLAYBACK, LOG_DEBUG, QString("tSize=%1 tLen=%2 tResponse=%3")
            .arg(tosize).arg(base64.size()).arg(base64.constData()));
        *m_textStream << base64.trimmed() << "\r\n";
    }

    QString responseData;
    if (option == "OPTIONS")
    {
        *m_textStream << "Public: ANNOUNCE, SETUP, RECORD, PAUSE, FLUSH, "
            "TEARDOWN, OPTIONS, GET_PARAMETER, SET_PARAMETER, POST, GET\r\n";
    }
    else if (option == "ANNOUNCE")
    {
        // The version is only present if the client is not iTunes, for example
        // "AirPlay/375.3" compared to "iTunes/12.8 (Macintosh; ...)".
        static const QRegularExpression kVersionRE { R"(AirPlay/(\d+))" };
        m_airPlayVersion =
            kVersionRE.match(tags.value("User-Agent")).captured(1).toInt();
        LOG(VB_PLAYBACK, LOG_INFO, LOC + QString("Client is '%1', AirPlay version %2")
            .arg(tags.value("User-Agent")).arg(m_airPlayVersion));

        m_sessionKey.clear();
        m_aesIV.clear();
        QStringList lines = splitLines(content);
        for (const QString& line : std::as_const(lines))
        {
            if (line.startsWith("a=rsaaeskey:"))
            {
                QString key = line.mid(12).trimmed();
                QByteArray decodedkey = QByteArray::fromBase64(key.toLatin1());
                LOG(VB_PLAYBACK, LOG_DEBUG, LOC +
                    QString("RSAAESKey: %1 (base64 decoded size %2)")
                    .arg(key).arg(decodedkey.size()));

                if (LoadKey())
                {
                    size_t size = EVP_PKEY_get_size(g_devPrivKey);
                    auto *pctx = EVP_PKEY_CTX_new(g_devPrivKey /* EVP_PKEY *pkey */,
                                                  nullptr      /* ENGINE *e */);
                    m_sessionKey.clear();
                    std::vector<uint8_t> sessionKey(size);
                    size_t size_out {size};
                    if (nullptr == pctx)
                    {
                        LOG(VB_PLAYBACK, LOG_WARNING, LOC +
                            QString("Cannot create ENV_PKEY_CTX from key. (%1)")
                            .arg(ERR_error_string(ERR_get_error(), nullptr)));
                    }
                    else if (EVP_PKEY_decrypt_init(pctx) <= 0)
                    {
                        LOG(VB_PLAYBACK, LOG_WARNING, LOC + QString("EVP_PKEY_decrypt_init failed. (%1)")
                            .arg(ERR_error_string(ERR_get_error(), nullptr)));
                    }
                    else if (EVP_PKEY_CTX_set_rsa_padding(pctx, RSA_PKCS1_OAEP_PADDING) <= 0)
                    {
                        LOG(VB_PLAYBACK, LOG_WARNING, LOC +
                            QString("Cannot set RSA_PKCS1_OAEP_PADDING on context. (%1)")
                            .arg(ERR_error_string(ERR_get_error(), nullptr)));
                    }
                    else if (EVP_PKEY_decrypt(pctx, sessionKey.data(), &size_out,
                                              (const unsigned char *)decodedkey.constData(), decodedkey.size()) > 0)
                    {
                        if (size_out == 16)
                        {
                            sessionKey.resize(size_out);
                            m_sessionKey = std::move(sessionKey);
                            LOG(VB_PLAYBACK, LOG_DEBUG, LOC +
                                "Successfully decrypted AES key from RSA.");
                        }
                    }
                    else
                    {
                        LOG(VB_PLAYBACK, LOG_WARNING, LOC +
                            QString("Failed to decrypt AES key from RSA. (%1)")
                            .arg(ERR_error_string(ERR_get_error(), nullptr)));
                    }
                    EVP_PKEY_CTX_free(pctx);
                }
            }
            else if (line.startsWith("a=aesiv:"))
            {
                QString aesiv = line.mid(8).trimmed();
                m_aesIV = QByteArray::fromBase64(aesiv.toLatin1());
                LOG(VB_PLAYBACK, LOG_DEBUG, LOC +
                    QString("AESIV: %1 (base64 decoded size %2)")
                    .arg(aesiv).arg(m_aesIV.size()));
            }

        }
    }
    else if (option == "SETUP")
    {
        if (tags.contains("Transport"))
        {
            // New client is trying to play audio, disconnect all the other clients
            auto *dev = qobject_cast<MythRAOPDevice*>(parent());
            if (dev != nullptr)
                dev->DeleteAllClients(this);
            gCoreContext->WantingPlayback(parent());
            m_playbackStarted = true;

            // A reused RTSP connection is a new stream, not an extension of
            // its previous RTP or device-clock epoch.
            ResetAudio();
            m_streamingStarted = false;
            m_haveNextSequence = false;
            m_haveMinFrame = false;
            m_haveSync = m_haveRealSync = m_haveRemoteSync = false;
            m_haveRtpFrame = false;
            m_lastFrame = 1LL << 32;
            m_lastSubmittedFrame = 0;
            m_bufferFrames = 0;
            m_driftRate = 0.0;
            m_cardLatency = -1ms;

            int control_port = 0;
            int timing_port = 0;
            QString data = tags["Transport"];
            QStringList items = data.split(";");
            bool events = false;

            for (const QString& item : std::as_const(items))
            {
                if (item.startsWith("control_port"))
                    control_port = item.mid(item.indexOf("=") + 1).trimmed().toUInt();
                else if (item.startsWith("timing_port"))
                    timing_port  = item.mid(item.indexOf("=") + 1).trimmed().toUInt();
                else if (item.startsWith("events"))
                    events = true;
            }

            LOG(VB_PLAYBACK, LOG_INFO, LOC +
                QString("Negotiated setup with client %1 on port %2")
                    .arg(m_socket->peerAddress().toString())
                    .arg(m_socket->peerPort()));
            LOG(VB_PLAYBACK, LOG_DEBUG, LOC +
                QString("control port: %1 timing port: %2")
                    .arg(control_port).arg(timing_port));

            m_peerAddress = m_socket->peerAddress();

            if (m_clientControlSocket)
            {
                m_clientControlSocket->disconnect();
                m_clientControlSocket->close();
                delete m_clientControlSocket;
            }

            m_clientControlSocket = new ServerPool(this);
            int controlbind_port =
                m_clientControlSocket->tryBindingPort(control_port,
                                                      RAOP_PORT_RANGE);
            if (controlbind_port < 0)
            {
                LOG(VB_PLAYBACK, LOG_ERR, LOC +
                    QString("Failed to bind to client control port. "
                            "Control of audio stream may fail"));
            }
            else
            {
                LOG(VB_PLAYBACK, LOG_INFO, LOC +
                    QString("Bound to client control port %1 on port %2")
                    .arg(control_port).arg(controlbind_port));
            }
            m_clientControlPort = control_port;
            connect(m_clientControlSocket,
                    &ServerPool::newDatagram,
                    this,
                    &MythRAOPConnection::udpDataReady);

            if (m_clientTimingSocket)
            {
                m_clientTimingSocket->disconnect();
                m_clientTimingSocket->close();
                delete m_clientTimingSocket;
            }

            m_clientTimingSocket = new ServerPool(this);
            int timingbind_port =
                m_clientTimingSocket->tryBindingPort(timing_port,
                                                     RAOP_PORT_RANGE);
            if (timingbind_port < 0)
            {
                LOG(VB_PLAYBACK, LOG_ERR, LOC +
                    QString("Failed to bind to client timing port. "
                            "Timing of audio stream will be incorrect"));
            }
            else
            {
                LOG(VB_PLAYBACK, LOG_INFO, LOC +
                    QString("Bound to client timing port %1 on port %2")
                    .arg(timing_port).arg(timingbind_port));
            }
            m_clientTimingPort = timing_port;
            connect(m_clientTimingSocket,
                    &ServerPool::newDatagram,
                    this,
                    &MythRAOPConnection::udpDataReady);

            if (m_eventServer)
            {
                // Should never get here, but just in case
                for (auto *client : std::as_const(m_eventClients))
                {
                    client->disconnect();
                    client->abort();
                    delete client;
                }
                m_eventClients.clear();
                m_eventServer->disconnect();
                m_eventServer->close();
                delete m_eventServer;
                m_eventServer = nullptr;
            }

            if (events)
            {
                m_eventServer = new ServerPool(this);
                m_eventPort = m_eventServer->tryListeningPort(timing_port,
                                                              RAOP_PORT_RANGE);
                if (m_eventPort < 0)
                {
                    LOG(VB_PLAYBACK, LOG_ERR, LOC +
                        "Failed to find a port for RAOP events server.");
                }
                else
                {
                    LOG(VB_PLAYBACK, LOG_INFO, LOC +
                        QString("Listening for RAOP events on port %1").arg(m_eventPort));
                    connect(m_eventServer, &ServerPool::newConnection,
                            this, &MythRAOPConnection::newEventClient);
                }
            }

            if (OpenAudioDevice())
            {
                CreateDecoder();
                    // Calculate audio card latency
                if (m_cardLatency < 0ms)
                {
                    m_cardLatency = AudioCardLatency();
                    // if audio isn't started, start playing 500ms worth of silence
                    // and measure timestamp difference
                    LOG(VB_PLAYBACK, LOG_DEBUG, LOC +
                        QString("Audio hardware latency: %1ms")
                        .arg((m_cardLatency + std::chrono::duration_cast<std::chrono::milliseconds>(m_networkLatency)).count()));
                }
            }

            // Recreate transport line with new ports value
            QString newdata;
            bool first = true;
            for (const QString& item : std::as_const(items))
            {
                if (!first)
                {
                    newdata += ";";
                }
                if (item.startsWith("control_port"))
                {
                    newdata += "control_port=" + QString::number(controlbind_port);
                }
                else if (item.startsWith("timing_port"))
                {
                    newdata += "timing_port=" + QString::number(timingbind_port);
                }
                else if (item.startsWith("events"))
                {
                    newdata += "event_port=" + QString::number(m_eventPort);
                }
                else
                {
                    newdata += item;
                }
                first = false;
            }
            if (!first)
            {
                newdata += ";";
            }
            newdata += "server_port=" + QString::number(m_dataPort);

            *m_textStream << "Transport: " << newdata << "\r\n";
            *m_textStream << "Session: 1\r\n";
            *m_textStream << "Audio-Jack-Status: connected\r\n";

            // Ask for master clock value to determine time skew and network
            // latency, and keep asking as the clocks will drift apart.
            m_clockSamples.clear();
            m_clockSkew = 0us;
            m_networkLatency = 0us;
            m_clockReference = 0us;
            m_clockRate = 0.0;
            m_rtpRate = 0.0;
            m_timeRequestPending = false;
            SendTimeRequest();
            m_timeRequestTimer->start(TIME_REQUEST_INTERVAL);
        }
        else
        {
            LOG(VB_PLAYBACK, LOG_ERR, LOC +
                "No Transport details found - Ignoring");
        }
    }
    else if (option == "RECORD")
    {
        m_haveNextSequence = gotRTPseq;
        if (gotRTPseq)
            m_nextSequence = RTPseq;
        if (gotRTPtimestamp)
        {
            m_minFrame = extendTimestamp(RTPtimestamp);
            m_haveMinFrame = true;
            noteRtpFrame(m_minFrame);
        }

        // Report the fixed latency in frames. This must be the same value that
        // ProcessSync adds for the clients that leave it out.
        *m_textStream << QString("Audio-Latency: %1\r\n").arg(FIXED_LATENCY_FRAMES);
    }
    else if (option == "FLUSH")
    {
        m_haveNextSequence = gotRTPseq;
        if (gotRTPseq)
            m_nextSequence = RTPseq;
        // Report the old stream position before changing the wrap reference.
        int64_t timestamp = m_lastSubmittedFrame;
        if (m_audioStarted && m_audio)
            timestamp = timeToFrames(m_audio->GetAudiotime());
        *m_textStream << "RTP-Info: rtptime=" << QString::number(static_cast<uint32_t>(timestamp))
                      << "\r\n";

        m_haveMinFrame = gotRTPtimestamp;
        if (gotRTPtimestamp)
        {
            m_minFrame = extendTimestamp(RTPtimestamp);
            // A seek may legitimately move the RTP reference backwards.
            m_lastFrame = m_minFrame;
            m_haveRtpFrame = true;
        }
        m_streamingStarted = false;
        // Resetting the audio may take a while, so get the time before that.
        m_flushTime = clockNow<std::chrono::microseconds>();
        // The next SYNC packet will say when to start playing again
        m_haveSync = m_haveRealSync = false;
        // FLUSH changes the RTP epoch, not the client clock. Keep the
        // remote timestamp fence to reject delayed pre-FLUSH SYNCs.
        m_bufferFrames = 0;
        ResetAudio();
    }
    else if (option == "SET_PARAMETER")
    {
        if (tags.contains("Content-Type"))
        {
            if (tags["Content-Type"] == "text/parameters")
            {
                QString name  = content.left(content.indexOf(":"));
                QString param = content.mid(content.indexOf(":") + 1).trimmed();

                LOG(VB_PLAYBACK, LOG_DEBUG, LOC +
                    QString("text/parameters: name=%1 parem=%2")
                    .arg(name, param));

                if (name == "volume" && m_allowVolumeControl && m_audio)
                {
                    float volume = (param.toFloat() + 30.0F) * 100.0F / 30.0F;
                    if (volume < 0.01F)
                        volume = 0.0F;
                    LOG(VB_PLAYBACK, LOG_INFO,
                        LOC + QString("Setting volume to %1 (raw %3)")
                        .arg(volume).arg(param));
                    m_audio->SetCurrentVolume((int)volume);
                }
                else if (name == "progress")
                {
                    QStringList items = param.split("/");
                    if (items.size() == 3)
                    {
                        m_progressStart   = items[0].toUInt();
                        m_progressCurrent = items[1].toUInt();
                        m_progressEnd     = items[2].toUInt();
                    }
                    int length  =
                        (m_progressEnd-m_progressStart) / m_frameRate;
                    int current =
                        (m_progressCurrent-m_progressStart) / m_frameRate;

                    LOG(VB_PLAYBACK, LOG_INFO,
                        LOC +QString("Progress: %1/%2")
                        .arg(stringFromSeconds(current),
                             stringFromSeconds(length)));
                    SendNotification(true);
                }
            }
            else if(tags["Content-Type"] == "image/none")
            {
                m_artwork.clear();
                SendNotification(false);
            }
            else if(tags["Content-Type"].startsWith("image/"))
            {
                // Receiving image coverart
                m_artwork = content;
                SendNotification(false);
            }
            else if (tags["Content-Type"] == "application/x-dmap-tagged")
            {
                // Receiving DMAP metadata
                m_dmap = decodeDMAP(content);
                LOG(VB_PLAYBACK, LOG_INFO,
                    QString("Receiving Title:%1 Artist:%2 Album:%3 Format:%4")
                    .arg(m_dmap.value("minm"), m_dmap.value("asar"),
                         m_dmap.value("asal"), m_dmap.value("asfm")));
                SendNotification(false);
            }
        }
    }
    else if (option == "GET_PARAMETER")
    {
        if (tags.contains("Content-Type") &&
            (tags["Content-Type"] == "text/parameters"))
        {
            QStringList lines = splitLines(content);
            *m_textStream << "Content-Type: text/parameters\r\n";
            for (const QString& line : std::as_const(lines))
            {
                if (line == "volume")
                {
                    int volume = (m_allowVolumeControl && m_audio) ?
                        m_audio->GetCurrentVolume() : 0;
                    responseData += QString("volume: %1\r\n")
                        .arg((volume * 30.0F / 100.0F) - 30.0F,1,'f',6,'0');
                }
            }
        }
    }
    else if (option == "TEARDOWN")
    {
        m_socket->disconnectFromHost();
        return;
    }
    else
    {
        LOG(VB_PLAYBACK, LOG_DEBUG, LOC + QString("Command not handled: %1")
            .arg(option));
    }
    FinishResponse(m_textStream, m_socket, option, tags["CSeq"], responseData);
}

void MythRAOPConnection::FinishAuthenticationResponse(RaopNetStream *stream,
                                                      QTcpSocket *socket,
                                                      QString &cseq)
{
    if (!stream)
        return;
    *stream << "RTSP/1.0 401 Unauthorised\r\n";
    *stream << "Server: AirTunes/130.14\r\n";
    *stream << "WWW-Authenticate: Digest realm=\"raop\", ";
    *stream << "nonce=\"" + m_nonce + "\"\r\n";
    *stream << "CSeq: " << cseq << "\r\n";
    *stream << "\r\n";
    stream->flush();
    LOG(VB_PLAYBACK, LOG_DEBUG, LOC +
        QString("Finished Authentication request %2, Send: %3")
        .arg(cseq).arg(socket->flush()));
}

void MythRAOPConnection::FinishResponse(RaopNetStream *stream, QTcpSocket *socket,
                                        QString &option, QString &cseq, QString &responseData)
{
    if (!stream)
        return;
    *stream << "Server: AirTunes/130.14\r\n";
    *stream << "CSeq: " << cseq << "\r\n";
    if (!responseData.isEmpty())
        *stream << "Content-Length: " << QString::number(responseData.length()) << "\r\n\r\n" << responseData;
    else
        *stream << "\r\n";
    stream->flush();
    LOG(VB_PLAYBACK, LOG_DEBUG, LOC + QString("Finished %1 %2 , Send: %3")
        .arg(option, cseq, QString::number(socket->flush())));
}

/**
 * LoadKey. Load RSA key into static variable for re-using it later
 * The RSA key is resident in memory for the entire duration of the application
 * as such RSA_free is never called on it.
 */
bool MythRAOPConnection::LoadKey(void)
{
    static QMutex s_lock;
    QMutexLocker locker(&s_lock);

    if (g_devPrivKey)
        return true;

    QString sName( "/RAOPKey.rsa" );
    QString sPath = GetConfDir() + sName;
    FILE *file = fopen(sPath.toUtf8().constData(), "rb");

    if ( !file )
    {
        g_rsaLastError = tr("Failed to read key from: %1").arg(GetConfDir() + sName);
        LOG(VB_PLAYBACK, LOG_ERR, LOC + g_rsaLastError);
        return false;
    }

    g_devPrivKey = PEM_read_PrivateKey(file, nullptr, nullptr, nullptr);
    fclose(file);

    if (g_devPrivKey)
    {
        int id = EVP_PKEY_get_id(g_devPrivKey);
        int type = EVP_PKEY_type(id);
        if (type != EVP_PKEY_RSA)
        {
            g_rsaLastError = tr("Key is not a RSA private key.");
            EVP_PKEY_free(g_devPrivKey);
            g_devPrivKey = nullptr;
            LOG(VB_PLAYBACK, LOG_ERR, LOC + g_rsaLastError);
            return false;
        }
        g_rsaLastError = "";
        LOG(VB_PLAYBACK, LOG_DEBUG, LOC + "Loaded RSA private key");
        return true;
    }

    g_rsaLastError = tr("Failed to load RSA private key.");
    LOG(VB_PLAYBACK, LOG_ERR, LOC + g_rsaLastError);
    return false;
}

RawHash MythRAOPConnection::FindTags(const QStringList &lines)
{
    RawHash result;
    if (lines.isEmpty())
        return result;

    for (const QString& line : std::as_const(lines))
    {
        int index = line.indexOf(":");
        if (index > 0)
        {
            result.insert(line.left(index).trimmed(),
                          line.mid(index + 1).trimmed());
        }
    }
    return result;
}

QStringList MythRAOPConnection::splitLines(const QByteArray &lines)
{
    QStringList list;
    QTextStream stream(lines);

    QString line = stream.readLine();
    while (!line.isEmpty())
    {
        list.append(line);
        line = stream.readLine();
    }

    return list;
}

/**
 * stringFromSeconds:
 *
 * Usage: stringFromSeconds(timeInSeconds)
 * Description: create a string in the format HH:mm:ss from a duration in seconds
 * HH: will not be displayed if there's less than one hour
 */
QString MythRAOPConnection::stringFromSeconds(int timeInSeconds)
{
    QTime time = QTime(0,0).addSecs(timeInSeconds);
    return time.toString(time.hour() > 0 ? "HH:mm:ss" : "mm:ss");
}

/**
 * framesDuration
 * Description: return the duration in ms of frames
 *
 */
std::chrono::milliseconds MythRAOPConnection::framesToMs(int64_t frames) const
{
    return std::chrono::milliseconds((frames * 1000LL) / m_frameRate);
}

/**
 * extendTimestamp:
 * Description: Convert a 32-bit RTP timestamp to a 64-bit frame number that
 * doesn't wrap. RTP timestamps start at an arbitrary value and wrap every 27
 * hours at 44.1kHz, so this can happen at any point in a session.
 */
int64_t MythRAOPConnection::extendTimestamp(uint32_t timestamp) const
{
    // Unwrap relative to a validated high-water mark; reordered and rejected
    // packets must not change that reference.
    auto delta = static_cast<int32_t>(timestamp - static_cast<uint32_t>(m_lastFrame));
    return m_lastFrame + delta;
}

void MythRAOPConnection::noteRtpFrame(int64_t frame)
{
    if (!m_haveRtpFrame || frame > m_lastFrame)
        m_lastFrame = frame;
    m_haveRtpFrame = true;
}

int64_t MythRAOPConnection::timeToFrames(std::chrono::microseconds duration) const
{
    return duration.count() * m_frameRate / 1000000LL;
}

int64_t MythRAOPConnection::targetFrame(std::chrono::microseconds now) const
{
    auto elapsed = now - m_timeLastSync;
    if (!m_haveRealSync || !m_haveRemoteSync)
        return m_syncFrame + timeToFrames(elapsed);

    // RTP ticks follow the audio clock, not necessarily the client's NTP
    // clock. Compose the two independently estimated frequency ratios.
    double frames = elapsed.count() * (m_frameRate / 1000000.0) *
        (1.0 + m_rtpRate) * (1.0 + m_clockRate);
    return m_syncFrame + static_cast<int64_t>(frames);
}

/**
 * decodeDMAP:
 *
 * Usage: decodeDMAP(QByteArray &dmap)
 * Description: decode the DMAP (Digital Media Access Protocol) object.
 * The object returned is a map of the dmap tags and their associated content
 */
QMap<QString,QString> MythRAOPConnection::decodeDMAP(const QByteArray &dmap)
{
    QMap<QString,QString> result;
    int offset = 8;
    while (offset < dmap.size())
    {
        QString tag = dmap.mid(offset, 4);
        offset += 4;
        uint32_t length = qFromBigEndian(*(uint32_t *)(dmap.constData() + offset));
        offset += sizeof(uint32_t);
        QString content = QString::fromUtf8(dmap.mid(offset,
                                                     length).constData());
        offset += length;
        result.insert(tag, content);
    }
    return result;
}

bool MythRAOPConnection::CreateDecoder(void)
{
    DestroyDecoder();

    if (m_audioFormat.size() != 12)
        return false;

    m_codec = avcodec_find_decoder(AV_CODEC_ID_ALAC);
    if (!m_codec)
    {
        LOG(VB_PLAYBACK, LOG_ERR, LOC + "Failed to find ALAC decoder");
        return false;
    }

    m_codecContext = avcodec_alloc_context3(m_codec);
    if (!m_codecContext)
    {
        DestroyDecoder();
        return false;
    }

    // FFmpeg owns extradata and requires zero padding after the atom.
    static constexpr int kExtraDataSize { 36 };
    auto *extradata = static_cast<uint8_t *>(
        av_mallocz(kExtraDataSize + AV_INPUT_BUFFER_PADDING_SIZE));
    if (!extradata)
    {
        DestroyDecoder();
        return false;
    }
    qToBigEndian<uint32_t>(kExtraDataSize, extradata);
    qToBigEndian<uint32_t>(0x616c6163, extradata + 4); // "alac"
    qToBigEndian<uint32_t>(m_framesPerPacket, extradata + 12);
    extradata[16] = m_audioFormat.at(2); // compatible version
    extradata[17] = m_sampleSize;
    extradata[18] = m_audioFormat.at(4); // rice_historymult
    extradata[19] = m_audioFormat.at(5); // rice_initialhistory
    extradata[20] = m_audioFormat.at(6); // rice_kmodifier
    extradata[21] = m_channels;
    qToBigEndian<uint16_t>(m_audioFormat.at(8), extradata + 22);
    qToBigEndian<uint32_t>(m_audioFormat.at(9), extradata + 24);
    qToBigEndian<uint32_t>(m_audioFormat.at(10), extradata + 28);
    qToBigEndian<uint32_t>(m_frameRate, extradata + 32);
    m_codecContext->extradata = extradata;
    m_codecContext->extradata_size = kExtraDataSize;
    m_codecContext->sample_rate = m_frameRate;
    // The bundled ALAC decoder supports frame threading. Disable it here:
    // otherwise FFmpeg may delay a packet's output until later RTP packets,
    // defeating the packet-to-RTP association and resend handling.
    m_codecContext->thread_count = 1;
    m_codecContext->thread_type = 0;
    av_channel_layout_default(&m_codecContext->ch_layout, m_channels);
    if (avcodec_open2(m_codecContext, m_codec, nullptr) < 0)
    {
        LOG(VB_PLAYBACK, LOG_ERR, LOC +
            "Failed to open ALAC decoder - going silent...");
        DestroyDecoder();
        return false;
    }
    LOG(VB_PLAYBACK, LOG_DEBUG, LOC + "Opened ALAC decoder.");

    return true;
}

void MythRAOPConnection::DestroyDecoder(void)
{
    if (m_codecContext)
    {
        avcodec_free_context(&m_codecContext);
    }
    m_codec = nullptr;
}

bool MythRAOPConnection::OpenAudioDevice(void)
{
    CloseAudioDevice();

    QString passthru = gCoreContext->GetBoolSetting("PassThruDeviceOverride", false)
                        ? gCoreContext->GetSetting("PassThruOutputDevice") : QString();
    QString device = gCoreContext->GetSetting("AudioOutputDevice");

    m_audio = AudioOutput::OpenAudio(device, passthru, FORMAT_S16, m_channels,
                                     AV_CODEC_ID_NONE, m_frameRate, AUDIOOUTPUT_MUSIC,
                                     m_allowVolumeControl, false);
    if (m_audio == nullptr || !m_audio->isConfigured())
    {
        LOG(VB_PLAYBACK, LOG_ERR, LOC +
            "Failed to open audio device. Going silent...");
        CloseAudioDevice();
        StartAudioTimer();
        return false;
    }

    m_audio->EnablePartialWrites();
    StopAudioTimer();
    LOG(VB_PLAYBACK, LOG_DEBUG, LOC + "Opened audio device.");
    return true;
}

void MythRAOPConnection::CloseAudioDevice(void)
{
    delete m_audio;
    m_audio = nullptr;
}

void MythRAOPConnection::StartAudioTimer(void)
{
    if (m_audioTimer)
        return;

    m_audioTimer = new QTimer();
    connect(m_audioTimer, &QTimer::timeout, this, &MythRAOPConnection::audioRetry);
    m_audioTimer->start(5s);
}

void MythRAOPConnection::StopAudioTimer(void)
{
    if (m_audioTimer)
    {
        m_audioTimer->stop();
    }
    delete m_audioTimer;
    m_audioTimer = nullptr;
}

/**
 * AudioCardLatency:
 * Description: Play silence and calculate audio latency between input / output
 */
std::chrono::milliseconds MythRAOPConnection::AudioCardLatency(void)
{
    if (!m_audio)
        return 0ms;

    int frames = static_cast<int>(timeToFrames(AUDIOCARD_BUFFER));
    std::vector<int16_t> samples(static_cast<size_t>(frames) * m_channels, 0);
    if (!m_audio->AddData(samples.data(),
                          static_cast<int>(samples.size() * sizeof(int16_t)),
                          0ms, frames))
    {
        LOG(VB_PLAYBACK, LOG_WARNING, LOC + "Could not measure audio startup latency");
        return 0ms;
    }
    std::this_thread::sleep_for(AUDIOCARD_BUFFER);
    std::chrono::milliseconds audiots = m_audio->GetAudiotime();
    LOG(VB_PLAYBACK, LOG_DEBUG, LOC + QString("AudioCardLatency: ts=%1ms")
        .arg(audiots.count()));
    return std::clamp(AUDIOCARD_BUFFER - audiots, 0ms, AUDIOCARD_BUFFER);
}

void MythRAOPConnection::newEventClient(QTcpSocket *client)
{
    LOG(VB_PLAYBACK, LOG_INFO, LOC +
        QString("New connection from %1:%2 for RAOP events server.")
        .arg(client->peerAddress().toString()).arg(client->peerPort()));

    m_eventClients.append(client);
    connect(client, &QAbstractSocket::disconnected, this, &MythRAOPConnection::deleteEventClient);
}

void MythRAOPConnection::deleteEventClient(void)
{
    auto *client = qobject_cast<QTcpSocket *>(sender());
    QString label;

    if (client != nullptr)
        label = QString("%1:%2").arg(client->peerAddress().toString()).arg(client->peerPort());
    else
        label = QString("unknown");

    LOG(VB_PLAYBACK, LOG_DEBUG, LOC +
        QString("%1 disconnected from RAOP events server.").arg(label));
}

void MythRAOPConnection::SendNotification(bool update)
{
    auto duration = std::chrono::seconds(
        lroundf(static_cast<float>(m_progressEnd-m_progressStart) / m_frameRate));
    int position =
        (m_progressCurrent-m_progressStart) / m_frameRate;

    MythNotification *n = nullptr;

    if (!update || !m_firstSend)
    {
        // Decoding the artwork is slow. Only do it when it will be used.
        QImage image = m_artwork.isEmpty() ? QImage() : QImage::fromData(m_artwork);
        n = new MythMediaNotification(MythNotification::kNew,
                                      image, m_dmap, duration, position);
    }
    else
    {
        n = new MythPlaybackNotification(MythNotification::kUpdate,
                                         duration, position);
    }
    n->SetId(m_id);
    n->SetParent(this);
    n->SetDuration(5s);
    n->SetFullScreen(gCoreContext->GetBoolSetting("AirPlayFullScreen"));
    GetNotificationCenter()->Queue(*n);
    m_firstSend = true;
    delete n;
}

#include "moc_mythraopconnection.cpp"
