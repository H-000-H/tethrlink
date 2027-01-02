#pragma once

#include "client/crypto.hh"
#include "client/p2p.hh"
#include "client/rudp.hh"

#include <QByteArray>
#include <QElapsedTimer>
#include <QHostAddress>
#include <QList>
#include <QObject>
#include <QUdpSocket>
#include <memory>

// / UDP 直连客户端：打洞 → 收分片 → 重组 → 交给解码器。
// /
// / 与 TCP 路径的关系：**并存，不替换**。USB 共享、局域网、Tailscale 这些
// / 场景 TCP 一直好使，而且更省事（内核帮你做重传和顺序）。只有在"入站 TCP
// / 被 NAT 丢弃"时才走这条 —— 也就是说这条路径的根本目标是**跨网段**。
namespace tl
{
    class UdpTransport : public QObject
    {
        Q_OBJECT
    public:
        explicit UdpTransport(QObject *parent = nullptr);
        ~UdpTransport() override;

        // / 绑定本地端口（通常用 0 让内核挑）。返回 false 表示 UDP 完全不可用。
        bool bindLocal(quint16 port = 0);

        // / 打完洞之后才开始收。`peer` 是服务端公网映射。
        void setKeys(const crypto::SessionKeys &keys);
        void setPeer(const p2p::Endpoint &peer);

        // / 探测并打洞（阻塞，最多 `timeoutMs`）。
        // / /// 步骤：
        // / 1. 在自己的 socket 上 STUN 探测 → 知道自己的公网端口（只用于日志
        // / 与诊断；真正建链靠下一步）
        // / 2. 往 `hole` 连发 POKE —— **这一步绝不能省**：NAT 只对"我先发出去
        // / 过的对端"放行入站。不发，服务端发回来的第一个包就会被丢掉。
        // / 3. 等到服务端的第一个数据包（或 PONG）即算通
        bool punch(const p2p::Endpoint &hole, int timeoutMs = 3000);

        p2p::Endpoint external() const { return external_; }

        void start();
        void stop();
        void setStandby(bool on);

        bool isOpen() const { return open_; }
        quint64 deliveredFrames() const { return rx_.deliveredFrames(); }
        quint64 droppedFrames() const { return rx_.droppedFrames(); }

    signals:
        void frameReady(const QByteArray &payload);
        void logLine(const QString &line);
        void keyframeNeeded();
        void lost();

    private:
        void onDatagram();
        void pumpNacks();
        void sendPing();

        QUdpSocket sock_;
        bool bound_ = false;
        bool open_ = false;
        bool standby_ = false;
        bool hasKeys_ = false;
        p2p::Endpoint peer_;
        p2p::Endpoint external_;
        rudp::Receiver rx_;
        QByteArray ctlMac_;  // 只用来校验控制包，视频载荷已是密文
        crypto::SessionKeys keys_;

        QElapsedTimer lastRecv_;
        QElapsedTimer lastPing_;
        QElapsedTimer lastNack_;
        int silentRounds_ = 0;
    };
}  // namespace tl
