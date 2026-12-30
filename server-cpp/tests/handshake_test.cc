// 握手解析的字节级测试。
//
// 这一层没有 I/O，全部是"给一段字节、断言解析结果"。刻意做成这样，是因为
// 握手里的三类错误都不会立刻崩、只会静默错到底：
//
//   1. 魔数长度写错（8 字节 vs 6 字节）→ 每个客户端都被判非法，日志只有一行；
//   2. 设备名的清理顺序错（先截断再去零）→ 名字里留一串内嵌 NUL；
//   3. 设备名的取值上界错（用 data.size() 而不是名字字段长度）→ 客户端把
//      hello 和 TLX1 一起发过来时，扩展块的二进制被灌进设备名。
//
// 第 3 条是这次修的重点：以前 `parse_hello_block` 没有调用方，所以从没炸过。
// 一旦有了会话层，它就是线上必现的问题。
#include <array>
#include <cstdio>
#include <cstring>
#include <print>
#include <string>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>
#include <vector>

#include "core/constants.hh"
#include "core/frame_auth.hh"
#include "core/rt_tune.hh"
#include "net/handshake.hh"
#include "net/rudp.hh"
#include "proto/protocol_ext.hh"

namespace
{

    using tethrlink::net::HelloReader;
    using tethrlink::net::kHelloFixedLen;
    using tethrlink::net::kHelloMaxLen;
    using tethrlink::net::kHelloNameMax;
    using tethrlink::net::parse_hello_block;

    int failures = 0;

    void check(bool cond, const char *what)
    {
        if (!cond)
        {
            std::println("  ✘ {}", what);
            ++failures;
        }
        else
        {
            std::println("  ✔ {}", what);
        }
    }

    // 按协议拼一条 hello：magic + device_id + w/h + name（零填充到 pad_to）。
    //
    // pad_to == 0 表示**不加任何零填充**：名字后面就是下一个块（TLX1）。
    // 这是客户端"名字非空且不足 64、不填充"的真实形态，也是把扩展块
    // 误当名字的触发条件，所以必须能单独构造出来。
    auto build_hello(const std::string &name, std::uint32_t w, std::uint32_t h,
                     std::size_t pad_to = 0) -> std::vector<std::uint8_t>
    {
        std::vector<std::uint8_t> out;
        const char kMagic[] = "TLHELO";  // 6 字节，只有一个 L
        out.insert(out.end(), kMagic, kMagic + 6);
        for (int i = 0; i < 16; ++i)
            out.push_back(static_cast<std::uint8_t>(0xA0 + i));
        out.push_back(static_cast<std::uint8_t>(w >> 24));
        out.push_back(static_cast<std::uint8_t>(w >> 16));
        out.push_back(static_cast<std::uint8_t>(w >> 8));
        out.push_back(static_cast<std::uint8_t>(w));
        out.push_back(static_cast<std::uint8_t>(h >> 24));
        out.push_back(static_cast<std::uint8_t>(h >> 16));
        out.push_back(static_cast<std::uint8_t>(h >> 8));
        out.push_back(static_cast<std::uint8_t>(h));

        out.insert(out.end(), name.begin(), name.end());
        // 只补到 pad_to；pad_to 为 0 时什么都不补。
        for (std::size_t i = name.size(); i < pad_to; ++i)
            out.push_back(0);
        return out;
    }

    void test_basic_parse()
    {
        std::println("[基本解析]");
        const auto wire = build_hello("Test-Device", 2000, 1200, 64);
        check(wire.size() == kHelloFixedLen + 64, "构造的 hello 长度 = 30 + 64");

        const auto parsed = parse_hello_block(wire);
        check(parsed.has_value(), "解析成功");
        if (!parsed)
            return;
        check(parsed->device_name == "Test-Device", "设备名正确去除零填充");
        check(parsed->screen_w == 2000 && parsed->screen_h == 1200, "宽高按大端读出");
        check(parsed->device_id.size() == 32, "device_id 是 32 个 hex 字符");
        check(parsed->device_id.compare(0, 4, "a0a1") == 0, "device_id 是小写 hex");
        // wire_len 覆盖整个名字区（名字 + 零填充），即构造时的 64 字节。
        check(parsed->wire_len == kHelloFixedLen + 64, "wire_len 覆盖整个名字区（名字 + 零填充）");
    }

