#ifndef MYTHRAOPCONNECTION_H
#define MYTHRAOPCONNECTION_H

#include <vector>

#include <QObject>
#include <QMap>
#include <QHash>
#include <QHostAddress>
#include <QStringList>

#include <openssl/rsa.h>
#include <openssl/pem.h>
#include <openssl/aes.h>
#include <openssl/err.h>

#include "libmythtv/mythtvexp.h"

#include "libmythui/mythnotification.h"

extern "C" {
#include "libavcodec/avcodec.h"
#include "libavformat/avformat.h"
}

class QTcpSocket;
class QUdpSocket;
class QTimer;
class AudioOutput;
class ServerPool;
class RaopNetStream;

using RawHash = QHash<QString,QString>;

struct AudioPacket
{
    uint16_t             seq {0};
    std::vector<int16_t> samples; // interleaved signed 16-bit PCM
};

struct ResendRequest
{
    int64_t frame;
    std::chrono::microseconds lastRequest {0us};
    int attempts {0};
};

struct ClockSample
{
    std::chrono::microseconds latency; // one way network latency
    std::chrono::microseconds skew;    // client clock - our clock
    std::chrono::microseconds measured; // midpoint on the local clock
};

class MTV_PUBLIC MythRAOPConnection : public QObject
{
    Q_OBJECT

    friend class MythRAOPDevice;

  public:
    MythRAOPConnection(QObject *parent, QTcpSocket *socket, QByteArray id,
                       int port);
   ~MythRAOPConnection() override;
    bool Init(void);
    QTcpSocket *GetSocket()   { return m_socket;   }
    int         GetDataPort() const { return m_dataPort; }
    bool        HasAudio()    { return m_audio;    }
    static QMap<QString,QString> decodeDMAP(const QByteArray &dmap);
    static bool LoadKey(void);
    static QString RSALastError(void) { return g_rsaLastError; }

  private slots:
    void readClient(void);
    void udpDataReady(QByteArray buf, const QHostAddress& peer, quint16 port);
    void timeout(void);
    void audioRetry(void);
    void newEventClient(QTcpSocket *client);
    void deleteEventClient();

  private:
    void     ProcessSync(const QByteArray &buf);
    bool     NeedsFixedLatency(uint16_t flags) const;
    void     SendResendRequest(int64_t timestamp,
                               uint16_t expected, uint16_t got);
    void     RetryResendRequests(void);
    void     TransmitResendRequest(uint16_t first, uint16_t count);
    bool     decodeAudioPacket(uint8_t type, const QByteArray &buf,
                               std::vector<int16_t> &samples);
    void     ResetAudio(void);
    void     CheckSync(int64_t target, std::chrono::milliseconds buffered);
    int      DriftCorrection(int sourceFrames);
    void     AdjustFrames(std::vector<int16_t> &data, int correction) const;
    void     ProcessRequest(const QStringList &header,
                            const QByteArray &content);
    static void  FinishResponse(RaopNetStream *stream, QTcpSocket *socket,
                                QString &option, QString &cseq, QString &responseData);
    void     FinishAuthenticationResponse(RaopNetStream *stream, QTcpSocket *socket,
                                          QString &cseq);

    static RawHash  FindTags(const QStringList &lines);
    bool     CreateDecoder(void);
    void     DestroyDecoder(void);
    bool     OpenAudioDevice(void);
    void     CloseAudioDevice(void);
    void     StartAudioTimer(void);
    void     StopAudioTimer(void);
    void     CleanUp(void);

    // time sync
    void     SendTimeRequest(void);
    void     ProcessTimeResponse(const QByteArray &buf);
    static std::chrono::microseconds NTPToLocal(uint32_t sec, uint32_t ticks);
    std::chrono::microseconds ClientTimeToLocal(std::chrono::microseconds remote) const;
    static void microsecondsToNTP(std::chrono::microseconds usec, uint32_t &ntpSec, uint32_t &ntpTicks);
    static void timevalToNTP(timeval t, uint32_t &ntpSec, uint32_t &ntpTicks);

    // incoming data packet
    static bool GetPacketType(const QByteArray &buf, uint8_t &type,
                          uint16_t &seq, uint32_t &timestamp);

    // utility functions
    std::chrono::milliseconds AudioCardLatency(void);
    static QStringList splitLines(const QByteArray &lines);
    static QString     stringFromSeconds(int timeInSeconds);
    std::chrono::milliseconds framesToMs(int64_t frames) const;
    int64_t  timeToFrames(std::chrono::microseconds duration) const;
    int64_t  extendTimestamp(uint32_t timestamp) const;
    void     noteRtpFrame(int64_t frame);
    int64_t  targetFrame(std::chrono::microseconds now) const;

    // notification functions
    void        SendNotification(bool update = false);

    QTimer         *m_watchdogTimer       {nullptr};
    // comms socket
    QTcpSocket     *m_socket              {nullptr};
    RaopNetStream  *m_textStream          {nullptr};
    QByteArray      m_hardwareId;
    QStringList     m_incomingHeaders;
    QByteArray      m_incomingContent;
    bool            m_incomingPartial     {false};
    int32_t         m_incomingSize        {0};
    QHostAddress    m_peerAddress;
    ServerPool     *m_dataSocket          {nullptr};
    int             m_dataPort;
    ServerPool     *m_clientControlSocket {nullptr};
    int             m_clientControlPort   {0};
    ServerPool     *m_clientTimingSocket  {nullptr};
    int             m_clientTimingPort    {0};
    ServerPool     *m_eventServer         {nullptr};
    int             m_eventPort           {-1};
    QList<QTcpSocket *> m_eventClients;

