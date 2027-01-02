#pragma once

#include "client/clipboard.hh"
#include "client/crypto.hh"
#include "client/protocol.hh"
#include "client/udptransport.hh"

#ifdef TETHRLINK_HAVE_MULTIMEDIA
#include <QAudioSink>
#endif
#include <QObject>
#include <QSize>
#include <QTcpSocket>
#include <QTimer>
#include <QUdpSocket>
#include <memory>

namespace tl
{
    struct StreamStats
    {
        int fps = 0;
        float mbps = 0.f;
        int kbps = 0;
        int srcFps = 0;
        int cong = 0;
        int drop = 0;
        float peakMs = 0.f;
        int wide = 0;
    };

    struct SessionOptions
    {
        enum class Transport
        {
            PreferUdp = 0,
            TcpOnly = 1,
            UdpOnly = 2,
        };

        QString host;
        quint16 port = 51137;
        QByteArray psk;
        QByteArray connect;

        QString deviceName = QStringLiteral("TethrLink-Desktop");
        QSize screen{1920, 1200};

        int fps = 60;
        int bitrateKbps = 0;
        int width = 0;
        int height = 0;
        int codecPref = proto::kPrefAuto;
        bool mirror = false;
        bool clipboard = true;
        Transport transport = Transport::PreferUdp;
        uint8_t caps = proto::kCapPointerInput;
    };

    class Session : public QObject
    {
        Q_OBJECT
    public:
        enum class State
        {
            Idle,
            Connecting,
            Handshaking,
            Streaming,
            Error,
        };
        Q_ENUM(State)

        explicit Session(QObject *parent = nullptr);
        ~Session() override;

        void start(const SessionOptions &opt);
        void stop();

        State state() const { return state_; }
        QSize streamSize() const { return streamSize_; }
        int codec() const { return codec_; }
        bool inputAllowed() const { return inputAllowed_; }

        void pointerMove(float nx, float ny);
        void pointerButton(int index, bool pressed);
        void pointerAxis(float dx, float dy);
        void keyPress(uint32_t codepoint);
        void keyHid(uint8_t usage, bool pressed);
        void tapKeys(const QList<uint8_t> &usages);
        void setAudioRoute(int mode);
        void setPrivacy(bool on);
        void requestKeyframe();
        void requestPower(int action);

    signals:
        void stateChanged(tl::Session::State state, const QString &detail);
        void frameReady(const QByteArray &payload, int codec);
        void statsUpdated(const tl::StreamStats &stats);
        void privacyChanged(bool on);
        void inputAllowedChanged(bool allowed);
        void logLine(const QString &line);

    private:
        void beginTcpConnect();
        void probeFingerprintAndConnect();
        void onConnected();
        void onReadyRead();
        void onSocketError();
        void onAudioConnected();
        void onAudioReadyRead();
        void sendInput(uint8_t type, const QByteArray &plain);
        void setState(State s, const QString &detail = {});

        bool tryUdp(const QByteArray &coordinate);
        void onUdpFrame(const QByteArray &payload);

        QTcpSocket sock_;
        QByteArray rx_;
        QByteArray handshake_;
        QTimer extTimer_;
        QTimer heartbeat_;

        // UDP 8767 机器指纹单播探测（直连 Tailscale / EasyTier / 手填 IP 时自动获取 connect 指纹）
        QUdpSocket fpSock_;
        QTimer fpTimer_;
        bool probingFp_ = false;

        SessionOptions opt_;
        QByteArray clientNonce_;
        std::unique_ptr<crypto::Cryptor> cryptor_;
        std::unique_ptr<crypto::Verifier> verifier_;
        crypto::SessionKeys keys_;
        State state_ = State::Idle;
        QSize streamSize_;
        int codec_ = 0;
        bool inputAllowed_ = false;

        QTcpSocket audioSock_;
        QByteArray audioRx_;
        QByteArray audioNonce_;
        std::unique_ptr<crypto::Verifier> audioVerifier_;
#ifdef TETHRLINK_HAVE_MULTIMEDIA
        std::unique_ptr<QAudioSink> audioSink_;
        QIODevice *audioDev_ = nullptr;
#endif

        QUdpSocket statsSock_;
        std::unique_ptr<ClipboardSync> clipboard_;
        std::unique_ptr<UdpTransport> udp_;
        bool udpOpen_ = false;
    };
}  // namespace tl