    void test_short_input_rejected()
    {
        std::println("[数据不足]");
        const auto wire = build_hello("X", 1, 1, 64);
        check(!parse_hello_block(std::span(wire).subspan(0, 29)).has_value(),
              "29 字节解析失败（差 1 字节也不放过）");
        check(parse_hello_block(std::span(wire).subspan(0, 30)).has_value(),
              "恰好 30 字节可以解析（名字区为空 → 兜底名）");
    }

    void test_bad_magic()
    {
        std::println("[魔数]");
        auto wire = build_hello("X", 1, 1, 64);
        wire[0] = 'X';
        check(!parse_hello_block(wire).has_value(), "首字节不对 → 解析失败");

        // 8 字节魔数（TLHELLO1）是历史上真出过的错。前 6 字节相同，
        // 所以按 6 字节比较时必须**判成功**，不能因为第 7 字节是 '1' 就失败。
        std::vector<std::uint8_t> eight = build_hello("X", 1, 1, 64);
        check(parse_hello_block(eight).has_value(), "6 字节魔数比较不吃第 7 字节");
        check(tethrlink::net::looks_like_hello(eight), "looks_like_hello 一致");
    }

    // ★ 本次修复的核心：hello 后面紧跟 TLX1 扩展块。
    //
    //   线上形态是固定的：名字字段**定长 64 字节**（零填充），扩展块从第 94
    //   字节开始。所以这里按真实形态构造 —— 名字 + 填充到 64 字节之后才是 TLX1。
    //
    //   旧实现的 bug 是设备名取 `data[30..end)`：只要客户端把 hello 和 TLX1
    //   一起发过来（常见的合并写），扩展块的二进制就灌进设备名。名字填满 64
    //   字节时 `[:64]` 截断恰好能挡住，但只要客户端名字短、填充少，就会漏。
    void test_extension_not_swallowed_by_name()
    {
        std::println("[扩展块不得混入设备名]");
        // 名字 3 字节 + 零填充到 64 字节，然后才是 TLX1。
        std::vector<std::uint8_t> wire = build_hello("Pad", 1512, 1080, 64);
        const auto hello_len = wire.size();
        check(hello_len == kHelloMaxLen, "构造长度 = 94（30 + 64）");

        // 紧随其后拼一段 "TLX1" + cap_len(79) + 79 字节垃圾
        const char kExt[] = "TLX1";
        wire.insert(wire.end(), kExt, kExt + 4);
        wire.push_back(79);
        for (int i = 0; i < 79; ++i)
            wire.push_back(static_cast<std::uint8_t>(0xEE));

        const auto parsed = parse_hello_block(wire);
        check(parsed.has_value(), "解析成功");
        if (!parsed)
            return;
        check(parsed->device_name == "Pad",
              "设备名不含扩展块字节（旧实现会变成 Pad + TLX1 二进制）");
        check(parsed->wire_len == kHelloMaxLen, "wire_len 停在名字区边界 94，不越过扩展块");
        check(parsed->screen_w == 1512 && parsed->screen_h == 1080, "宽高不受影响");
    }
}  // namespace

void test_name_truncation()
{
    std::println("[设备名截断]");
    // 90 字节的名字（非法长度：客户端最多 64），必须截到 64。
    const std::string long_name(90, 'N');
    const auto wire = build_hello(long_name, 1, 1, 90);
    const auto parsed = parse_hello_block(wire);
    check(parsed.has_value(), "解析成功");
    if (parsed)
        check(parsed->device_name.size() == kHelloNameMax, "超长名字截到 64 字节");
}

void test_empty_name_fallback()
{
    std::println("[空名字兜底]");
    const auto wire = build_hello("", 1, 1, 64);
    const auto parsed = parse_hello_block(wire);
    check(parsed.has_value(), "解析成功");
    if (parsed)
        check(parsed->device_name == "Android-a0a1a2a3", "空名字兜底为 Android-<id 前 8 位>");
}