    // incoming audio
    QMap<uint16_t,ResendRequest> m_resends;
    // crypto
    QByteArray      m_aesIV;
    static EVP_PKEY      *g_devPrivKey;
    std::vector<uint8_t>  m_sessionKey;
#if OPENSSL_VERSION_NUMBER < 0x030000000L
    const EVP_CIPHER     *m_cipher        {nullptr};
#else
    EVP_CIPHER           *m_cipher        {nullptr};
#endif
    EVP_CIPHER_CTX       *m_cctx          {nullptr};
    static QString  g_rsaLastError;
    // audio out
    AudioOutput    *m_audio               {nullptr};
    const AVCodec  *m_codec               {nullptr};
    AVCodecContext *m_codecContext        {nullptr};

    QList<int>      m_audioFormat;
    //< For Apple Lossless streams, this data is passed as a series of
    //  12 integers.  Note: this is the format of the stream between
    //  sender and receiver, not the format of the file being played.
    //  An MP3 file is sent as an ALAC stream.
    //
    //   0: stream number (matches a=rtpmap:XX)
    //   1: frameLength - default frames per packet
    //   2: compatibleVersion  (must be 0)
    //   3: bitDepth           (max 32)
    //   4: pb                 (should be 40)
    //   5: mb                 (should be 10)
    //   6: kb                 (should be 14)
    //   7: numChannels
    //   8: maxRun             (unused, set to 255)
    //   9: maxFrameBytes      (0 is unknown)
    //  10: avgBitRate         (0 is unknown)
    //  11: sampleRate
    //
    //  Example:
    //  a=fmtp:96 352 0 16 40 10 14 2 255 0 0 44100
    //
    //  See https://github.com/macosforge/alac/blob/c38887c5c5e64a4b31108733bd79ca9b2496d987/ALACMagicCookieDescription.txt#L48

    int             m_channels            {2};
    int             m_sampleSize          {16};
    int             m_frameRate           {44100};
    int             m_framesPerPacket     {352};
    QTimer         *m_dequeueAudioTimer   {nullptr};

    QMap<int64_t, AudioPacket> m_audioQueue;
    bool            m_streamingStarted    {false};
    bool            m_allowVolumeControl  {true};

    // packet index, increase after each resend packet request
    uint16_t        m_seqNum              {0};
    // audio/packet sync
    // Last RTP timestamp seen, extended to 64 bits. Starts high enough that
    // it can't go below zero.
    int64_t         m_lastFrame           {1LL << 32};
    bool            m_haveRtpFrame        {false};
    uint16_t        m_lastSequence        {0};
    // All stream positions (including gaps) are on the original RTP timeline.
    int64_t         m_lastSubmittedFrame  {0};
    int64_t         m_syncFrame           {0};
    double          m_rtpRate             {0.0}; // RTP/client clock frequency difference
    int64_t         m_bufferFrames        {0};
    int             m_airPlayVersion      {0};
    int64_t         m_minFrame            {0};
    bool            m_haveMinFrame        {false};
    uint16_t        m_nextSequence        {0};
    bool            m_haveNextSequence    {false};
    std::chrono::microseconds  m_timeLastSync        {0us};
    std::chrono::microseconds  m_flushTime           {0us};
    std::chrono::microseconds  m_lastSyncRemote      {0us};
    bool            m_haveRemoteSync      {false};
    bool            m_haveSync            {false};
    bool            m_haveRealSync        {false};
    std::chrono::milliseconds  m_cardLatency         {-1ms};
    double          m_syncError           {0.0}; // in ms, averaged
    std::chrono::microseconds  m_lastErrorSample      {0us};
    double          m_driftRate           {0.0}; // learned clock difference
    double          m_driftAccumulator    {0.0}; // in frames
    std::chrono::milliseconds  m_realign             {0ms};
    std::chrono::milliseconds  m_alignTime           {0ms};
    bool            m_checkStart          {false};
    bool            m_audioStarted        {false};

    // clock sync
    std::chrono::microseconds  m_networkLatency      {0us};
    // Difference in ms between reference. This value will typically
    // be huge (~50 years)and meaningless as Apple products seem to
    // only send uptimes, not wall times.
    std::chrono::microseconds  m_clockSkew           {0us};
    std::chrono::microseconds  m_clockReference      {0us};
    double                     m_clockRate           {0.0};
    QList<ClockSample>         m_clockSamples;
    std::chrono::microseconds  m_timeRequestSent     {0us};
    uint64_t                   m_timeRequestStamp    {0};
    bool                       m_timeRequestPending  {false};
    QTimer                    *m_timeRequestTimer    {nullptr};

    // audio retry timer
    QTimer         *m_audioTimer          {nullptr};

    //Current Stream Info
    uint32_t        m_progressStart       {0};
    uint32_t        m_progressCurrent     {0};
    uint32_t        m_progressEnd         {0};
    QByteArray      m_artwork;
    DMAP            m_dmap;

    //Authentication
    QString         m_nonce;

    // Notification Center registration Id
    int             m_id;
    bool            m_firstSend           {false};
    bool            m_playbackStarted     {false};

  private slots:
    void ProcessAudio(void);
};

#endif // MYTHRAOPCONNECTION_H
