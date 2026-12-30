package com.tethrlink.util

import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import java.net.Inet4Address
import java.net.NetworkInterface

/**
 * USB 线缆与网络共享（tethering）的探测。
 *
 * 从 MainActivityV2 里搬出来的：这四段逻辑都是「只问系统、不碰界面」的
 * 纯查询，混在 Activity 里时每次都要在一千六百行里翻找。
 *
 * 为什么靠网卡名而不是 ConnectivityManager：Android 的 Tethering API 是
 * 给「共享方」用的，作为被共享的一端（平板 USB 连电脑、电脑开网络共享），
 * 系统不会告诉我们「这是 USB 网络」，只能看接口名（rndis / usb / ncm）
 * 和它是否拿到了 IPv4。
 */
object UsbTether {

    /** 数据线插上了没有（不代表网络共享已开启）。 */
    fun isUsbConnected(context: Context): Boolean {
        val intent = context.registerReceiver(
            null, IntentFilter("android.hardware.usb.action.USB_STATE")
        )
        return intent?.extras?.getBoolean("connected") ?: false
    }

    /** USB 网络共享是否真的起来了（接口 up 且有 IPv4）。 */
    fun isTetherActive(): Boolean = try {
        NetworkInterface.getNetworkInterfaces()
            ?.asSequence()
            ?.any { iface ->
                iface.isUp && !iface.isLoopback &&
                isUsbIfaceName(iface.name) &&
                iface.inetAddresses.asSequence()
                    .filterIsInstance<Inet4Address>()
                    .any { !it.isLoopbackAddress }
            } ?: false
    } catch (_: Exception) {
        false
    }

    /**
     * 平板在该接口上的自身地址。
     *
     * 与 [isTetherActive] 走同一套网卡遍历，但返回地址本身 —— 扫描界面
     * 用它能直接显示「线缆这一半确实通了」，不必等服务端被发现。
     */
    fun tetherAddress(): String? = try {
        NetworkInterface.getNetworkInterfaces()
            ?.asSequence()
            ?.filter { iface -> iface.isUp && !iface.isLoopback && isUsbIfaceName(iface.name) }
            ?.flatMap { iface ->
                iface.inetAddresses.asSequence()
                    .filterIsInstance<Inet4Address>()
                    .filter { !it.isLoopbackAddress }
            }
            ?.firstOrNull()
            ?.hostAddress
    } catch (_: Exception) {
        null
    }

    /**
     * 该 IP 是否属于「非 Wi-Fi」的那张网卡（即 USB / 其他有线链路）。
     *
     * 判据是前三段一致：USB 共享网段通常是 /24，比逐位比较更能容忍两端
     * 掩码配置不一致的情况。
     */
    fun isTetherIp(ip: String): Boolean = try {
        NetworkInterface.getNetworkInterfaces()
            ?.asSequence()
            ?.filter { iface ->
                !iface.isLoopback && iface.isUp &&
                !iface.name.startsWith("wlan") &&
                !iface.name.startsWith("p2p")
            }
            ?.flatMap { iface ->
                iface.inetAddresses.asSequence()
                    .filterIsInstance<Inet4Address>()
                    .filter { !it.isLoopbackAddress }
                    .map { it.hostAddress }
            }
            ?.any { addr ->
                val p1 = addr?.split(".") ?: return@any false
                val p2 = ip.split(".")
                p1.size == 4 && p2.size == 4 &&
                p1[0] == p2[0] && p1[1] == p2[1] && p1[2] == p2[2]
            } ?: false
    } catch (_: Exception) {
        // 遍历失败时**假定是** USB：宁可让界面提示「走的是线缆」，也不要
        // 把 USB 会话误判成 Wi-Fi 而给出错误的排查方向。
        true
    }

    private fun isUsbIfaceName(name: String): Boolean =
        name.startsWith("rndis") || name.startsWith("usb") || name.startsWith("ncm")

    /**
     * 该 IP 是否与本机**某个**网卡同网段（不挑接口类型）。
     *
     * 与 [isTetherIp] 的区别只有一条：**不排除 wlan**。发现广播要按接入方式
     * 分流 —— USB 共享时只认 tether 网段（避免把同一台机器的 Wi-Fi 广播也
     * 当成"发现"），Wi-Fi 接入时则必须认 wlan 网段，否则同网段的服务端
     * 广播会被全部丢掉（客户端日志里连 "Server found" 都不会出现）。
     *
     * 判据仍是前三段一致：局域网通常是 /24，比逐位比较更能容忍两端掩码
     * 配置不一致（手机热点常见 /24 与 /16 混用）。
     *
     * 遍历失败时返回 **false**（与 [isTetherIp] 相反）：那边失败时假定"是
     * 线缆"是为了不误导排查方向；这里失败时如果返回 true，就会让 Wi-Fi
     * 模式自动连到一个来历不明的地址上，代价更大。
     */
    fun isLocalSubnetIp(ip: String): Boolean = try {
        NetworkInterface.getNetworkInterfaces()
            ?.asSequence()
            ?.filter { iface -> !iface.isLoopback && iface.isUp }
            ?.flatMap { iface ->
                iface.inetAddresses.asSequence()
                    .filterIsInstance<Inet4Address>()
                    .filter { !it.isLoopbackAddress }
                    .mapNotNull { it.hostAddress }
            }
            ?.any { addr -> sameSlash24(addr, ip) } ?: false
    } catch (_: Exception) {
        false
    }

    /** 前三段是否一致（IPv4 /24）。 */
    private fun sameSlash24(a: String, b: String): Boolean {
        val p1 = a.split(".")
        val p2 = b.split(".")
        return p1.size == 4 && p2.size == 4 &&
            p1[0] == p2[0] && p1[1] == p2[1] && p1[2] == p2[2]
    }
}
