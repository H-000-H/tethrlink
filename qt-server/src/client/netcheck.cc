#include "client/netcheck.hh"

#include <QNetworkAddressEntry>
#include <QNetworkInterface>
#include <QTcpSocket>
#include <QTimer>

namespace tl
{
    namespace
    {
        // / 100.64.0.0/10 —— Tailscale 用的 CGNAT 段
        bool inCgnat(const QHostAddress &a)
        {
            if (a.protocol() != QAbstractSocket::IPv4Protocol)
                return false;
            const quint32 v = a.toIPv4Address();
            return (v & 0xFFC00000u) == 0x64400000u;  // 100.64.0.0/10
        }

        // / 网卡名/描述里出现这些词就当它是 USB 网络共享。
        // / /// Linux 上 USB 网卡会被 systemd 命名为 `enx<mac>` 或 `enp0s20f0u*`
        // / （`u` 后面是 USB 端口号）；Windows 上叫 "Remote NDIS based Internet
        // / Sharing Device"；macOS 是 "en5" 之类，没有可靠特征，只能靠地址段。
        bool looksUsb(const QNetworkInterface &iface)
        {
            const QString name = iface.name().toLower();
            const QString human = iface.humanReadableName().toLower();
            static const char *kMarks[] = {"enx", "rndis", "usb", "ncm", "remote ndis", "android"};
            for (const char *m : kMarks)
            {
                const QString mark = QString::fromLatin1(m);
                if (name.contains(mark) || human.contains(mark))
                    return true;
            }
            // enp0s20f0u1u4 这类：`u` + 数字表示挂在 USB 端口上
            int u = name.indexOf(QLatin1Char('u'));
            while (u > 0 && u + 1 < name.size())
            {
                if (name.at(u + 1).isDigit() && name.startsWith(QStringLiteral("enp")))
                    return true;
                u = name.indexOf(QLatin1Char('u'), u + 1);
            }
            return false;
        }
    }  // namespace

    QString NetLink::kindName() const
    {
        switch (kind)
        {
        case Usb: return QStringLiteral("USB 网络共享");
        case Tailscale: return QStringLiteral("VPN 组网");
        case Lan: return QStringLiteral("局域网");
        case Loopback: return QStringLiteral("本机回环");
        case Other: return QStringLiteral("其他");
        }
        return QStringLiteral("其他");
    }

    QString NetLink::subnetPrefix() const
    {
        const QStringList parts = addr.split(QLatin1Char('.'));
        if (parts.size() != 4)
            return {};
        return parts.at(0) + QLatin1Char('.') + parts.at(1) + QLatin1Char('.') + parts.at(2)
             + QLatin1Char('.');
    }

