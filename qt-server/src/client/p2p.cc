#include "client/p2p.hh"

#include <QDateTime>
#include <QNetworkInterface>
#include <QNetworkProxy>
#include <QRandomGenerator>
#include <QThread>
#include <QUdpSocket>
#include <QtEndian>

#include <cstring>

namespace tl::p2p
{
    namespace
    {
        // 公共 STUN 服务器。前两个优先：它们在国内可达性最好；后两个是
        // 备用（stun.cloudflare.com 实测可用但偶发返回 0.0.0.0）。
        // 只用于**发现**自己映射到哪儿，不承载任何业务流量。
        struct StunServer
        {
            const char *host;
            quint16 port;
        };
        // 使用可直接解析的 IPv4 字面量（QHostAddress 不解析域名）并覆盖多个出口；
        // 失效节点只作为末尾兜底，首个可达节点即可返回。
        constexpr std::array<StunServer, 8> kStun{{
            {"106.12.251.193", 3478},
            {"77.72.169.211", 3478},
            {"46.225.95.169", 443},
            {"144.76.136.87", 3478},
            {"5.39.72.109", 3478},
            {"212.53.40.40", 3478},
            {"176.31.202.28", 3478},
            {"108.131.146.111", 3478},
        }};

        constexpr quint16 kStunMagicCookieHi = 0x2112;
        constexpr quint16 kStunMagicCookieLo = 0xA442;
        constexpr quint16 kAttrMappedAddress = 0x0001;
        constexpr quint16 kAttrXorMapped = 0x0020;
        constexpr quint16 kBindingRequest = 0x0001;

        // / 解析一个 STUN Binding Response，取映射地址。
        // / 优先 XOR-MAPPED-ADDRESS（0x0020），没有才退回 MAPPED-ADDRESS。
        std::optional<Endpoint> parseResponse(const char *data, int len)
        {
            if (len < 20)
                return std::nullopt;
            const auto *p = reinterpret_cast<const quint8 *>(data);
            const quint16 msgType = quint16((p[0] << 8) | p[1]);
            if ((msgType & 0x3F80) != 0x0100)  // 只接受 success response
                return std::nullopt;
            const quint16 msgLen = quint16((p[2] << 8) | p[3]);
            if (msgLen + 20 > len)
                return std::nullopt;
            if (((p[4] << 8) | p[5]) != kStunMagicCookieHi
                || ((p[6] << 8) | p[7]) != kStunMagicCookieLo)
                return std::nullopt;

            // transaction id 从 offset 8 开始 12 字节，XOR 时用它前 4 字节异或 IP
            const quint8 *tid = p + 8;
            std::optional<Endpoint> mapped;

            int off = 20;
            const int end = 20 + msgLen;
            while (off + 4 <= end)
            {
                const quint16 type = quint16((p[off] << 8) | p[off + 1]);
                const quint16 alen = quint16((p[off + 2] << 8) | p[off + 3]);
                const quint8 *v = p + off + 4;
                if (off + 4 + alen > end)
                    break;
                if ((type == kAttrXorMapped || type == kAttrMappedAddress) && alen >= 8
                    && v[1] == 0x01)  // family = IPv4
                {
                    quint16 port = quint16((v[2] << 8) | v[3]);
                    quint8 ip[4] = {v[4], v[5], v[6], v[7]};
                    if (type == kAttrXorMapped)
                    {
                        port ^= 0x2112;
                        ip[0] ^= tid[0];
                        ip[1] ^= tid[1];
                        ip[2] ^= tid[2];
                        ip[3] ^= tid[3];
                    }
                    Endpoint e;
                    e.addr = QHostAddress(quint32(ip[0]) << 24 | quint32(ip[1]) << 16
                                          | quint32(ip[2]) << 8 | quint32(ip[3]));
                    e.port = port;
                    if (type == kAttrXorMapped)
                        return e;  // 优先级更高，直接返回
                    mapped = e;
                }
                // 属性按 4 字节对齐
                off += 4 + alen + ((4 - (alen % 4)) % 4);
            }
            return mapped;
        }

        // / UDP socket 一律**不走代理**。
        // / /// 这不是洁癖：打洞的全部意义是让本机 NAT 建立映射，而代理会把这个
        // / 连接接过去，NAT 映射就成了代理的、不是我们的，公网端口拿到的是
        // / 代理的出口 —— 打洞必然失败。系统里只要配了任何 SOCKS/HTTP 代理
        // / （哪怕是 IDE 塞进来的），QUdpSocket 默认就会跟过去，所以每个
        // / socket 都必须显式设成 NoProxy。
        void noProxy(QUdpSocket &s)
        {
            s.setProxy(QNetworkProxy(QNetworkProxy::NoProxy));
        }

