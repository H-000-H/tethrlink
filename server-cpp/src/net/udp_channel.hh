#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "net/ipv4.hh"
#include "net/rudp.hh"

namespace tethrlink::net
{

    /** 客户端打洞时发的东西。两端一致，改要成对。 */
    inline constexpr std::string_view kPokeMagic = "TLP2P";

    /**
 * 等第一个 POKE 的上限。
 * 这段等待是**阻塞**的：调用方在把 fd 交给视频管线之前同步等它，所以
 * 它直接推迟了第一帧。客户端收到握手应答后 4 秒没画面就断开
 * （"No frames for 4s"），预算因此是硬的 —— 加上 kConfirmS 之后必须
 * 远小于 4 秒。
 * 客户端收到应答就立刻发第一个 POKE，此后每 80ms 重发，所以成功打洞
 * 只需要 1.5 个 RTT；1.2 秒能覆盖 600ms 的往返。
 */
    // 等第一个 POKE 的上限：局域网 <5ms 即刻返回（零额外延迟）；放宽到 2.6s 以覆盖
    // Tailscale 中继（350~800ms RTT）下的握手回程 + 同网段快速探测窗口。
    inline constexpr double kPunchWaitS = 2.6;

    /**
 * 收到 POKE、回了 PONG 之后，再等多久来证明**反向也通**。
 * 判据是"随后收到一个能验签通过的 RUDP 包"，而不是"又收到一个 POKE"——
 * 后者恰恰说明客户端还没收到我们的 PONG。客户端一旦收到 PONG，punch()
 * 就返回成功，收包线程第一轮立刻发 PING，所以 0.6 秒足够覆盖一个 RTT。
 * 少了这道确认，单向链路（能收 POKE、发不出 PONG，典型是只转发 TCP 的
 * 中继）会被误判成打洞成功：视频搬到 UDP、TCP 不再写，客户端一帧都
 * 收不到。
 */
    // 反向确认窗口：1.8s 覆盖 Tailscale DERP 等高延迟中继（POKE→PONG→首个 PING
    // 一个完整往返可达 1.4~1.6s）下仍能完成双向确认；局域网仍毫秒级返回。
    inline constexpr double kConfirmS = 1.8;

    /**
 * 打洞阶段 recvfrom 的轮询粒度。
 * 50ms 而非 250ms：确认阶段的窗口只有几百毫秒，粒度太粗会让"等确认"
 * 变成"白等一个整周期"，或者在需要重发 PONG 时错过时机。
 */
    inline constexpr double kPunchPollS = 0.05;

    /**
 * 打洞总预算必须给"起管线 + 出首帧"留出余量：客户端只等 4 秒。
 * 差一点就会表现成"连上了但黑屏，然后自动断开"。
 */
    static_assert(kPunchWaitS + kConfirmS < 5.0,
                  "打洞 + 确认的总预算必须在客户端首帧看门狗之内留足余量");

    /** 一个对端端点。 */
    struct Endpoint
    {
        Ipv4 address{};
        std::uint16_t port = 0;

        [[nodiscard]] constexpr auto operator==(const Endpoint &) const noexcept -> bool = default;

        [[nodiscard]] auto to_string() const -> std::string
        {
            return address.to_string() + ":" + std::to_string(port);
        }
    };

    /**
 * 判断一个入站报文是不是 POKE。
 * 只比前缀，不比全长 —— "以 TLP2P 开头"即算。改成全等会拒掉客户端
 * 可能追加的内容
 * （虽然目前没有），而这类差异最难查 —— 表现是"打洞永远失败但日志
 * 里包确实收到过"。
 */
    [[nodiscard]] auto is_poke(std::span<const std::uint8_t> data) noexcept -> bool;

    /**
 * 解析扩展 POKE（`"TLP2P"` 后可选跟随 1~3 组 `[ipv4_be:4][port_be:2]` 客户端外网映射），
 * 用于校园网跨出口 / AP 隔离 DNAT-无-SNAT 场景下向客户端公网出口回包。
 */
    [[nodiscard]] auto parse_poke_return_endpoints(std::span<const std::uint8_t> data)
        -> std::vector<Endpoint>;

    /**
 * 打洞成功后要回的那条 PONG 报文。
 * `reply_tag` 写入 RUDP `seq` 字段（0 = 回给 recvfrom 源地址；1..k = 回给第 k 个客户端外网地址），
 * 客户端回发确认 T_PING 时把该 tag 写入 `base` 字段，让服务端精确锁定双向可达对端。
 */
    [[nodiscard]] auto punch_reply(const crypto::SessionKeys &keys, std::uint32_t reply_tag = 0)
        -> std::optional<std::vector<std::uint8_t>>;