// ── HelloReader：分片到达 ───────────────────────────────────────────────────
void test_incremental_split()
{
    std::println("[分片到达]");
    const auto wire = build_hello("Pixel9", 2400, 1080, 64);

    HelloReader reader;
    // 逐字节喂入，模拟 adb reverse 那样的慢链路。
    bool done = false;
    for (std::size_t i = 0; i < wire.size() && !done; ++i)
        done = reader.feed(std::span(wire).subspan(i, 1));
    check(done, "逐字节喂入最终收齐");
    check(reader.hello().device_name == "Pixel9", "分片后设备名完整");
    check(reader.leftover().empty(), "没有多余字节");

    // 一次性喂入 + 扩展块（名字定长 64 字段，扩展块在第 94 字节起）
    auto combined = build_hello("Pad", 1, 1, 64);
    const char kExt[] = "TLX1";
    combined.insert(combined.end(), kExt, kExt + 4);
    combined.push_back(5);

    HelloReader r2;
    const bool done2 = r2.feed(combined);
    check(done2, "hello + TLX1 一次喂入即完成");
    check(r2.hello().device_name == "Pad", "设备名不受扩展块影响");
    // leftover = TLX1 的 5 字节头（marker 4 + cap_len 1）。
    // cap_len 之后的能力字节没喂进来，所以不在 leftover 里 —— 这正是
    // "不越界消费"的表现：hello 只归还它之后的部分，不吞扩展块内容。
    check(r2.leftover().size() == 5, "leftover = TLX1 头 5 字节（marker 4 + cap_len 1）");
    check(r2.leftover()[0] == 'T' && r2.leftover()[1] == 'L' && r2.leftover()[3] == '1',
          "leftover 从扩展块 marker 开始，没有错位");
    check(r2.leftover()[4] == 5, "cap_len 原样保留在 leftover 里");
}

void test_incremental_name_early_stop()
{
    std::println("[名字提前结束]");
    // 名字非空、不足 64、且**中间就出现零填充** —— 这时名字已经结束，
    // 不该为了等 64 字节去吃满一个读超时。
    const auto wire = build_hello("Pad", 1, 1, 8);
    HelloReader reader;
    const bool done = reader.feed(wire);
    check(done, "遇到零填充即判定收齐（不空等 64 字节）");
    check(reader.hello().device_name == "Pad", "名字正确");
}

void test_may_need_more_name()
{
    std::println("[名字是否还需等待]");
    const auto zero_padded = build_hello("Pad", 1, 1, 64);
    HelloReader a;
    a.feed(zero_padded);
    check(!a.may_need_more_name(), "零填充后不再等待");

    // ★ 没有零填充的数据（名字直接接下一个块）在协议上是歧义的：
    //   服务端没有长度前缀可依，只能继续等到收满 64 字节或读超时。
    //   这里断言的是**行为可预期**，不是"应该立刻完成"。
    const auto no_pad = build_hello("Pad", 1, 1, 0);
    HelloReader b;
    const bool done = b.feed(no_pad);
    check(!done, "无零填充时不立刻判定完成（协议层面无法区分）");
    check(b.may_need_more_name(), "仍然认为名字可能没结束");

    // 超时兜底必须能把这种数据解析出来，否则握手就卡死了。
    check(b.finish_with_partial(), "超时兜底解析成功");
    check(b.hello().device_name == "Pad", "兜底后拿到完整名字");
}

void test_partial_finish_on_timeout()
{
    std::println("[超时后按已有字节收尾]");
    const auto wire = build_hello("Truncat", 800, 600, 64);
    HelloReader reader;
    // 只喂到 30 + 6 字节就当成超时 —— 名字字段只到齐了前 6 个字符。
    reader.feed(std::span(wire).subspan(0, kHelloFixedLen + 6));
    check(!reader.done(), "还没收齐");
    const bool ok = reader.finish_with_partial();
    check(ok, "强行收尾成功");
    // 能拿到的名字就是已经到达的那 6 个字节，不能凭空补出来。
    check(reader.hello().device_name == "Trunca", "拿到已到达的名字前缀（Truncat 的前 6 字节）");
    check(reader.hello().screen_w == 800, "宽高仍正确");
}