    QVector<NetLink> localLinks()
    {
        QVector<NetLink> out;
        for (const QNetworkInterface &iface : QNetworkInterface::allInterfaces())
        {
            const auto flags = iface.flags();
            if (!(flags & QNetworkInterface::IsUp) || !(flags & QNetworkInterface::IsRunning))
                continue;
            // Docker / 网桥 / 虚拟机的网卡不是"我能连服务端的那条路"，
            // 列出来只会让"本机链路"那行变成噪音。
            // name() 在 Wine/Windows 上可能是 {GUID} 这种，真正可读的名字在
            // humanReadableName()（Linux 上是 "docker0"，Windows 上是中文网卡名）
            const QString lowName =
                (iface.name() + QLatin1Char('|') + iface.humanReadableName()).toLower();
            static const char *kVirtual[] = {"docker", "br-", "veth",  "virbr",
                                             "lxc",    "cni", "vmnet", "vboxnet"};
            bool virtualIface = false;
            for (const char *v : kVirtual)
                if (lowName.contains(QString::fromLatin1(v)))
                {
                    virtualIface = true;
                    break;
                }
            if (virtualIface)
                continue;
            const QString rawName = iface.name().toLower();
            bool vpnOverlayIface = false;
            if (!rawName.startsWith(QStringLiteral("eth")))
            {
                static const char *kVpn[] = {"tun",     "tap",    "utun",   "tailscale",
                                             "wg",      "zt",     "et",     "easytier",
                                             "netbird", "nebula", "wintun", "vpn"};
                for (const char *p : kVpn)
                    if (rawName.startsWith(QString::fromLatin1(p))
                        || lowName.contains(QString::fromLatin1(p)))
                    {
                        vpnOverlayIface = true;
                        break;
                    }
            }
            for (const QNetworkAddressEntry &e : iface.addressEntries())
            {
                const QHostAddress a = e.ip();
                if (a.protocol() != QAbstractSocket::IPv4Protocol)
                    continue;

                NetLink link;
                link.iface =
                    iface.humanReadableName().isEmpty() ? iface.name() : iface.humanReadableName();
                link.addr = a.toString();
                link.prefix = e.prefixLength();

                if (flags & QNetworkInterface::IsLoopBack)
                    link.kind = NetLink::Loopback;
                else if (inCgnat(a) || vpnOverlayIface)
                    link.kind = NetLink::
                        Tailscale;  // 虚拟组网（EasyTier / Tailscale / ZeroTier / WireGuard）
                else if (looksUsb(iface))
                    link.kind = NetLink::Usb;
                else if (a.isInSubnet(QHostAddress(QStringLiteral("10.0.0.0")), 8)
                         || a.isInSubnet(QHostAddress(QStringLiteral("172.16.0.0")), 12)
                         || a.isInSubnet(QHostAddress(QStringLiteral("192.168.0.0")), 16))
                    link.kind = NetLink::Lan;
                else
                    link.kind = NetLink::Other;
                out.append(link);
            }
        }
        return out;
    }

    QString stripPort(const QString &host)
    {
        QString h = host.trimmed();
        if (h.startsWith(QLatin1Char('[')))  // [::1]:51137
        {
            const int end = h.indexOf(QLatin1Char(']'));
            return end > 0 ? h.mid(1, end - 1) : h;
        }
        // 只有出现一个冒号才算 ip:port（IPv6 会有多个，原样返回）
        if (h.count(QLatin1Char(':')) == 1)
            return h.section(QLatin1Char(':'), 0, 0);
        return h;
    }

    namespace
    {
        // / 手机/平板的 USB 网络共享网段基本是固定的：
        // / Android 共享给对端常用 192.168.42.0/24（部分机型 192.168.49.x），
        // / iPhone 是 172.20.10.0/28。本机没有那条网卡时也能靠这个认出来 ——
        // / 用户填了地址才插线的情况很常见，那时本机网卡可能还没拿到地址。
        bool looksUsbSubnet(const QHostAddress &a)
        {
            static const char *kUsbNets[] = {"192.168.42.0", "192.168.49.0", "172.20.10.0"};
            static const int kPrefix[] = {24, 24, 28};
            for (int i = 0; i < 3; ++i)
            {
                QHostAddress net(QString::fromLatin1(kUsbNets[i]));
                if (!net.isNull() && a.isInSubnet(net, kPrefix[i]))
                    return true;
            }
            return false;
        }
    }  // namespace

    NetLink::Kind classifyAddress(const QString &host)
    {
        const QString h = stripPort(host).toLower();
        if (h.isEmpty())
            return NetLink::Other;
        if (h == QStringLiteral("localhost") || h == QStringLiteral("::1"))
            return NetLink::Loopback;

        QHostAddress a(h);
        if (a.isNull())
            return NetLink::Other;  // 域名：只能当"其他"，没法判断走哪条路
        if (a.protocol() == QAbstractSocket::IPv4Protocol)
        {
            if (a.isLoopback())
                return NetLink::Loopback;
            if (inCgnat(a))
                return NetLink::Tailscale;
            if (looksUsbSubnet(a))
                return NetLink::Usb;
        }
        // 和本机某条链路同网段 → 按那条链路的类型算
        for (const NetLink &l : localLinks())
        {
            QHostAddress local(l.addr);
            if (local.isNull() || a.protocol() != local.protocol())
                continue;
            if (a.isInSubnet(local, l.prefix > 0 ? l.prefix : 24))
                return l.kind;
        }
        return NetLink::Other;
    }