    /** 一个入站报文的判决结果。做成纯函数，因为这是本模块唯一有分支的逻辑。 */
    enum class PunchVerdict : std::uint8_t
    {
        // 不是本公司协议，也不是 POKE → 忽略。
        Ignore = 0,
        // 是 POKE → 认这个对端，回 PONG，但**不算成功**：还要等反向可达的
        // 证据（见 PunchVerdict::AuthPacket）。
        Poke,
        // 是验签通过的 RUDP 包 → 客户端已经收到我们的 PONG 并用同一套会话
        // 密钥回了话，**这是唯一的成功判据**。不回包。
        // 客户端 punch() 一收到 PONG 就返回成功，收包线程第一轮
        // （lastPingAt 初始为 0）立刻发 PING，所以双向可达时这个分支几百
        // 毫秒内必然出现。
        AuthPacket,
    };

    /** 判决一个入站报文。`codec` 只用来验签。 */
    [[nodiscard]] auto judge_punch_packet(std::span<const std::uint8_t> data,
                                          const RudpCodec &codec) noexcept -> PunchVerdict;

    /** 打洞没成功的原因。调用方据此决定"要不要记住这个客户端"。 */
    enum class PunchFailure : std::uint8_t
    {
        // 成功了（或者还没结论）。
        None = 0,
        // 一个包都没收到 —— 链路多半根本不支持 UDP。
        NoPoke,
        // 收到 POKE 但等不到客户端回话 —— 只能进、不能出。
        OneWay,
    };

    /** 打洞等待的结果。 */
    struct PunchResult
    {
        // 成功时的对端。nullopt 表示超时 / 被停止 / 只验到了单向。
        std::optional<Endpoint> peer;
        PunchFailure reason = PunchFailure::None;
        // 客户端是否在打洞确认包上协商启用了 SipHash-2-4 快速分片校验（fmac=1）。
        bool fast_mac = false;

        [[nodiscard]] auto ok() const noexcept -> bool { return peer.has_value(); }
    };

    // 等待器。持有 fd 的**引用**（不拥有），因为打洞成功后 fd 要交给隧道。
    // 用法（顺序不可颠倒，见文件头）：
    // PunchWaiter w{fd, keys};
    // w.start();
    // auto r = w.wait(kPunchWaitS + kConfirmS + 0.15);  // 含确认窗口
    // w.stop();
    // w.join();          // 少了这一步隧道会抢包
    // if (r.ok()) { /* 建隧道 */ } else { /* r.reason 说明为什么没成 */ }
    // 这里不做成自动 RAII，因为 join 的时机由调用方决定（它可能想在
    // wait 之前就停）。但析构函数会兜底 stop + join —— 忘了 join 也不会
    // 让线程活到 fd 关闭之后（那样 recvfrom 会返回 EBADF，然后线程退出，
    // 只是会多一次无意义的唤醒）。
    class PunchWaiter
    {
    public:
        PunchWaiter(int fd, const crypto::SessionKeys &keys,
                    double window_s = kPunchWaitS,
                    std::vector<Endpoint> proactive_peers = {}) noexcept;
        ~PunchWaiter();

        PunchWaiter(const PunchWaiter &) = delete;
        auto operator=(const PunchWaiter &) -> PunchWaiter & = delete;
        PunchWaiter(PunchWaiter &&) = delete;
        auto operator=(PunchWaiter &&) -> PunchWaiter & = delete;

        /**
     * 起一个后台线程。重复调用无副作用。
     * 返回 false 表示线程起不来（资源耗尽）。调用方应直接放弃 P2P
     * 而不是等一个永远不会有人填的结果。
     */
        [[nodiscard]] auto start() -> bool;

        /** 请求停止。**不会**等线程退出，见 join()。 */
        auto stop() noexcept -> void;

        /**
     * 等后台线程真正离开 `recvfrom`。
     * 这个方法**是必需的**，不是锦上添花。详见文件头。
     */
        auto join(double timeout_s = 0.6) noexcept -> void;

        /**
     * 阻塞到打洞成功 / 超时 / 被 stop。
     * 超时值要**同时覆盖两个阶段**，所以默认是 等待 + 确认；只给等待窗口
     * 会在"正在验证反向可达"的时候被判超时，把好好的链路误判成单向。
     */
        [[nodiscard]] auto wait(double timeout_s = kPunchWaitS + kConfirmS + 0.15) -> PunchResult;

        /** 是否已有结果。不含等待。 */
        [[nodiscard]] auto done() const noexcept -> bool;

    private:
        class Impl;
        // pimpl：把线程、mutex、condition_variable 全部挡在头文件外，
        // 这样包含本头文件的 .cc 不必为了用 PunchWaiter 而拉进 <thread>。
        // 用 unique_ptr 而不是裸指针：析构顺序 / 异常安全 / 所有权都由
        // 类型系统保证，不依赖调用方记得 delete。
        std::unique_ptr<Impl> impl_;
    };

}  // namespace tethrlink::net
