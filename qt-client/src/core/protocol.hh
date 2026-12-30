#pragma once

#include <QByteArray>
#include <QString>
#include <cstdint>
#include <optional>

// / TethrLink 客户端侧协议常量与握手报文构造。
// / 与服务端 server/core/constants.py + protocol_ext.py 一一对应，改动必须成对。
namespace tl::proto
{
    /** 握手魔数（6 字节定长） */
    inline constexpr char kHello[] = "TLHELO";
    inline constexpr char kOk[] = "TLOK__";
    inline constexpr char kOk2[] = "TLOK2_";  // 输入协商成功
    inline constexpr char kBusy[] = "TLBUSY";
    inline constexpr char kReject[] = "TLREJ_";

    inline constexpr int kHelloHead = 30;  // magic6 + device16 + w4 + h4
    inline constexpr int kMaxDeviceName = 64;
    inline constexpr int kNonceLen = 16;
    inline constexpr int kTagLen = 8;
    inline constexpr int kVersionLen = 12;
    /** / 机器指纹：服务端 `uname -a` 的 SHA-256，32 字节原始摘要。 */
    inline constexpr int kConnectLen = 32;
    /**
     * / 控制帧哨兵：视频帧的长度前缀写成这个值表示"这不是视频，是信令"。
     * / 合帧上限 8 MiB，所以它不可能是合法帧长。子类型见 kPauseSubtypeStopped。
     */
    inline constexpr quint32 kPauseFrameMagic = 0xFFFFFFFFu;
    /** / 子类型：服务端主动停止（用户点了停止 / 关了服务端）。 */
    inline constexpr quint8 kPauseSubtypeStopped = 1;

    /**
     * 带内信令：隐私模式状态，后面跟一个字节（0/1）。
     *
     * **不是**会话结束。解析时必须跳过这 6 个字节继续读下一帧 ——
     * 落到 kPauseSubtypeStopped 那条 abort 分支上的话，PC 上一动隐私开关，
     * 桌面客户端就会自己断开。
     */
    inline constexpr quint8 kControlSubtypePrivacy = 2;
    inline constexpr int kExtFixedLen = 63;  // caps..version（中间多了 connect）
    inline constexpr int kExtLen = 79;       // + client nonce

    /** 编解码器编号：服务端握手应答里的 codec 字节 */
    inline constexpr int kCodecH264 = 1;
    inline constexpr int kCodecJpeg = 2;
    inline constexpr int kCodecH265 = 3;
    inline constexpr int kCodecAv1 = 4;

    // 客户端能力位（与服务端 CAP_* 对齐）
    inline constexpr uint8_t kCapPointerInput = 0x01;  // 要指针输入
    inline constexpr uint8_t kCapSelfCursor = 0x02;    // 自己画光标（服务端不再烧进画面）

    /** 编码偏好（扩展块 offset 10） */
    inline constexpr int kPrefAuto = 0;
    inline constexpr int kPrefH264 = 1;
    inline constexpr int kPrefJpeg = 2;
    inline constexpr int kPrefH265 = 3;
    inline constexpr int kPrefAv1 = 4;

    /** 身份：必须与服务端 CLIENT_TAG / CLIENT_VERSION 完全一致，否则 TLREJ_ */
    inline constexpr char kClientTag[] = "h-000-h";
    inline constexpr char kClientVersion[] = "v1.0.0 mod";

    // 输入消息类型
    enum InputType : uint8_t
    {
        PointerMotion = 0x01,
        PointerButton = 0x02,
        PointerAxis = 0x03,
        Keyboard = 0x04,
        KeyHid = 0x08,  // 物理键位按下/松开（带修饰键），组合键走这条
        Power = 0x05,
        AudioRoute = 0x07,
        TextInput = 0x0A,  // UTF-8 整段文本（IME commit），服务端非 ASCII 走剪贴板粘贴
        Identity = 0x10,
    };

    struct HelloOptions
    {
        QByteArray deviceId;  // 16 字节
        int screenW = 1920;
        int screenH = 1200;
        QString deviceName = QStringLiteral("Qt-Client");
    };

    struct ExtOptions
    {
        uint8_t caps = kCapPointerInput;
        int fps = 60;
        bool mirror = false;  // flags bit0
        int bitrateKbps = 0;  // 0 = AUTO
        int width = 0;        // 0 = 让服务端推导
        int height = 0;
        int codecPref = kPrefAuto;
        QByteArray clientNonce;  // 16 字节
        // / 从发现广播里读到的 connect（32 字节）。服务端会拿它和自己的
        // / `uname -a` 哈希比对；空/全零 = 没发现过，服务端会直接拒绝。
        QByteArray connect;
    };

    struct Reply
    {
        int width = 0;
        int height = 0;
        int codec = 0;
        QByteArray serverNonce;
        // / 应答尾部回显的 connect（32 字节）。客户端拿它和自己存的那份比，
        // / 不一致说明应答者不是广播里那台机器。
        QByteArray serverConnect;
        bool inputNegotiated = false;
        // / 服务端 UDP 直连坐标（`TLPI1|...` 那一行）。为空 = 服务端没开
        // / UDP 路径，客户端只能走 TCP。**只在应答后的文本行里**，前 31
        // / 字节的布局一个字节都不能动 —— 老客户端按固定偏移读。
        QByteArray udpCoordinate;
    };

    QByteArray buildHello(const HelloOptions &opt);
    QByteArray buildExtension(const ExtOptions &opt);

    /**
     * / 解析 31 字节应答（6 magic + 9 尺寸/编码 + 16 server nonce）。
     * / 返回 magic 便于调用方区分 TLBUSY / TLREJ_；失败时 magic 为空。
     * / 应答之后若跟了以 `\n` 结尾的文本行（目前只有一行 `TLPI1|...`），
     * / 会填进 `Reply::udpCoordinate` 并从 `buf` 里摘掉，剩下的字节仍是
     * / 原封不动的加密帧流。
     */
    std::optional<Reply> parseReply(QByteArray &buf, QByteArray *magic);

    /** / 输入帧：type(1) | len(1) | iv(12) | tag(16) | ct */
    QByteArray buildInputFrame(uint8_t type, const QByteArray &body, const QByteArray &iv,
                               const QByteArray &tag, const QByteArray &ct);
}  // namespace tl::proto
