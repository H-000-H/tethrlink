#pragma once

#include "core/clipboard.hh"
#include "core/crypto.hh"
#include "core/protocol.hh"
#include "core/udptransport.hh"

#include <QAudioSink>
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
        // / 画面走哪条传输。
        // / /// 默认 `PreferUdp`，而且 UDP 在这里**不是"TCP 不通时的补救"**：
        // / 它是视频该有的传输方式。TCP 的重传 + 严格有序 + 拥塞回退会让
        // / 一个丢包把后面所有帧堵住，H.264 一帧就是几十个包，堵一次就是
        // / 肉眼可见的卡顿和码率塌方。UDP 丢一帧只丢一帧，后面的照常到，
        // / 靠 NACK 补关键片、靠关键帧请求兜底 —— 这才是保住帧率和画质
        // / 的做法。局域网直连同理：不拥塞控制、不排队，延迟和码率都更好。
        // / /// `TcpOnly` 不是"降级"，是明确要求：排障时把变量减到一个，或者
        // / 在 UDP 被丢的极端网络里保底。
        // / /// `UdpOnly` 是不许退回：连不上就直接报错。用来确认"到底是
        // / UDP 这条路不通，还是服务端根本没开"。
        enum class Transport
        {
            PreferUdp = 0,
            TcpOnly = 1,
            UdpOnly = 2,
        };

        QString host;
        quint16 port = 51137;
        QByteArray psk;

        // / 发现广播里读到的机器指纹（32 字节）。服务端拿它和自己的
        // / `uname -a` 哈希比对；空 = 没发现过，服务端会直接拒绝握手。
        QByteArray connect;

        QString deviceName = QStringLiteral("Qt-Client");
        QSize screen{1920, 1200};

        int fps = 60;
        int bitrateKbps = 0;  // 0 = AUTO
        int width = 0;        // 0 = 让服务端推导
        int height = 0;
        int codecPref = proto::kPrefAuto;
        bool mirror = false;
        bool clipboard = true;  // 建剪贴板通道（端口 +2）
        // / 画面传输方式，见上方 `Transport` 的说明。默认 UDP 优先。
        Transport transport = Transport::PreferUdp;
        uint8_t caps = proto::kCapPointerInput;
    };

    // / 一条投屏会话：握手 → 解密 → 视频帧；同时承载输入通道与音频通道。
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

        // 输入（坐标已归一化到 [0,1]，与视频空间一致）
        void pointerMove(float nx, float ny);
        void pointerButton(int index, bool pressed);
        void pointerAxis(float dx, float dy);
        void keyPress(uint32_t codepoint);
        // / 物理键位：usage 是 USB HID 用法码（0x04..0xE7），pressed 区分按下/松开。
        // / 修饰键也发独立 usage（0xE0..0xE7），这样 Ctrl+C / Alt+Tab 才成立。
        void keyHid(uint8_t usage, bool pressed);
        // / 依次按下、再逆序松开一组 HID usage —— 用来发 Alt+Tab 这类
        // / 本机桌面会截获的组合键。每步间隔 15 ms，太密会被远端合并。
        void tapKeys(const QList<uint8_t> &usages);
        void setAudioRoute(int mode);   // 0=两边都有声 1=只有客户端有声
        void requestPower(int action);  // 1=重启 2=关机

    signals:
        void stateChanged(tl::Session::State state, const QString &detail);
        void frameReady(const QByteArray &payload, int codec);
        void statsUpdated(const tl::StreamStats &stats);
        void logLine(const QString &line);

    private:
        void onConnected();
        void onReadyRead();
        void onSocketError();
        void sendInput(uint8_t type, const QByteArray &plain);
        void setState(State s, const QString &detail = {});

        // / 握手应答里带回了服务端坐标 → 试一次打洞。成功返回 true，
        // / 之后帧从 UDP 来；失败返回 false，TCP 那条流继续用。
        bool tryUdp(const QByteArray &coordinate);
        // / UDP 侧解出的明文帧（已由 tlstream 加密过，这里只验完整性）。
        void onUdpFrame(const QByteArray &payload);

        QTcpSocket sock_;
        QByteArray rx_;
        QByteArray handshake_;
        QTimer extTimer_;
        QTimer heartbeat_;

        SessionOptions opt_;
        QByteArray clientNonce_;
        std::unique_ptr<crypto::Cryptor> cryptor_;
        std::unique_ptr<crypto::Verifier> verifier_;
        crypto::SessionKeys keys_;
        State state_ = State::Idle;
        QSize streamSize_;
        int codec_ = 0;

        // 音频通道（server_port + 3）
        QTcpSocket audioSock_;
        QByteArray audioRx_;
        QByteArray audioNonce_;
        std::unique_ptr<crypto::Verifier> audioVerifier_;
        std::unique_ptr<QAudioSink> audioSink_;
        QIODevice *audioDev_ = nullptr;

        // 带宽/链路统计：服务端每秒往客户端 8766 打一条 JSON
        QUdpSocket statsSock_;

        // 剪贴板通道（server_port + 2）：纯文本双向同步，连不上不影响画面
        std::unique_ptr<ClipboardSync> clipboard_;

        // UDP 直连（打洞）。只在握手应答带回坐标、且打洞成功时才启用。
        // 输入/音频/剪贴板仍然走 TCP —— 它们是低带宽小包，丢了 TCP 的
        // 顺序保证反而是负担，而画面这条路才是真正需要绕过 TCP 的。
        std::unique_ptr<UdpTransport> udp_;
        // / UDP 已经接通：TCP 那条流不再产出帧。
        bool udpOpen_ = false;
    };
}  // namespace tl
