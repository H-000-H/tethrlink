#include "client/udptransport.hh"

#include <QCoreApplication>
#include <QEventLoop>
#include <QNetworkProxy>
#include <QTimer>

namespace tl
{
    namespace
    {
        constexpr int kPingIntervalMs = 2000;
        constexpr int kNackIntervalMs = 15;   // 缺片时最快 15ms 补一次
        constexpr int kSilentLimitMs = 6000;  // 6 秒没有任何数据 = 断线
    }  // namespace

    UdpTransport::UdpTransport(QObject *parent) : QObject(parent)
    {
        // 与 p2p 同样的理由：打洞必须让本机 NAT 建映射，走代理就全废了。
        sock_.setProxy(QNetworkProxy(QNetworkProxy::NoProxy));
        connect(&sock_, &QUdpSocket::readyRead, this, &UdpTransport::onDatagram);

        // 客户端角色：只发 Ping，不主动推数据
        auto *ping = new QTimer(this);
        ping->setInterval(kPingIntervalMs);
        connect(ping, &QTimer::timeout, this, &UdpTransport::sendPing);
        ping->start();

        auto *nack = new QTimer(this);
        nack->setInterval(kNackIntervalMs);
        connect(nack, &QTimer::timeout, this, &UdpTransport::pumpNacks);
        nack->start();
    }

    UdpTransport::~UdpTransport()
    {
        stop();
    }

    bool UdpTransport::bindLocal(quint16 port)
    {
        bound_ = sock_.bind(QHostAddress::AnyIPv4, port,
                            QUdpSocket::ShareAddress | QUdpSocket::ReuseAddressHint);
        if (!bound_)
            emit logLine(
                QStringLiteral("UDP 绑定失败：%1（P2P 不可用，走 TCP）").arg(sock_.errorString()));
        return bound_;
    }

    void UdpTransport::setKeys(const crypto::SessionKeys &keys)
    {
        keys_ = keys;
        rx_.setKeys(keys);
        hasKeys_ = true;
    }

    void UdpTransport::setPeer(const p2p::Endpoint &peer)
    {
        peer_ = peer;
    }

    bool UdpTransport::punch(const p2p::Endpoint &hole, int timeoutMs)
    {
        if (!bound_ && !bindLocal())
            return false;
        if (!hole.valid())
        {
            emit logLine(QStringLiteral("对端端点无效，跳过 UDP"));
            return false;
        }

        // 同网段（USB 共享 / 同一 Wi-Fi / Tailscale）时**不做 STUN**：
        // 那一步只是为了在排障时说清"我这侧有没有公网出口"，而直连场景
        // 根本不经过 NAT，等它 800ms 是纯粹的白等。判据用地址所属子网，
        // 不看 IP 前缀 —— Tailscale 的 100.x 和 USB 的 192.168.42.x 都
        // 不是靠前缀能判断的。
        const bool direct = p2p::isSameSubnet(hole.addr);
        if (direct)
            emit logLine(QStringLiteral("对端在本地网段，直接发 UDP（免打洞）"));
        else
        {
            external_ = p2p::resolveMapping(sock_, 800).value_or(p2p::Endpoint{});
            if (external_.valid())
                emit logLine(QStringLiteral("本机公网映射：%1").arg(external_.toString()));
            else
                emit logLine(QStringLiteral("本机没有可用的公网映射（STUN 未响应）"));
        }

        peer_ = hole;
        // 先往对端发包：NAT 场景下这是开洞，直连场景下这同时是第一包
        // 数据 —— 服务端收到任何东西才会开始推帧。
        const qint64 deadline = QDateTime::currentMSecsSinceEpoch() + timeoutMs;
        static const QByteArray kPoke = QByteArrayLiteral("TLP2P");
        while (QDateTime::currentMSecsSinceEpoch() < deadline)
        {
            sock_.writeDatagram(kPoke, hole.addr, hole.port);
            // **必须走事件循环**，不能 waitForReadyRead：
            // waitForReadyRead 会自己把已到达的数据报读进内核缓冲以外的
            // 地方，readyRead 就再也不会为这批包触发了 —— 于是 onDatagram
            // 收不到、open_ 永远不置位、帧却已经被 rx_ 里那条路错过了。
            // processEvents 让 readyRead 正常分发，收包逻辑只有一处。
            QCoreApplication::processEvents(QEventLoop::AllEvents, 120);
            if (open_)
            {
                emit logLine(QStringLiteral("UDP 已连通（对端 %1）").arg(hole.toString()));
                return true;
            }
        }
        emit logLine(QStringLiteral("UDP 超时（%1 ms 内未收到对端任何数据）").arg(timeoutMs));
        return false;
    }

    void UdpTransport::start()
    {
        standby_ = false;
        open_ = true;
        lastRecv_.start();
        lastPing_.start();
        lastNack_.start();
        silentRounds_ = 0;
    }

    void UdpTransport::stop()
    {
        standby_ = false;
        open_ = false;
        rx_.reset();
    }

    void UdpTransport::setStandby(bool on)
    {
        standby_ = on;
        if (on)
        {
            open_ = false;
            rx_.reset();
        }
        else
        {
            rx_.reset();
            open_ = true;
            lastRecv_.start();
            lastPing_.start();
            lastNack_.start();
            silentRounds_ = 0;
        }
    }