        // / 对已 bind 的 socket 打一次 Binding Request，读回包。
        std::optional<Endpoint> bindOnce(QUdpSocket &sock, const StunServer &srv, int timeoutMs)
        {
            QByteArray req(20, '\0');
            req[0] = char(kBindingRequest >> 8);
            req[1] = char(kBindingRequest & 0xff);
            // length = 0
            req[4] = char(kStunMagicCookieHi >> 8);
            req[5] = char(kStunMagicCookieHi & 0xff);
            req[6] = char(kStunMagicCookieLo >> 8);
            req[7] = char(kStunMagicCookieLo & 0xff);
            for (int i = 8; i < 20; ++i)
                req[i] = char(QRandomGenerator::global()->bounded(256));

            const auto host = QHostAddress(QString::fromLatin1(srv.host));
            if (host.isNull())
                return std::nullopt;

            sock.writeDatagram(req, host, srv.port);
            const qint64 deadline = QDateTime::currentMSecsSinceEpoch() + timeoutMs;
            while (QDateTime::currentMSecsSinceEpoch() < deadline)
            {
                const qint64 left = deadline - QDateTime::currentMSecsSinceEpoch();
                if (!sock.waitForReadyRead(int(qMax<qint64>(1, qMin<qint64>(left, 400)))))
                    continue;
                while (sock.hasPendingDatagrams())
                {
                    QByteArray buf(int(sock.pendingDatagramSize()), '\0');
                    sock.readDatagram(buf.data(), buf.size());
                    if (auto e = parseResponse(buf.constData(), buf.size()))
                        return e;
                }
            }
            return std::nullopt;
        }

        // / 在给定 socket 上依次试各个 STUN 服务器。
        std::optional<Endpoint> resolveOn(QUdpSocket &sock, int timeoutMs)
        {
            for (const auto &s : kStun)
                if (auto e = bindOnce(sock, s, timeoutMs))
                    return e;
            return std::nullopt;
        }
    }  // namespace

    std::optional<Endpoint> resolveMapping(QUdpSocket &sock, int timeoutMs)
    {
        noProxy(sock);
        return resolveOn(sock, timeoutMs);
    }

    MappingInfo probeMapping(int timeoutMs)
    {
        MappingInfo info;
        // 两个独立 socket 各测一次。注意：不能复用同一个 socket 换个端口重
        // bind —— 端口号是我们自己给的，拿到的偏移是"巧合"还是"规律"分不清。
        for (int i = 0; i < 2; ++i)
        {
            QUdpSocket s;
            noProxy(s);
            if (!s.bind(QHostAddress::AnyIPv4, 0))
            {
                info.error = QStringLiteral("无法 bind UDP socket");
                return info;
            }
            const quint16 local = s.localPort();
            auto ext = resolveOn(s, timeoutMs);
            if (!ext)
            {
                info.error = QStringLiteral("STUN 无响应（可能被网络屏蔽）");
                return info;
            }
            const int off = int(ext->port) - int(local);
            if (i == 0)
            {
                info.ok = true;
                info.offset = off;
                info.external = *ext;
                info.stable = true;  // 只有一个样本时先假定稳定
            }
            else if (off != info.offset)
            {
                // 对称型 NAT：每个目标地址映射都不同。这种打洞基本没戏，
                // 但也不能说死 —— 有些设备只是"每次 bind 不同"，同端口内
                // 仍然恒定（RFC 4787 的 Address-Dependent 映射）。
                info.stable = false;
                info.offset = off;
            }
            else
            {
                info.external = *ext;
            }
        }
        return info;
    }

    std::optional<Endpoint> resolveForPort(quint16 localPort, int timeoutMs)
    {
        QUdpSocket s;
        noProxy(s);
        if (!s.bind(QHostAddress::AnyIPv4, localPort))
            return std::nullopt;
        return resolveOn(s, timeoutMs);
    }

    bool punch(QUdpSocket &sock, const Endpoint &hole, int timeoutMs)
    {
        if (!hole.valid())
            return false;
        noProxy(sock);
        // 洞是按 (本地端口, 远端 4 元组) 记的，只有真从这个 socket 发出去
        // 才会在本地 NAT 上建出转发规则。
        static const QByteArray kPoke = QByteArrayLiteral("\x00"
                                                          "TLP2P");
        const qint64 deadline = QDateTime::currentMSecsSinceEpoch() + timeoutMs;
        while (QDateTime::currentMSecsSinceEpoch() < deadline)
        {
            if (sock.state() == QAbstractSocket::UnconnectedState)
                return false;
            // 已连上服务器后才发 POKE；未连上时 QUdpSocket 仍可 writeDatagram
            sock.writeDatagram(kPoke, hole.addr, hole.port);
            sock.waitForReadyRead(80);
            while (sock.hasPendingDatagrams())
            {
                QByteArray buf(int(sock.pendingDatagramSize()), '\0');
                sock.readDatagram(buf.data(), buf.size());
                // 任何来自该端点的字节都算洞通了；内容本身由上层协议丢弃
                if (buf.startsWith(QByteArrayLiteral("TLPONG"))
                    || buf.startsWith(QByteArrayLiteral("TLHELO"))
                    || buf.startsWith(QByteArrayLiteral("TLOK__"))
                    || buf.startsWith(QByteArrayLiteral("TLOK2_"))
                    || buf.startsWith(QByteArrayLiteral("TLP2P")))
                {
                    if (buf.startsWith(QByteArrayLiteral("TLP2P")))
                    {
                        // 对方也在打我，是"双向 poking" —— 这不是连接建立，
                        // 继续等真正的应答（PONG / OK）
                        sock.writeDatagram(QByteArrayLiteral("TLP2P"), hole.addr, hole.port);
                        continue;
                    }
                    return true;
                }
            }
        }
        return false;
    }

