package com.tethrlink.net

import java.net.Inet4Address
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.NetworkInterface

/**
 * 服务端的打洞坐标与能力声明。对应 `server-cpp/src/net/p2p.*`（Linux）、
 * `server-cpp/src/platform/win32/win32_server.cc`（Windows）与 `qt-client/src/core/p2p.hh`。
 *
 * 标准线上格式（握手应答尾部的一行 ASCII，以 '\n' 结尾）：
 *
 *     TLPI1|<ext_ip>|<ext_port>|0|<stable>|<localPort>|<local1,local2>|<caps>
 *
 * `<caps>` 含 `nt=1`（原生触控）、`uinput=1`（RUDP 带内输入）、`fmac=1`（SipHash-2-4）、
 * `ext=ip:port;...`（多出口额外公网映射）；同时兼容早期无 offset 段的 6 字段格式。
 */
class PeerCoordinate(
    /** 服务端公网端点；局域网/直连场景下可能为空。 */
    val externalIp: String?,
    val externalPort: Int,
    val stable: Boolean,
    val localPort: Int,
    /** 服务端本机的局域网地址（同网段时优先走这些）。 */
    val localAddrs: List<String>,
    /** 服务端是否原生支持多点触控注入（如 Windows InjectTouchInput，对应 Sunshine native_pen_touch）。 */
    val nativeTouch: Boolean = false,
    /** 多出口网络下服务端探测到的额外公网映射（通过 caps `ext=ip:port;...` 下发）。 */
    val extraExternals: List<Pair<String, Int>> = emptyList(),
    /** 服务端是否支持 RUDP 带内低延迟实时输入（`T_INPUT = 9`，绕过 VPN TCP 中继）。 */
    val udpInput: Boolean = false,
    /** 服务端是否支持 SipHash-2-4 快速分片校验（`fmac=1`，跳过对 GCM 密文的二次 SHA-256）。 */
    val fastMac: Boolean = false,
    /** 服务端主机平台（caps `os=linux` / `os=win`）；老服务端未下发时为 null。 */
    val hostOs: String? = null,
    /** 服务端实际用来钉定其 NAT 出口的首个 STUN 目标（caps `stun=ip:port`）；客户端发同一目标即可对齐出口。 */
    val serverStunTarget: Pair<String, Int>? = null,
) {
    val hasExternal: Boolean get() = !externalIp.isNullOrBlank() && externalPort > 0

    fun allExternals(): List<Pair<String, Int>> {
        val out = ArrayList<Pair<String, Int>>(1 + extraExternals.size)
        if (hasExternal) out.add(externalIp!! to externalPort)
        for (ep in extraExternals) {
            if (out.none { it.first == ep.first && it.second == ep.second }) out.add(ep)
        }
        return out
    }

    fun describe(): String = when {
        !hasExternal -> "无公网映射（纯局域网 / USB 直连）"
        else -> allExternals().joinToString(" / ") { "${it.first}:${it.second}" } +
            if (stable || extraExternals.isNotEmpty()) "" else "（映射可能不稳定）"
    }

    companion object {
        const val PREFIX = "TLPI1"
        const val KEY = "TLPI1"

        fun parseTrailing(raw: ByteArray, fromIndex: Int): PeerCoordinate? {
            if (fromIndex < 0 || fromIndex >= raw.size) return null
            var end = fromIndex
            while (end < raw.size && raw[end] != '\n'.code.toByte()) end++
            if (end >= raw.size) return null
            val line = String(raw, fromIndex, end - fromIndex, Charsets.US_ASCII).trim()
            return parse(line)
        }

        fun parse(line: String): PeerCoordinate? {
            val text = line.trim()
            if (!text.startsWith(PREFIX)) return null
            val parts = text.split('|')
            if (parts.size < 6) return null
            return try {
                if (parts.size >= 7) {
                    // C++ 格式：TLPI1|ip|port|offset|stable|localPort|locals[|caps]
                    val caps = if (parts.size >= 8) parts[7] else ""
                    val capItems = caps.split(',').filter { it.isNotEmpty() }
                    val extras = ArrayList<Pair<String, Int>>(4)
                    for (item in capItems) {
                        if (item.startsWith("ext=")) {
                            for (tok in item.substring(4).split(';')) {
                                val colon = tok.lastIndexOf(':')
                                if (colon <= 0) continue
                                val h = tok.substring(0, colon).trim()
                                val p = tok.substring(colon + 1).trim().toIntOrNull() ?: 0
                                if (h.isNotEmpty() && p in 1..65535) extras.add(h to p)
                            }
                        }
                    }
                    var stunTarget: Pair<String, Int>? = null
                    for (item in capItems) {
                        if (!item.startsWith("stun=")) continue
                        val tok = item.substring(5).trim()
                        val colon = tok.lastIndexOf(':')
                        if (colon <= 0) continue
                        val h = tok.substring(0, colon).trim()
                        val p = tok.substring(colon + 1).trim().toIntOrNull() ?: 0
                        if (h.isNotEmpty() && p in 1..65535) {
                            stunTarget = h to p
                            break
                        }
                    }
                    PeerCoordinate(
                        externalIp = parts[1].takeIf { it != "-" && it.isNotEmpty() },
                        externalPort = parts[2].toIntOrNull() ?: 0,
                        stable = parts[4] == "1",
                        localPort = parts[5].toIntOrNull() ?: 0,
                        localAddrs = parts[6].split(',').filter { it.isNotEmpty() },
                        nativeTouch = capItems.any { it == "nt=1" },
                        extraExternals = extras,
                        udpInput = capItems.any { it == "uinput=1" },
                        fastMac = capItems.any { it == "fmac=1" },
                        hostOs = capItems.firstOrNull { it.startsWith("os=") }?.substring(3),
                        serverStunTarget = stunTarget,
                    )
                } else {
                    PeerCoordinate(
                        externalIp = parts[1].takeIf { it != "-" && it.isNotEmpty() },
                        externalPort = parts[2].toIntOrNull() ?: 0,
                        stable = parts[3] == "1",
                        localPort = parts[4].toIntOrNull() ?: 0,
                        localAddrs = parts[5].split(',').filter { it.isNotEmpty() },
                    )
                }
            } catch (_: Exception) {
                null
            }
        }
    }
}

