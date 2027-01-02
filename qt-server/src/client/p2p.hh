#pragma once

#include <QByteArray>
#include <QHostAddress>
#include <QList>
#include <QString>
#include <array>
#include <cstdint>
#include <optional>

class QUdpSocket;

// / NAT 穿透（UDP 打洞）。
// /
// / 为什么需要它：校园网 / 运营商 CGNAT 下，入站 TCP **新建连接**一律被丢
// / （实测：本地 51137 监听，公网端口 connect 过去，零包到达）。但同一台
// / 机器上测出来网关的端口映射偏移是**恒定**的（51137→49682、51138→49683…），
// / 且 UDP 发夹回环可用 —— 这两条加起来就意味着：只要双方各自先往自己的
// / 公网映射发一个包把 NAT 洞捅开，之后任何一端往对方的公网映射发包都能
// / 落到对方手里。整个过程不经过第三方服务器，也不需要公网 IP。
// /
// / 本模块只做"算出我的公网地址"和"把洞捅开"，不碰协议本身。
namespace tl::p2p
{
    // / 一个公网映射端点。
    struct Endpoint
    {
        QHostAddress addr;
        quint16 port = 0;
        bool valid() const { return !addr.isNull() && port != 0; }
        QString toString() const { return addr.toString() + ':' + QString::number(port); }
    };

    // / 网关端口映射偏移的探测结果。
    // / /// 偏移恒定（`stable == true`）是打洞能成立的前提。它同时给出一个非常
    // / 强的预测能力：我在本地端口 P 上的公网端口恒为 P + offset。
    struct MappingInfo
    {
        bool ok = false;      ///< 至少拿到过一次 STUN XOR-MAPPED-ADDRESS
        bool stable = false;  ///< 两次探测的偏移一致
        int offset = 0;       ///< 公网端口 - 本地端口
        Endpoint external;    ///< 探测时用的那个 socket 的公网端点
        QString error;        ///< ok == false 时的原因
    };

    // / 服务端（监听方）上报给客户端的信息。
    // / /// 服务端在**真实监听 socket 上**探测，所以 external.port 就是客户端
    // / 需要 connect 的公网端口。
    struct PeerInfo
    {
        Endpoint external;          ///< 服务端公网端点（打洞后用它连）
        QList<QString> localAddrs;  ///< 本机局域网地址（同网段时优先走这个）
        quint16 localPort = 0;      ///< 本地监听端口
        int offset = 0;             ///< 网关偏移（客户端据此预测自己的公网端口）
        bool stable = false;        ///< 偏移是否稳定

        QString encode() const;  ///< 编成一行文本塞进握手应答
        static std::optional<PeerInfo> decode(const QByteArray &raw);
    };

    /**
     * / 对单个 socket 做一次 STUN 探测（阻塞，最长 `timeoutMs`）。
     * / /// `sock` 必须是已 bind 的 UDP socket —— 探测结果就是**这个端口**映射
     * / 出去的公网端点，这是整个打洞预测的基础，用别的 socket 测就失效了。
     */
    std::optional<Endpoint> resolveMapping(QUdpSocket &sock, int timeoutMs = 1000);

    /** / 用两个临时 socket 判断网关偏移是否恒定。 */
    MappingInfo probeMapping(int timeoutMs = 1000);

    /**
     * / 在已 bind 到 `localPort` 的 socket 上探测，并算出公网端点。
     * / 服务端启动时调用一次；失败不致命（局域网 / USB 直连照样能用）。
     */
    std::optional<Endpoint> resolveForPort(quint16 localPort, int timeoutMs = 1000);

    /**
     * / 打洞：反复向 `hole` 发包，直到 `sock` 收到任何回包或超时。
     * / /// 必须在**真正要用的那个 socket** 上做 —— NAT 的洞是按 (本地端口,
     * / 远端地址) 记的，换 socket 等于换洞。返回是否收到过对方的包。
     */
    bool punch(QUdpSocket &sock, const Endpoint &hole, int timeoutMs = 2500);

    /** / 本机局域网 IPv4 地址（过滤 docker / veth / 回环），用于同网段直连。 */
    QList<QString> localAddresses();

    /**
     * / `addr` 是否与本机某个网卡处在同一子网（按**网卡自己的前缀长度**算，
     * / 不按 IP 前缀猜）。
     * / /// 这个判断的用途是省时间：同网段直连时不必做 STUN 探测，UDP 直接
     * / 发过去就行。判错了也不致命（只是多等一次 STUN 超时），所以不必
     * / 做得过分精细 —— 但**不能**用 /24 硬编码：USB 共享是 /24，而
     * / Tailscale 的 100.64/10 和大网的 /16 都不是。
     */
    bool isSameSubnet(const QHostAddress &addr);
}  // namespace tl::p2p