    QList<QString> localAddresses()
    {
        QList<QString> out;
        const auto ifaces = QNetworkInterface::allInterfaces();
        for (const auto &iface : ifaces)
        {
            const auto flags = iface.flags();
            if (!flags.testFlag(QNetworkInterface::IsUp)
                || !flags.testFlag(QNetworkInterface::IsRunning)
                || flags.testFlag(QNetworkInterface::IsLoopBack))
                continue;
            const QString name = iface.name();
            // 虚拟接口一律跳过：它们的地址对端根本不可达。
            if (name.startsWith(QStringLiteral("docker")) || name.startsWith(QStringLiteral("br-"))
                || name.startsWith(QStringLiteral("veth"))
                || name.startsWith(QStringLiteral("virbr"))
                || name.startsWith(QStringLiteral("tun")) || name.startsWith(QStringLiteral("tap")))
                continue;
            for (const auto &entry : iface.addressEntries())
            {
                if (entry.ip().protocol() != QAbstractSocket::IPv4Protocol)
                    continue;
                out.append(entry.ip().toString());
            }
        }
        return out;
    }

    bool isSameSubnet(const QHostAddress &addr)
    {
        if (addr.isNull() || addr.protocol() != QAbstractSocket::IPv4Protocol)
            return false;
        // 回环直接算同网段：自测（服务端客户端同机）和 adb reverse 场景
        // 都走这条路，让它去做 STUN 纯属浪费 800ms。
        if (addr.isLoopback())
            return true;
        const quint32 target = addr.toIPv4Address();
        const auto ifaces = QNetworkInterface::allInterfaces();
        for (const auto &iface : ifaces)
        {
            const auto flags = iface.flags();
            if (!flags.testFlag(QNetworkInterface::IsUp)
                || !flags.testFlag(QNetworkInterface::IsRunning)
                || flags.testFlag(QNetworkInterface::IsLoopBack))
                continue;
            const QString name = iface.name();
            if (name.startsWith(QStringLiteral("docker")) || name.startsWith(QStringLiteral("br-"))
                || name.startsWith(QStringLiteral("veth"))
                || name.startsWith(QStringLiteral("virbr")))
                continue;
            for (const auto &entry : iface.addressEntries())
            {
                if (entry.ip().protocol() != QAbstractSocket::IPv4Protocol)
                    continue;
                const int prefix = entry.prefixLength();
                if (prefix <= 0 || prefix > 32)
                    continue;
                // 掩码要从**高位**起连续 prefix 个 1。prefix==32 时
                // 左移 32 位在 C++ 里是未定义行为，单独处理。
                const quint32 mask = (prefix == 32) ? 0xFFFFFFFFu : (0xFFFFFFFFu << (32 - prefix));
                if ((entry.ip().toIPv4Address() & mask) == (target & mask))
                    return true;
            }
        }
        return false;
    }

    /**
     * ── PeerInfo 序列化 ─────────────────────────────────────────────────────
     * 一行纯文本，字段用 '|' 分隔，方便塞进握手的可变长扩展里：
     * TLPI1|<ext_ip>|<ext_port>|<offset>|<stable>|<localPort>|<local1,local2>
     */
    QString PeerInfo::encode() const
    {
        return QStringLiteral("TLPI1|%1|%2|%3|%4|%5|%6")
            .arg(external.valid() ? external.addr.toString() : QStringLiteral("-"))
            .arg(external.valid() ? int(external.port) : 0)
            .arg(offset)
            .arg(stable ? 1 : 0)
            .arg(int(localPort))
            .arg(localAddrs.join(QLatin1Char(',')));
    }

    std::optional<PeerInfo> PeerInfo::decode(const QByteArray &raw)
    {
        const QString s = QString::fromUtf8(raw).trimmed();
        const auto parts = s.split(QLatin1Char('|'));
        if (parts.size() < 7 || parts.at(0) != QStringLiteral("TLPI1"))
            return std::nullopt;
        PeerInfo info;
        if (parts.at(1) != QStringLiteral("-"))
            info.external.addr = QHostAddress(parts.at(1));
        bool ok = false;
        const int port = parts.at(2).toInt(&ok);
        if (ok)
            info.external.port = quint16(port);
        info.offset = parts.at(3).toInt();
        info.stable = parts.at(4) == QStringLiteral("1");
        info.localPort = quint16(parts.at(5).toUInt());
        for (const auto &a : parts.at(6).split(QLatin1Char(',')))
            if (!a.isEmpty())
                info.localAddrs.append(a);
        return info;
    }
}  // namespace tl::p2p