void test_bad_magic_reader()
{
    std::println("[HelloReader 魔数不对]");
    auto wire = build_hello("Pad", 1, 1, 64);
    wire[2] = 'Z';
    HelloReader reader;
    reader.feed(wire);
    check(reader.done(), "判定完成（以便调用方立刻关连接）");
    check(reader.hello().device_id.empty(), "device_id 为空 = 解析失败");
}

// 身份心跳（0x10）的编解码与匹配。
//
// 这条链以前在 C++ 完全没接：客户端每 10 秒发一次，服务端落在 default 里
// 静默跳过。接通之后至少要保证"自己编出来的能自己解开、并且能认出伪造的
// tag/version"，否则要么永远判失败（把合法客户端踢掉），要么永远判通过
// （等于没校验）。
void test_identity_roundtrip()
{
    using tethrlink::crypto::identity_payload;
    using tethrlink::crypto::parse_identity_payload;

    const auto wire = identity_payload("h-000-h", "v1.0.0 mod");
    check(wire.size() == 20, "身份负载定长 20 字节");

    const auto parsed = parse_identity_payload(tethrlink::crypto::Bytes(wire.data(), wire.size()));
    check(parsed.has_value(), "能解出自己的负载");
    if (parsed.has_value())
    {
        check(parsed->tag == "h-000-h", "tag 还原正确");
        check(parsed->version == "v1.0.0 mod", "version 还原正确");
        check(tethrlink::ext::identity_matches(parsed->tag, parsed->version), "自己的身份判为匹配");
        check(!tethrlink::ext::identity_matches(parsed->tag, "v9.9.9"), "版本不符判为不匹配");
        check(!tethrlink::ext::identity_matches("other", parsed->version), "tag 不符判为不匹配");
    }

    const auto too_short = parse_identity_payload(tethrlink::crypto::Bytes(wire.data(), 12));
    check(!too_short.has_value(), "长度不足返回 nullopt");
}

// 客户端编码偏好（TLX1 payload[10]）。C++ 服务端一直没读这个字段 ——
// App 里「编码」选 H.264/H.265 完全无效，服务端永远按 settings.json 跑。
// 这里至少钉住"合法值能解出来、坏块/非法值回退 Auto"。
void test_codec_preference()
{
    using tethrlink::ext::parse_codec_preference;
    using tethrlink::proto::CodecPref;

    auto build_ext = [](std::uint8_t codec_byte) {
        // 最小合法扩展块：cap_len = 11（codec 在偏移 10）
        std::vector<std::uint8_t> payload(11, 0);
        payload[10] = codec_byte;
        std::array<std::uint8_t, 5> header{'T', 'L', 'X', '1', static_cast<std::uint8_t>(11)};
        return std::pair{header, payload};
    };

    {
        const auto [h, p] = build_ext(1);
        check(parse_codec_preference(h, p) == CodecPref::H264, "codec=1 → H.264");
    }
    {
        const auto [h, p] = build_ext(3);
        check(parse_codec_preference(h, p) == CodecPref::H265, "codec=3 → H.265");
    }
    {
        const auto [h, p] = build_ext(4);
        check(parse_codec_preference(h, p) == CodecPref::Av1, "codec=4 → AV1");
    }
    {
        const auto [h, p] = build_ext(0);
        check(parse_codec_preference(h, p) == CodecPref::Auto, "codec=0 → Auto");
    }
    {
        const auto [h, p] = build_ext(9);
        check(parse_codec_preference(h, p) == CodecPref::Auto, "非法值 → Auto");
    }
    {
        // 块太短（< 11 字节）：不能越界读，回退 Auto
        std::vector<std::uint8_t> payload(4, 0);
        std::array<std::uint8_t, 5> header{'T', 'L', 'X', '1', 4};
        check(parse_codec_preference(header, payload) == CodecPref::Auto, "短块 → Auto");
    }
}