    /** ── SubnetScanner ─────────────────────────────────────────────────────── */
    SubnetScanner::SubnetScanner(QObject *parent) : QObject(parent) {}

    SubnetScanner::~SubnetScanner()
    {
        cancel();
    }

    void SubnetScanner::cancel()
    {
        running_ = false;
        verifying_ = 0;
        queue_.clear();
        const auto live = live_;
        live_.clear();
        for (QTcpSocket *s : live)
        {
            s->disconnect(this);
            s->abort();
            s->deleteLater();
        }
    }

    void SubnetScanner::scan(const QString &localAddr, quint16 port)
    {
        cancel();
        QHostAddress local(localAddr);
        if (local.isNull() || local.protocol() != QAbstractSocket::IPv4Protocol)
        {
            emit finished(0);
            return;
        }
        const QStringList parts = localAddr.split(QLatin1Char('.'));
        if (parts.size() != 4)
        {
            emit finished(0);
            return;
        }

        port_ = port;
        found_ = 0;
        running_ = true;
        const QString prefix = parts.at(0) + QLatin1Char('.') + parts.at(1) + QLatin1Char('.')
                             + parts.at(2) + QLatin1Char('.');

        // 连本机地址一起扫：同机调试时服务端就在这个地址上，
        // 把它排除掉反而会漏掉最常见的一种情况。
        for (int i = 1; i < 255; ++i)
            queue_.append(prefix + QString::number(i));
        pump();
    }

    void SubnetScanner::pump()
    {
        if (!running_)
            return;
        constexpr int kConcurrent = 16;

        while (live_.size() < kConcurrent && !queue_.isEmpty())
        {
            const QString ip = queue_.takeFirst();
            auto *s = new QTcpSocket(this);
            live_.append(s);

            auto *guard = new QTimer(s);
            guard->setSingleShot(true);
            guard->setInterval(350);

            connect(guard, &QTimer::timeout, s, [this, s] {
                if (!live_.contains(s))
                    return;
                s->abort();
                const int i = live_.indexOf(s);
                if (i >= 0)
                    live_.removeAt(i);
                s->deleteLater();
                pump();
            });
            connect(s, &QTcpSocket::connected, this, [this, s, ip] {
                if (!live_.contains(s))
                    return;
                // 端口通了先别急着报：交给 verifyCandidate 用测速端口确认身份
                s->abort();
                const int i = live_.indexOf(s);
                if (i >= 0)
                    live_.removeAt(i);
                s->deleteLater();
                verifyCandidate(ip);
                pump();
            });
            connect(s, &QTcpSocket::errorOccurred, this, [this, s](auto) {
                if (!live_.contains(s))
                    return;
                const int i = live_.indexOf(s);
                if (i >= 0)
                    live_.removeAt(i);
                s->deleteLater();
                pump();
            });

            guard->start();
            s->connectToHost(ip, port_);
        }

        if (live_.isEmpty() && queue_.isEmpty() && verifying_ == 0)
        {
            running_ = false;
            emit finished(found_);
        }
    }

    void SubnetScanner::verifyCandidate(const QString &ip)
    {
        auto *v = new QTcpSocket(this);
        auto got = std::make_shared<int>(0);
        auto *t = new QTimer(v);
        t->setSingleShot(true);
        t->setInterval(600);
        ++verifying_;

        connect(v, &QTcpSocket::readyRead, v, [v, got] { *got += int(v->readAll().size()); });
        connect(t, &QTimer::timeout, this, [this, v, got, ip] {
            v->abort();
            v->deleteLater();
            if (!running_)
                return;  // 本期扫描已被取消/已结束：不要再动计数
            const bool isServer = *got >= 512;
            if (isServer)
            {
                ++found_;
                emit found(ip);
            }
            --verifying_;
            pump();  // 全部候选都验证完就收尾
        });
        connect(v, &QTcpSocket::errorOccurred, this, [this, v](auto) {
            // 连不上/被拒：等 timer 到点统一收尾，避免两条路各减一次
            v->setProperty("dead", true);
        });

        t->start();
        v->connectToHost(ip, quint16(port_ + 1));
    }
}  // namespace tl
