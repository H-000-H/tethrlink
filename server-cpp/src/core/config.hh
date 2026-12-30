#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "core/constants.hh"
#include "core/settings.hh"

namespace tethrlink::config
{

    /**
 * 用户可调参数的快照。
 * 字段的默认值必须与 `settings::kDefault*` 严格一致：一个缺失或损坏的
 * settings.json 产出的配置，要和全新安装**完全一样**，而不是某个
 * "看起来也合理"的第三值。
 */
    struct ServerConfig
    {
        // 帧率。60 是用户此前选定的值，不是故障点：
        // 扩展屏卡顿曾被归因于"帧率太高、平板解不动"，但镜像模式同样
        // 1512×1080 能稳跑 120 fps，证明解码器和 USB 链路都不是瓶颈。
        // 后来又把"mutter 给虚拟屏的 src= 只有 0~20 fps"当成真因，那条同样
        // 已作废 —— 扩展屏现在能正常供帧。
        int fps = 60;
        int quality = 90;
        // 编码格式直接用协议里的枚举，不要在这里另立一套编号：
        // 两套编号一旦漂移，症状是"选了 H.265 结果出来是 JPEG"，
        // 而日志里编码器名字看着完全正常。
        proto::CodecPref codec = proto::CodecPref::H264;
        // 启动时 settings 里选的编码器因本机缺编码器被降级成 H.264 时，
        // 记住原本要的是哪个（Auto = 没有降级）。握手时据此通知客户端，
        // 免得用户在平板上完全不知道跑的是 H.264。
        proto::CodecPref codec_downgraded_from = proto::CodecPref::Auto;
        // 0 = 按分辨率和帧率自动推导。
        int bitrate = 0;
        int h264_width = 1280;
        std::uint16_t port = proto::kPortBase;
        // 0 = 用客户端上报的设备尺寸。
        int width = 0;
        int height = 0;
        // 上次连过的设备尺寸。持久化下来是为了在还没有客户端连入时，
        // 界面也能显示一个合理的预览尺寸。
        int device_width = 0;
        int device_height = 0;
        std::string orientation = "landscape";  // "landscape" | "portrait"
        bool auto_start = false;
        // 默认**开启**输入。
        // 原值是 false（沿用"触摸是实验特性"的旧思路），但它和客户端握手是
        // **与关系**：`info.input_negotiated = wants_input && cfg.touch_enabled`。
        // 只要这里是 false，桥根本不会建 RemoteDesktop 会话、输入读线程也不会
        // 起 —— 客户端发上来的每一个触摸/按键都在建会话那一步就被丢掉了，
        // 日志里一句记录都没有。表现就是「连得上、画面正常、点了没反应」，
        // 而排查时完全看不出是协商被拒（不是授权失败，也不是注入失败）。
        // 平板当第二块屏时触控是核心功能，不该默认关掉。真不想用输入的，
        // 在 settings.json 里明确写 `"touch_enabled": false`。
        bool touch_enabled = true;

        // 「延迟高时自动降帧」开关，对应 settings.json 的 `adapt_fps`。
        // **默认关闭**：降帧是牺牲顺滑度换延迟的取舍，交回给用户决定。
        // 打开后也只会在码率已到底线、且编码持续阻塞时触发。
        bool adapt_fps = false;
        // 私密模式：关掉本机物理屏背光，投屏照常。
        // 刻意不写进 settings.json：它依赖"人就在机器旁边"这个前提，
        // 持久化下来会导致下次开机莫名其妙黑屏，非常难查。
        bool privacy_mode = false;

        /** 有效编码尺寸：显式配置优先，否则用设备上报的尺寸。 */
        [[nodiscard]] auto effective_width() const noexcept -> int
        {
            return width > 0 ? width : device_width;
        }
        [[nodiscard]] auto effective_height() const noexcept -> int
        {
            return height > 0 ? height : device_height;
        }
        /**
     * 竖屏时把长边当高。客户端和采集侧都要用同一个约定，
     * 否则画面会横竖颠倒而且两边都自认为正确。
     */
        [[nodiscard]] auto is_portrait() const noexcept -> bool
        {
            return orientation == "portrait";
        }
    };

    /**
 * 给界面读的运行状态。
 * `dropped` 和 `overflows` 是**每秒**计数，不是会话累计值。用累计值会让
 * 界面的健康判定在一次短暂抖动之后永远停在"恢复中"，而流其实早就好了 ——
 * 那比不显示判定更糟。没连接时这两个值恒为 0。
 */
    struct ServerState
    {
        bool running = false;
        bool connected = false;
        std::string client_name;
        int fps = 0;
        std::string resolution;
        // 编码名。协议里用枚举，界面和日志里用字符串，两者必须同源转换，
        // 否则界面显示的名字会和实际编码器不一致。
        std::string codec_name;
        // 当前会话**实际**是否在注入输入：既不是"客户端要了输入"，
        // 也不是"touch_enabled 打开了"，而是 RemoteInput 会话确实协商成功
        // 并配对了。没连接时恒为 false。
        bool input_active = false;
        int dropped = 0;
        int overflows = 0;
        std::uint16_t port = 0;
        // 本次/上次连接解析出来的实际尺寸。
        int active_width = 0;
        int active_height = 0;
        int device_width = 0;
        int device_height = 0;
        /**
     * 隐私模式的**真实状态**，由后端持有（配置值 + 背光实际有没有关）。
     *
     * 界面必须读这个而不是自己那份配置副本：客户端（平板）也能改这一项，
     * 只信界面副本的话，平板上开了隐私模式、电脑屏幕黑了，界面开关却还
     * 显示"关" —— 用户看到的就是"屏幕黑了但开关没动"。
     */
        bool privacy_mode = false;
    };

    /**
 * 把 settings.json 里用户显式设置过、且取值合法的字段套进配置。
 * 逐字段回退，绝不整份作废 —— 理由见 config.cc 文件头。
 * codec_downgraded（可为空）：配置要 H.265 但本机没有可用 HEVC 编码器时
 * 置 true。调用方要用它写一条日志，别让用户以为自己在跑 H.265。
 */
    void apply_settings(const settings::RawSettings &raw, ServerConfig &cfg,
                        bool *codec_downgraded = nullptr);

    /**
 * settings 里存着的帧率是否因不在合法集合中而被丢弃。
 * 控制层用它决定要不要往日志里写一句"你选的那档没用上"。
 */
    [[nodiscard]] auto fps_was_rejected(const settings::RawSettings &raw) -> bool;

    /**
 * 编码枚举 ↔ 字符串。界面显示与 settings 持久化共用，两条路必须同源，
 * 否则会出现"显示 H.265、存成 h264"这种两边都看着合法的错配。
 */
    [[nodiscard]] auto codec_name(proto::CodecPref codec) noexcept -> std::string_view;
    [[nodiscard]] auto codec_setting_value(proto::CodecPref codec) noexcept -> std::string_view;

}  // namespace tethrlink::config