    void UdpTransport::onDatagram()
    {
        while (sock_.hasPendingDatagrams())
        {
            QByteArray buf(int(sock_.pendingDatagramSize()), '\0');
            QHostAddress from;
            quint16 fromPort = 0;
            const qint64 n = sock_.readDatagram(buf.data(), buf.size(), &from, &fromPort);
            if (n < 0)
                continue;
            buf.resize(int(n));

            // 洞打开之后只认这一个对端。不设这个限制的话，任何能往这个
            // 端口发包的主机都有一份 CPU 要烧（验签虽然过不了，但 HMAC
            // 本身就要算）。
            if (!standby_ && peer_.valid() && fromPort != peer_.port)
                continue;

            if (buf.startsWith(QByteArrayLiteral("TLU1")))
            {
                // 待机或活跃状态下收到服务端探测 PING（type=3）都立即回 PONG（type=4，保留 seq），
                // 让服务端在冷却到期后能验证 P2P 恢复并无损切回 UDP。
                if (hasKeys_ && buf.size() >= rudp::kHeaderLen + rudp::kMacLen
                    && quint8(buf.at(4)) == rudp::Ping)
                {
                    const QByteArray body = buf.left(buf.size() - rudp::kMacLen);
                    const QByteArray mac = buf.right(rudp::kMacLen);
                    if (crypto::hmacSha256(keys_.mac, body).left(rudp::kMacLen) == mac)
                    {
                        QByteArray pong = body.left(rudp::kHeaderLen);
                        pong[4] = char(rudp::Pong);
                        pong[5] = 0;
                        // body_len 置 0
                        pong[22] = 0;
                        pong[23] = 0;
                        pong += crypto::hmacSha256(keys_.mac, pong).left(rudp::kMacLen);
                        sock_.writeDatagram(pong, from, fromPort);
                        if (standby_)
                            peer_ = p2p::Endpoint{from, fromPort};
                        lastRecv_.restart();
                        continue;
                    }
                }
                if (standby_)
                    continue;
                // 收到合法 RUDP 包就算洞通了。置位放在喂包**之前**：
                // punch() 就是靠观察这个标志从 false 变 true 来判断成功，
                // 而这个包里可能就带着第一批视频片，得让它们照常入队。
                if (!open_)
                {
                    open_ = true;
                    lastRecv_.start();
                    lastPing_.start();
                    lastNack_.start();
                }
                lastRecv_.restart();
                bool needKey = false;
                const auto frames = rx_.feed(buf, &needKey);
                for (const auto &f : frames)
                    emit frameReady(f);
                if (needKey)
                {
                    emit keyframeNeeded();
                    emit logLine(QStringLiteral("丢帧，已请求补发关键帧"));
                }
                silentRounds_ = 0;
            }
            else if (buf.startsWith(QByteArrayLiteral("TLP2P")))
            {
                // 对端还在捅洞（打洞阶段），回一个让它也能确认
                sock_.writeDatagram(QByteArrayLiteral("TLP2P"), from, fromPort);
            }
        }
    }

    void UdpTransport::pumpNacks()
    {
        if (!open_ || !hasKeys_)
            return;
        // 缺片时每 15ms 催一次；没有缺片时 pendingNacks 返回空，
        // 这里就不发 —— 不做事比周期性乱发更省上行。
        if (lastRecv_.isValid() && lastRecv_.elapsed() > kSilentLimitMs)
        {
            if (++silentRounds_ >= 2)
            {
                open_ = false;
                emit lost();
                return;
            }
        }
        for (const auto &nack : rx_.pendingNacks())
            sock_.writeDatagram(nack, peer_.addr, peer_.port);
    }

    void UdpTransport::sendPing()
    {
        if (!open_ || !peer_.valid())
            return;
        // Ping 用和视频同一个头部结构，服务端按 type 分发。
        // 这里直接构造一个空载荷的 Data 报文太重，单独拼一个最小控制包：
        // 服务端 _Codec.open_packet 会做同样的 MAC 校验。
        QByteArray pkt;
        pkt.append("TLU1", 4);
        pkt.append(char(rudp::Ping));
        pkt.append(char(0));
        const quint32 zero = 0;
        for (int i = 0; i < 2; ++i)  // seq, base
        {
            pkt.append(char(zero >> 24));
            pkt.append(char((zero >> 16) & 0xff));
            pkt.append(char((zero >> 8) & 0xff));
            pkt.append(char(zero & 0xff));
        }
        pkt.append(char(zero >> 24));
        pkt.append(char((zero >> 16) & 0xff));
        pkt.append(char((zero >> 8) & 0xff));
        pkt.append(char(zero & 0xff));
        pkt.append(char(0));
        pkt.append(char(0));  // index
        pkt.append(char(0));
        pkt.append(char(0));  // total
        pkt.append(char(0));
        pkt.append(char(0));  // len
        pkt.append(char(0));
        pkt.append(char(0));  // rsv
        if (hasKeys_)
        {
            const QByteArray mac = crypto::hmacSha256(keys_.mac, pkt).left(rudp::kMacLen);
            pkt.append(mac);
        }
        sock_.writeDatagram(pkt, peer_.addr, peer_.port);
    }
}  // namespace tl
