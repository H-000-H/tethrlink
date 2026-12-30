#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "core/expected.hh"
#include "net/audio_capture.hh"

namespace tethrlink::aux
{

    /**
 * 采集器的工厂。注入点：测试用 BufferCapture，生产用
 * make_pipewire_capture。
 * 参数是 sink 名（空串 = 默认 sink）。
 */
    using CaptureFactory = std::function<std::unique_ptr<AudioCapture>(const std::string &target)>;

    /**
 * 查"当前该采哪个 sink"。
 * 若已切到虚拟声卡，就采它的 monitor（电脑不出声、信号完整）；
 * 否则采默认 sink 的 monitor。做成注入的，因为实现要跑 pactl，
 * 测试不该为了这条逻辑去动本机音频。
 */
    using TargetResolver = std::function<std::string()>;

    /**
 * 日志。可空（测试不关心）。
 * 固定几条："音频客户端已连接: <ip>" / "音频客户端断开" /
 * "音频采集启动失败" / "采集进程报错: ..."。这些不是噪音：
 * 音频失效是**静默**的（没有连接级错误，只是没有声音），
 * 有这几行才分得清"客户端没连上"和"连上了但采不到"。
 */
    using LogFn = std::function<void(std::string_view)>;

    class AudioServer
    {
    public:
        AudioServer(std::uint16_t port, CaptureFactory factory, TargetResolver resolver = {},
                    LogFn log = {});
        ~AudioServer();

        AudioServer(const AudioServer &) = delete;
        auto operator=(const AudioServer &) -> AudioServer & = delete;

        /** 绑定并开始监听。端口被占时返回 Error。 */
        [[nodiscard]] auto start() -> Result<bool>;
        auto stop() noexcept -> void;

        /** 当前是否有客户端连着。 */
        [[nodiscard]] auto client_count() const noexcept -> int;

        /**
     * 采集目标失效：让**已连接**的会话丢掉当前采集进程、重新解析一次目标。
     * 声音路由（客户端那个 🔊 开关）会建/拆虚拟声卡，而采集进程是在
     * 客户端连入那一刻绑死在某个 sink 上的。不重新解析的话：
     * · 切到「两边出声」→ 虚拟声卡被拆 → 采集的 monitor 消失 →
     * 电脑响了、平板却彻底没声（比"只有一边响"更难解释）；
     * · 切回「只有手机」→ 采集仍指着物理声卡 → 电脑响完还继续漏音。
     * 实现是"打个版本号，会话下一轮读到就自己重启采集"—— 不去打断
     * 正在阻塞的 read()，也不需要停掉 TCP 连接（重连会让平板黑一下声音）。
     */
        auto invalidate_capture() noexcept -> void;

    private:
        class Impl;
        std::unique_ptr<Impl> impl_;
    };

}  // namespace tethrlink::aux