void test_frame_auth_reuse()
{
    std::println("[加解密上下文复用与切密钥]");
    using namespace tethrlink::crypto;
    using namespace tethrlink::proto;

    const Nonce16 c_nonce{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    const Nonce16 s_nonce1{16, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1};
    const Nonce16 s_nonce2{2, 4, 6, 8, 10, 12, 14, 16, 1, 3, 5, 7, 9, 11, 13, 15};
    const std::string psk_str = "test-psk-for-unit-test-123456";
    const std::vector<std::uint8_t> psk(psk_str.begin(), psk_str.end());

    auto k1 = derive_session_keys(c_nonce, s_nonce1, psk);
    auto k2 = derive_session_keys(c_nonce, s_nonce2, psk);
    check(k1.is_ok() && k2.is_ok(), "会话密钥派生成功");
    if (!k1.is_ok() || !k2.is_ok())
        return;

    // 1. data_tag 同密钥连续调用 + 换密钥后结果必须一致/区分
    const std::vector<std::uint8_t> msg{'T', 'L', 'U', '1', 1, 2, 3, 4, 5};
    const auto t1a = data_tag(msg, *k1);
    const auto t1b = data_tag(msg, *k1);
    const auto t2 = data_tag(msg, *k2);
    const auto t1c = data_tag(msg, *k1);
    check(t1a == t1b && t1a == t1c, "data_tag 复用上下文同密钥输出稳定");
    check(t1a != t2, "data_tag 切换密钥后输出更新");

    // 2. CTR 多帧加解密（含 aes_ctr 线程局部复用）
    {
        FrameCryptor tx(*k1);
        FrameVerifier rx(*k1);
        for (int i = 0; i < 4; ++i)
        {
            const std::vector<std::uint8_t> plain{static_cast<std::uint8_t>(i), 0x11, 0x22, 0x33};
            auto packed = tx.pack(plain);
            check(packed.is_ok() && packed->size() == 4 + kIvLen + kTagLen + plain.size(),
                  "CTR pack 成功");
            if (packed.is_ok())
            {
                const Bytes iv(packed->data() + 4, kIvLen);
                const Bytes tag(packed->data() + 4 + kIvLen, kTagLen);
                const Bytes ct(packed->data() + 4 + kIvLen + kTagLen, plain.size());
                auto opened = rx.open_frame(iv, tag, ct);
                check(opened.has_value() && *opened == plain, "CTR open_frame 往返一致");
            }
        }
    }

    // 3. AES-128-GCM 多帧加解密 + AAD（输入帧）
    {
        SessionKeys gcm_keys = *k1;
        gcm_keys.alg = FrameAlg::AesGcm;
        FrameCryptor tx(gcm_keys);
        FrameVerifier rx(gcm_keys);
        for (int i = 0; i < 4; ++i)
        {
            const std::vector<std::uint8_t> plain{static_cast<std::uint8_t>(i), 0xAA, 0xBB, 0xCC};
            auto packed = tx.pack(plain);
            check(packed.is_ok(), "GCM pack 成功");
            if (packed.is_ok())
            {
                const Bytes iv(packed->data() + 4, kIvLen);
                const Bytes tag(packed->data() + 4 + kIvLen, kTagLen);
                const Bytes ct(packed->data() + 4 + kIvLen + kTagLen, plain.size());
                auto opened = rx.open_frame(iv, tag, ct);
                check(opened.has_value() && *opened == plain, "GCM open_frame 往返一致");
            }
        }
    }
}

void test_rt_tune()
{
    std::println("[内核线程与套接字调优]");
    tethrlink::core::tune_realtime_thread(-12, false);
    const int slack = ::prctl(PR_GET_TIMERSLACK, 0, 0, 0, 0);
    check(slack == 1, "PR_SET_TIMERSLACK 已生效（1ns）");

    const int ufd = ::socket(AF_INET, SOCK_DGRAM, 0);
    check(ufd >= 0, "UDP 套接字创建成功");
    if (ufd >= 0)
    {
        tethrlink::core::tune_low_latency_udp(ufd, 6, 0x80, 50);
        int prio = 0;
        socklen_t len = sizeof(prio);
        check(::getsockopt(ufd, SOL_SOCKET, SO_PRIORITY, &prio, &len) == 0 && prio == 6,
              "UDP SO_PRIORITY=6 已设置");
        ::close(ufd);
    }

    const int tfd = ::socket(AF_INET, SOCK_STREAM, 0);
    check(tfd >= 0, "TCP 套接字创建成功");
    if (tfd >= 0)
    {
        tethrlink::core::tune_low_latency_tcp(tfd, 6, 0x80);
        tethrlink::core::refresh_tcp_quickack(tfd);
        int qa = 0;
        socklen_t len = sizeof(qa);
        check(::getsockopt(tfd, IPPROTO_TCP, TCP_QUICKACK, &qa, &len) == 0 && qa == 1,
              "TCP_QUICKACK=1 已设置");
        ::close(tfd);
    }
}

void test_ext_capabilities()
{
    std::println("[扩展能力位 10-bit / 4:4:4]");
    using tethrlink::ext::parse_capabilities;
    using tethrlink::proto::kCapAv1_10Bit;
    using tethrlink::proto::kCapAvc444;
    using tethrlink::proto::kCapHevc10Bit;
    using tethrlink::proto::kCapPointerInput;

    std::array<std::uint8_t, 5> header{'T', 'L', 'X', '1', 12};
    std::vector<std::uint8_t> payload(12, 0);
    payload[0] = kCapPointerInput | kCapHevc10Bit | kCapAv1_10Bit;
    const auto caps1 = parse_capabilities(header, payload);
    check(caps1.has_value(), "带 10-bit 标志的 TLX1 解析成功");
    if (caps1)
    {
        check(caps1->wants_pointer_input(), "保留 bit0 pointer input");
        check(caps1->supports_hevc_10bit(), "识别 HEVC 10-bit (0x04)");
        check(caps1->supports_av1_10bit(), "识别 AV1 10-bit (0x08)");
        check(!caps1->supports_avc_444(), "未置位时 AVC 4:4:4 为 false");
    }

    payload[0] = kCapAvc444;
    const auto caps2 = parse_capabilities(header, payload);
    check(caps2.has_value() && caps2->supports_avc_444() && !caps2->supports_hevc_10bit(),
          "单独置位 AVC 4:4:4 (0x20)");
}

void test_rudp_seal_into()
{
    std::println("[RUDP 零分配封包 seal_into]");
    using tethrlink::crypto::derive_session_keys;
    using tethrlink::net::kRudpMaxDatagram;
    using tethrlink::net::kTypeData;
    using tethrlink::net::RudpCodec;

    std::array<std::uint8_t, 16> c_nonce{};
    std::array<std::uint8_t, 16> s_nonce{};
    c_nonce.fill(0x11);
    s_nonce.fill(0x22);
    const std::string psk = "unit-test-psk";
    const auto keys =
        derive_session_keys(c_nonce, s_nonce,
                            std::span<const std::uint8_t>(
                                reinterpret_cast<const std::uint8_t *>(psk.data()), psk.size()));
    check(keys.is_ok(), "RUDP 密钥派生成功");
    if (!keys.is_ok())
        return;

    RudpCodec codec(*keys);
    std::array<std::uint8_t, kRudpMaxDatagram> slot{};
    const std::vector<std::uint8_t> chunk{0xDE, 0xAD, 0xBE, 0xEF, 0x42};
    const std::size_t n = codec.seal_into(kTypeData, 0x01, 7, 5, 3, 2, 4, chunk, slot, 0x1234);
    check(n > chunk.size(), "seal_into 写入长度有效");
    const auto parsed = codec.open(std::span<const std::uint8_t>(slot.data(), n));
    check(parsed.has_value(), "open 验签解析成功");
    if (parsed)
    {
        check(parsed->header.seq == 7 && parsed->header.base == 5 && parsed->header.frame == 3
                  && parsed->header.extra == 0x1234,
              "RUDP 头字段及 extra 往返一致");
        check(parsed->body.size() == chunk.size()
                  && std::memcmp(parsed->body.data(), chunk.data(), chunk.size()) == 0,
              "RUDP 载荷往返一致");
    }

    // 校验 kTypeFec 与 kTypeKeyframe 可正常密封并打开
    const auto fec_pkt = codec.seal(tethrlink::net::kTypeFec, 8, 5, 5, 3, 0, 8, chunk);
    check(fec_pkt.has_value(), "kTypeFec seal 成功");
    if (fec_pkt)
    {
        const auto fp = codec.open(*fec_pkt);
        check(fp.has_value() && fp->header.type == tethrlink::net::kTypeFec
                  && fp->header.flags == 8,
              "kTypeFec open 解析一致");
    }
    const auto kf_pkt = codec.seal(tethrlink::net::kTypeKeyframe, 0, 1, 0, 0, 0, 0, {});
    check(kf_pkt.has_value(), "kTypeKeyframe seal 成功");
    if (kf_pkt)
    {
        const auto kp = codec.open(*kf_pkt);
        check(kp.has_value() && kp->header.type == tethrlink::net::kTypeKeyframe,
              "kTypeKeyframe open 解析一致");
    }

    // 标准 SipHash-2-4 测试向量（Aumasson-Bernstein 参考向量：key=00..0f, msg=00..0e -> 0xa129ca6149be45e5）
    std::array<std::uint8_t, 16> sip_key{};
    for (std::size_t i = 0; i < sip_key.size(); ++i)
        sip_key[i] = static_cast<std::uint8_t>(i);
    std::array<std::uint8_t, 15> sip_msg{};
    for (std::size_t i = 0; i < sip_msg.size(); ++i)
        sip_msg[i] = static_cast<std::uint8_t>(i);
    const std::uint64_t sip_val = tethrlink::net::siphash24(sip_key, sip_msg);
    check(sip_val == 0xa129ca6149be45e5ULL, "SipHash-2-4 标准参考向量逐字节一致");

    // Fast-MAC 模式下 DATA/FEC 走 SipHash-2-4，而 PING/INPUT 保持与传统 HMAC-SHA256 完全兼容
    tethrlink::net::RudpCodec fast_codec(*keys, true);
    const auto fast_data = fast_codec.seal(tethrlink::net::kTypeData, 0x01, 11, 10, 4, 1, 2, chunk);
    check(fast_data.has_value(), "Fast-MAC DATA seal 成功");
    if (fast_data)
    {
        const auto opened = fast_codec.open(*fast_data);
        check(opened.has_value() && opened->header.frame == 4 && opened->header.seq == 11,
              "Fast-MAC DATA 往返校验通过");
        auto tampered = *fast_data;
        tampered[14] ^= 0x01;  // 篡改 frame 字段
        check(!fast_codec.open(tampered).has_value(), "Fast-MAC 拒绝被篡改头部的数据报");
    }
    const auto fast_input = fast_codec.seal(tethrlink::net::kTypeInput, 0x01, 1, 0, 0, 0, 0, chunk);
    check(fast_input.has_value() && codec.open(*fast_input).has_value(),
          "Fast-MAC 下控制/输入包保持完整 HMAC-SHA256 兼容");

    // 64 位字宽 XOR 覆盖非 8 字节对齐长度
    std::array<std::uint8_t, 37> xa{};
    std::array<std::uint8_t, 37> xb{};
    for (std::size_t i = 0; i < xa.size(); ++i)
    {
        xa[i] = static_cast<std::uint8_t>(i * 7 + 3);
        xb[i] = static_cast<std::uint8_t>(i * 13 + 5);
    }
    auto xref = xa;
    for (std::size_t i = 0; i < xref.size(); ++i)
        xref[i] ^= xb[i];
    tethrlink::net::xor_bytes_fast(xa.data(), xb.data(), xa.size());
    check(xa == xref, "xor_bytes_fast 与逐字节 XOR 结果完全一致");
}

auto main() -> int
{
    test_basic_parse();
    test_short_input_rejected();
    test_bad_magic();
    test_extension_not_swallowed_by_name();
    test_name_truncation();
    test_empty_name_fallback();
    test_incremental_split();
    test_incremental_name_early_stop();
    test_may_need_more_name();
    test_partial_finish_on_timeout();
    test_bad_magic_reader();
    test_identity_roundtrip();
    test_codec_preference();
    test_frame_auth_reuse();
    test_rt_tune();
    test_ext_capabilities();
    test_rudp_seal_into();

    if (failures != 0)
    {
        std::println("\n{} 项失败", failures);
        return 1;
    }
    std::println("\n全部通过");
    return 0;
}
