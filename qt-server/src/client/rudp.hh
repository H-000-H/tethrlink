#pragma once

#include "client/crypto.hh"

#include <QByteArray>
#include <QDateTime>
#include <QList>
#include <QSet>
#include <cstdint>

// / 可靠 UDP 传输。服务端 `tlstream` 里有逐字节一致的 C++ 实现。
// /
// / 为什么不直接换个 socket 类型：一帧 H.264 关键帧几万到几十万字节，
// / 而 UDP 单包上限约 1200（1500 MTU 减去 IP/UDP 头与余量）。所以必然要有
// / 分片、重组、丢包恢复。
// /
// / 相对 TCP 的两处实质改善：
// /
// / 1. **只补丢的那几片**。TCP 一丢包，后面已到达的字节全被内核扣住，
// / 应用层要等重传补齐才能往下走；这里后面已到的片立刻进重组缓冲，
// / 只有缺的那几片走 NACK 补发。
// / 2. **有界放弃**。一帧超过 400ms 还凑不齐就整帧丢掉、请求关键帧。
// / TCP 里这种"一帧卡住"没有任何出口，只能等或者断流。
// /
// / 加密沿用 AES-256-CTR + HMAC-SHA256(截断 8)，但 IV 不再依赖流顺序 ——
// / UDP 到达顺序本来就不保证，明文头里的 SEQ 就是 IV 的来源。
namespace tl::rudp
{
    inline constexpr int kMaxDatagram = 1200;  // 单个数据报上限（含头部与 MAC）
    inline constexpr int kHeaderLen = 26;
    inline constexpr int kMacLen = 8;
    inline constexpr int kMaxChunk = kMaxDatagram - kHeaderLen - kMacLen;
    inline constexpr int kFrameDeadlineMs = 400;  // 一帧最多等多久
    inline constexpr int kSendRing = 1024;        // 发送端重传缓冲（片）

    // / 头部（26 字节，大端）：
    // / magic 4 = "TLU1"
    // / type  1 见 Type
    // / flags 1 bit0 = Last（本帧最后一片）
    // / seq   4 全流单调的**分片**序号（同时是 CTR 的 IV 高半部）
    // / base  4 本帧首片的 seq（NACK 据此换算，不需要另外传）
    // / frame 4 帧序号
    // / index 2 片内下标
    // / total 2 本帧总片数
    // / len   2 载荷长度（偏移 22）
    // / rsv   2 保留（偏移 24，当前恒 0）
    enum Type : uint8_t
    {
        Data = 1,
        Nack = 2,
        Ping = 3,  ///< 客户端 → 服务端：保活/探测
        Pong = 4,  ///< 服务端 → 客户端
        Bye = 5,   ///< 宣告主动断开
    };

    class Codec
    {
    public:
        void setKeys(const crypto::SessionKeys &k)
        {
            keys_ = k;
            hasKeys_ = true;
        }
        [[nodiscard]] bool hasKeys() const { return hasKeys_; }

        // / 组一个完整数据报（头部 + 加密载荷 + MAC）。
        [[nodiscard]] QByteArray seal(quint8 type, quint8 flags, quint32 seq, quint32 base,
                                      quint32 frame, quint16 index, quint16 total,
                                      const QByteArray &chunk) const;

        // / 验签并拆包。失败返回 false（调用方静默丢弃这一包即可）。
        [[nodiscard]] bool open(const QByteArray &datagram, quint8 *type, quint8 *flags,
                                quint32 *seq, quint32 *base, quint32 *frame, quint16 *index,
                                quint16 *total, QByteArray *plain) const;

        static_assert(kMaxDatagram == 1200);

    private:
        crypto::SessionKeys keys_;
        bool hasKeys_ = false;
    };

    // / 发送端：切片、维持重传缓冲、响应 NACK。
    // / /// 客户端只用 Receiver（视频是下行）；Sender 留给将来"客户端上行分享
    // / 屏幕"之类的场景，现在两边共用一份实现，免得协议漂移。
    class Sender
    {
    public:
        void setKeys(const crypto::SessionKeys &k) { codec_.setKeys(k); }

        // / 把一帧切成数据报。整帧太大（> 65535 片）或未设密钥时返回空，
        // / 调用方应当请求关键帧而不是硬发。
        [[nodiscard]] QList<QByteArray> fragment(const QByteArray &payload, quint32 frame);

        // / 收到 NACK：按 (frame, index) 从重传缓冲里取出对应的片重发。
        // / 找不到（已出缓冲）就跳过 —— 接收端最终会因超时丢弃该帧。
        [[nodiscard]] QList<QByteArray> onNack(const QByteArray &datagram);

        // / 单播控制包（Ping/Pong/Bye）。
        [[nodiscard]] QByteArray control(quint8 type, const QByteArray &body = {}) const;

        // / 下一帧应使用的帧号。fragment() 成功后自己前进，调用方不要手动加。
        [[nodiscard]] quint32 nextFrameSeq() const { return nextFrame_; }
        [[nodiscard]] qint64 idleMs() const;

    private:
        struct Slot
        {
            QByteArray bytes;
            quint32 frame = 0;
            quint16 index = 0;
            bool used = false;
        };

        Codec codec_;
        quint32 nextSeq_ = 1;  // 0 留给控制包
        quint32 nextFrame_ = 1;
        QList<Slot> ring_;  // 环形，按 seq % kSendRing 落位
        qint64 lastDataAt_ = 0;
    };

    // / 接收端：重组、按帧序交付、产生 NACK。
    class Receiver
    {
    public:
        void setKeys(const crypto::SessionKeys &k) { codec_.setKeys(k); }

        // / 喂一个数据报；返回因此凑齐的整帧（按序）。`open` 失败或不是
        // / Data 包时返回空且不改变状态。
        [[nodiscard]] QList<QByteArray> feed(const QByteArray &datagram,
                                             bool *needKeyframe = nullptr);

        // / 该发的 NACK（没有缺片时返回空列表）。
        [[nodiscard]] QList<QByteArray> pendingNacks();

        // / 距今多久没收到新的 Data 包（毫秒）；从未收到返回 -1。
        [[nodiscard]] qint64 silentMs() const;

        [[nodiscard]] quint64 droppedFrames() const { return dropped_; }
        [[nodiscard]] quint64 deliveredFrames() const { return delivered_; }

        void reset();

    private:
        struct Frame
        {
            quint32 frame = 0;
            quint32 base = 0;  // 首片 seq
            quint16 total = 0;
            qint64 firstAt = 0;
            qint64 lastAt = 0;
            QList<QByteArray> chunks;
            QSet<quint16> missing;
        };

        int findFrame(quint32 frame) const;
        void flush(Frame &f, QList<QByteArray> *out);
        void prune(bool *needKeyframe);

        Codec codec_;
        quint32 nextCtlSeq_ = 1;
        bool primed_ = false;
        quint32 expectFrame_ = 0;
        QList<Frame> frames_;
        qint64 lastDataAt_ = 0;
        quint64 dropped_ = 0;
        quint64 delivered_ = 0;
        quint64 dupOrLate_ = 0;
    };
}  // namespace tl::rudp
