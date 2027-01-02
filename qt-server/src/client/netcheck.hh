#pragma once

#include <QHostAddress>
#include <QObject>
#include <QString>
#include <QVector>

class QTcpSocket;
class QTimer;

namespace tl
{
    // / 本机某条链路（网卡 + IPv4）。
    // / /// "接入方式学安卓"的核心不是三个标签页，而是**知道线缆到底通没通**：
    // / 安卓那边会遍历网卡看 rndis/usb 接口有没有起来、拿到自己的 USB 地址，
    // / 界面才敢说"线缆这一半通了"。这里做同一件事，判据用网卡名而不是
    // / 「有没有网」，因为开着 Wi-Fi 时网络一直是通的，区别在于走哪张卡。
    struct NetLink
    {
        enum Kind
        {
            Usb,        ///< USB 网络共享（rndis / ncm / enx*）
            Tailscale,  ///< 100.64.0.0/10（CGNAT 段被 Tailscale 占用）
            Lan,        ///< 普通局域网 / Wi-Fi
            Loopback,
            Other,
        };

        QString iface;
        QString addr;  ///< IPv4 字符串
        Kind kind = Other;
        int prefix = 24;

        QString kindName() const;
        // / 该链路的 /24 网段前缀，例如 "192.168.42."
        QString subnetPrefix() const;
    };

    /** / 枚举本机所有可用 IPv4 链路；loopback 也返回（同机调试要用）。 */
    QVector<NetLink> localLinks();

    /** / 判断一个地址属于哪类链路（用于"填的地址和选的接入方式对不上"的提示）。 */
    NetLink::Kind classifyAddress(const QString &host);

    /** / 从任意 host 字符串里取出纯地址（去掉 :port、去掉方括号）。 */
    QString stripPort(const QString &host);

    // / 在给定本机地址所在的 /24 里找开着的服务端端口。
    // / /// 为什么需要它：USB 网络共享下 UDP 广播常常到不了（接口是点对点），
    // / 而 IP 又每次插拔都可能变（安卓那边实测 .160 → .203）。TCP 扫一遍
    // / 254 个地址是最笨也最可靠的办法，几百毫秒就能出结果。
    class SubnetScanner : public QObject
    {
        Q_OBJECT
    public:
        explicit SubnetScanner(QObject *parent = nullptr);
        ~SubnetScanner() override;

        // / 并发 24 路、单地址超时 350ms，扫完一个 /24 约 4 秒（最坏）。
        void scan(const QString &localAddr, quint16 port);
        void cancel();
        bool isRunning() const { return running_; }

    signals:
        void found(const QString &addr);
        void finished(int foundCount);

    private:
        void pump();
        // / 「TCP 能连上」不等于「那是 TethrLink」：防火墙/网关对任意端口
        // / 回 SYN-ACK 的情况很常见（校园网实测整段 /24 都"能连"，其实一个都
        // / 到不了）。真正的判据是测速端口（port+1）连上就像开水龙头一样灌数据 ——
        // / 那个特征骗不了人，且不占会话锁。
        void verifyCandidate(const QString &ip);

        QVector<QString> queue_;
        QVector<QTcpSocket *> live_;
        quint16 port_ = 51137;
        int found_ = 0;
        int verifying_ = 0;
        bool running_ = false;
    };
}  // namespace tl
