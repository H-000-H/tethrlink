package com.tethrlink

import java.net.Inet4Address
import java.net.InetAddress

/**
 * 地址判定小工具：私网 / VPN 传输 / 链路标签。
 *
 * 原先散在 MainActivityV2 文件末尾（类外的顶层函数），跟 Activity 没有任何
 * 关系，却和它挤在一起 3900 行。搬到独立文件后至少能一眼看到全貌。
 */

/**
 * 是否属于常见私有局域网地址（10/8、172.16/12、192.168/16）。
 *
 * 用来区分"同网段连不上"（多为 AP 隔离）与"公网地址连不上"（多为防火墙/服务没开）。
 */
internal fun isPrivateLanAddress(host: String): Boolean {
    val p = host.trim().split('.')
    if (p.size != 4) return false
    val a = p[0].toIntOrNull() ?: return false
    val b = p[1].toIntOrNull() ?: return false
    return a == 10 || (a == 172 && b in 16..31) || (a == 192 && b == 168)
}


/**
 * 系统里当前是否存在 VPN 网络（Tailscale 属于这一类）。
 *
 * 只用于诊断提示，**不用来阻断连接**：部分 ROM 的 VPN 类型上报不准，
 * 拿它当硬条件会误杀正常连接。这里只在失败弹窗里帮用户缩小排查范围。
 */
internal fun isVpnTransportActive(ctx: android.content.Context): Boolean = try {
    val mgr = ctx.getSystemService(android.content.Context.CONNECTIVITY_SERVICE)
        as? android.net.ConnectivityManager
    @Suppress("DEPRECATION")
    mgr?.allNetworks?.any { net ->
        @Suppress("DEPRECATION")
        mgr.getNetworkCapabilities(net)
            ?.hasTransport(android.net.NetworkCapabilities.TRANSPORT_VPN) == true
    } ?: false
} catch (_: Exception) {
    false
}


/**
 * 接口名是否属于虚拟组网 / VPN 隧道接口（Tailscale、EasyTier、ZeroTier、WireGuard 等）。
 */
internal fun isVpnOverlayInterfaceName(name: String?): Boolean {
    val n = name?.lowercase() ?: return false
    if (n.isEmpty() || n.startsWith("eth") || n.startsWith("lo") ||
        n.startsWith("docker") || n.startsWith("br-") || n.startsWith("veth") ||
        n.startsWith("virbr") || n.startsWith("rmnet") || n.startsWith("wlan")
    ) return false
    return n.startsWith("tun") || n.startsWith("tap") || n.startsWith("utun") ||
        n.startsWith("tailscale") || n.startsWith("wg") || n.startsWith("zt") ||
        n.startsWith("et") || n.startsWith("easytier") || n.startsWith("netbird") ||
        n.startsWith("nebula") || n.startsWith("ppp") || n.startsWith("vpn")
}


/**
 * 本机网卡里是否存在任意虚拟组网 / VPN 接口的 IPv4 地址（含 100.64/10 CGNAT 或 tun/wg/zt/et 等）。
 */
internal fun hasLocalVpnOverlayIp(): Boolean {
    return try {
        val ifaces = java.net.NetworkInterface.getNetworkInterfaces() ?: return false
        for (iface in ifaces) {
            if (!iface.isUp || iface.isLoopback) continue
            val isOverlayIface = isVpnOverlayInterfaceName(iface.name)
            for (addr in iface.inetAddresses) {
                if (addr !is Inet4Address) continue
                val b = addr.address
                val first = b[0].toInt() and 0xFF
                val second = b[1].toInt() and 0xFF
                if (first == 127 || (first == 169 && second == 254)) continue
                if (isOverlayIface || (first == 100 && second in 64..127)) return true
            }
        }
        false
    } catch (_: Exception) {
        false
    }
}


/**
 * 兼容旧调用名：检查本机是否具备虚拟组网 / VPN（Tailscale / EasyTier / ZeroTier / WireGuard 等）地址。
 */
internal fun hasLocalTailscaleIp(): Boolean = hasLocalVpnOverlayIp()


/**
 * 判断目标 [host] 是否落在本机任意已激活的虚拟组网 / VPN（tun/wg/zt/et/tailscale）子网内。
 */
internal fun isLocalVpnOverlayPeer(host: String): Boolean {
    val h = host.trim()
    if (h.isEmpty()) return false
    val target = runCatching { InetAddress.getByName(h) }.getOrNull() as? Inet4Address ?: return false
    val tb = target.address
    return try {
        val ifaces = java.net.NetworkInterface.getNetworkInterfaces() ?: return false
        for (iface in ifaces) {
            if (!iface.isUp || iface.isLoopback) continue
            if (!isVpnOverlayInterfaceName(iface.name)) continue
            for (ia in iface.interfaceAddresses) {
                val ip = ia.address as? Inet4Address ?: continue
                val lb = ip.address
                val prefix = ia.networkPrefixLength.toInt().let { p ->
                    when {
                        p in 1..31 -> p
                        p == 32 && (lb[0].toInt() and 0xFF) == 100 && (lb[1].toInt() and 0xFF) in 64..127 -> 10
                        p == 32 -> 24
                        else -> 0
                    }
                }
                if (prefix <= 0) continue
                val full = prefix / 8
                var match = true
                for (i in 0 until full) {
                    if (lb[i] != tb[i]) { match = false; break }
                }
                val bits = prefix % 8
                if (match && bits > 0) {
                    val mask = (0xFF shl (8 - bits)) and 0xFF
                    if ((lb[full].toInt() and mask) != (tb[full].toInt() and mask)) match = false
                }
                if (match) return true
            }
        }
        false
    } catch (_: Exception) {
        false
    }
}


/**
 * 由对端地址反推**实际链路**：VPN 虚拟组网 / SSH（回环）/ 局域网 / 公网。
 *
 * 为什么不直接信模式名：模式只决定"你从哪个入口发起"，真正走哪条链路由地址决定。
 */
internal fun linkLabelFor(host: String): String? {
    val h = host.trim()
    if (h.isEmpty()) return null
    if (h == "127.0.0.1" || h == "localhost" || h == "::1") return "SSH"
    if (com.tethrlink.ui.isTailscaleAddress(h) || isLocalVpnOverlayPeer(h)) return "VPN"
    val p = h.split('.')
    if (p.size == 4) {
        val a = p[0].toIntOrNull() ?: return null
        val b = p[1].toIntOrNull() ?: return null
        if (a == 10 || (a == 172 && b in 16..31) || (a == 192 && b == 168)) return "LAN"
        return "WAN"
    }
    return null
}