/** 一个 UDP 端点。 */
data class UdpEndpoint(val address: InetAddress, val port: Int) {
    val valid: Boolean get() = port in 1..65535

    fun toSocketAddress(): InetSocketAddress = InetSocketAddress(address, port)

    override fun toString(): String = "${address.hostAddress}:$port"
}

/** 同网段判断 —— UDP 该不该先做 STUN 的唯一判据。 */
object NetScope {

    /**
     * [addr] 是否与本机某个网卡处在同一子网（按**网卡自己的前缀长度**算）。
     *
     * 用途是省时间：同网段直连时不必做 STUN 探测，UDP 直接发过去就行。
     * 判错了也不致命（只是多等一次 STUN 超时），所以不必做得过分精细 ——
     * 但**不能**用 /24 硬编码：USB 共享是 /24，校园网是 /22，大网是 /16，
     * Tailscale 是 /32。写死 /24 会让"同网段"在一半场景下判错。
     *
     * 回环直接算同网段：自测（服务端客户端同机）和 `adb reverse` 场景都
     * 走这条路，让它去 STUN 纯属浪费 800ms。
     */
    fun isSameSubnet(addr: InetAddress?): Boolean {
        if (addr == null) return false
        if (addr.isLoopbackAddress) return true
        if (addr !is Inet4Address) {
            // IPv6 一侧不参与：服务端上报的坐标只有 IPv4，链路层也按 IPv4
            // 构建。真走到这里说明数据不对，保守判 false。
            return false
        }
        // CGNAT / Tailscale 100.64.0.0/10 属于 VPN 覆盖网，不能按 /16 前缀误当物理同网段直连。
        val tb = addr.address
        if (tb.size == 4 && (tb[0].toInt() and 0xFF) == 100 && (tb[1].toInt() and 0xFF) in 64..127)
            return false
        val target = addr.address
        return try {
            val ifaces = NetworkInterface.getNetworkInterfaces() ?: return false
            for (iface in ifaces) {
                if (!iface.isUp || iface.isLoopback) continue
                val name = iface.name ?: ""
                // 虚拟接口一律跳过：它们的地址对端根本不可达。
                if (name.startsWith("docker") || name.startsWith("br-") ||
                    name.startsWith("veth") || name.startsWith("virbr")
                ) continue
                // VPN 隧道接口（tun/tap/utun/wg/zt/et 等）不算物理局域网，避免把对端 VPN IP 混进 rank 0。
                if (com.tethrlink.isVpnOverlayInterfaceName(name)) continue
                for (ia in iface.interfaceAddresses) {
                    val ip = ia.address
                    if (ip !is Inet4Address) continue
                    val prefix = ia.networkPrefixLength.toInt()
                    if (prefix <= 0 || prefix > 32) continue
                    if (samePrefix(ip.address, target, prefix)) return true
                }
            }
            false
        } catch (_: Exception) {
            false
        }
    }

    /**
     * [addr] 是不是“公网/运营商级 NAT”地址 —— 即打洞成本最高的那一类。
     *
     * 只用于**排序**（谁先试、谁先放弃），不用来实现正确性。之所以需要它：
     * 打洞有总时限，先试盲投必然失败的地址就是把能通的那条路的时间挤掉。
     *
     * 判为 true 的三类：
     *  - 回环以外的私网地址**但不是本机子网内的**：跨网段的私网地址（对端
     *    背后另一个 NAT）盲投必丢；
     *  - CGNAT `100.64.0.0/10`（Tailscale 也落在这里，它的打洞要靠中继）；
     *  - 直接就是公网地址。
     */
    fun isWan(addr: InetAddress?): Boolean {
        if (addr == null) return false
        if (addr.isLoopbackAddress) return false
        if (addr !is Inet4Address) return true
        if (isSameSubnet(addr)) return false          // 同网段直连，最便宜
        val b = addr.address
        val o0 = b[0].toInt() and 0xFF
        val o1 = b[1].toInt() and 0xFF
        // 100.64.0.0/10
        if (o0 == 100 && o1 in 64..127) return true
        // 其余私网但不同子网 —— 盲投不会通，按 WAN 处理
        if (o0 == 10) return true
        if (o0 == 172 && o1 in 16..31) return true
        if (o0 == 192 && o1 == 168) return true
        return true                                    // 公网
    }

    private fun samePrefix(a: ByteArray, b: ByteArray, prefix: Int): Boolean {
        val fullBytes = prefix / 8
        for (i in 0 until fullBytes) {
            if (a[i] != b[i]) return false
        }
        val bits = prefix % 8
        if (bits == 0) return true
        val mask = (0xFF shl (8 - bits)) and 0xFF
        return (a[fullBytes].toInt() and mask) == (b[fullBytes].toInt() and mask)
    }
}
