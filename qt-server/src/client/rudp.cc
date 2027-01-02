#include "client/rudp.hh"

#include <cstring>

namespace tl::rudp
{
    namespace
    {
        constexpr char kMagic[4] = {'T', 'L', 'U', '1'};
        constexpr int kMaxReorderFrames = 64;  // 最多容忍多少帧乱序
        constexpr int kMaxAssembling = 512;    // 同时重组的帧上限

        void put16(QByteArray &b, quint16 v)
        {
            b.append(char((v >> 8) & 0xff));
            b.append(char(v & 0xff));
        }
        void put32(QByteArray &b, quint32 v)
        {
            b.append(char((v >> 24) & 0xff));
            b.append(char((v >> 16) & 0xff));
            b.append(char((v >> 8) & 0xff));
            b.append(char(v & 0xff));
        }
        quint16 get16(const char *p)
        {
            const auto *u = reinterpret_cast<const quint8 *>(p);
            return quint16((u[0] << 8) | u[1]);
        }
        quint32 get32(const char *p)
        {
            const auto *u = reinterpret_cast<const quint8 *>(p);
            return quint32(u[0]) << 24 | quint32(u[1]) << 16 | quint32(u[2]) << 8 | quint32(u[3]);
        }

    }  // namespace

    /** ── Codec ─────────────────────────────────────────────────────────────── */
    QByteArray Codec::seal(quint8 type, quint8 flags, quint32 seq, quint32 base, quint32 frame,
                           quint16 index, quint16 total, const QByteArray &chunk) const
    {
        // 注意用 resize 定长再按下标写：reserve 只分配容量、size 仍是 0，
        // 之后 append 会从偏移 0 开始写，把头部整块错位 —— 这个坑踩过一次。
        QByteArray out(kHeaderLen, '\0');
        auto *p = reinterpret_cast<uchar *>(out.data());
        std::memcpy(p, kMagic, 4);
        p[4] = type;
        p[5] = flags;
        // 头部按大端写入
        auto w32 = [](uchar *d, quint32 v) {
            d[0] = uchar((v >> 24) & 0xff);
            d[1] = uchar((v >> 16) & 0xff);
            d[2] = uchar((v >> 8) & 0xff);
            d[3] = uchar(v & 0xff);
        };
        auto w16 = [](uchar *d, quint16 v) {
            d[0] = uchar((v >> 8) & 0xff);
            d[1] = uchar(v & 0xff);
        };
        w32(p + 6, seq);
        w32(p + 10, base);
        w32(p + 14, frame);
        w16(p + 18, index);
        w16(p + 20, total);
        w16(p + 22, quint16(chunk.size()));
        // 偏移 24..25 留作对齐/扩展，当前为 0

        // 载荷**不加密**。这不是省事：tlstream 交给这里的每一帧已经做过
        // AES-256-CTR + HMAC，这里再 CTR 一次等于双重加密 —— 接收端解一层
        // 拿到的还是密文，解码器必然花屏。本层只负责分片、重组、完整性。
        // 与服务端 rudp_tunnel._Codec 逐字节一致，改必须成对。
        out.append(chunk);
        // 认证范围 = 头部 + 密文，不含 MAC 本身
        const QByteArray mac =
            hasKeys_ ? crypto::hmacSha256(keys_.mac, out).left(kMacLen) : QByteArray(kMacLen, '\0');
        out.append(mac);
        return out;
    }

    bool Codec::open(const QByteArray &datagram, quint8 *type, quint8 *flags, quint32 *seq,
                     quint32 *base, quint32 *frame, quint16 *index, quint16 *total,
                     QByteArray *plain) const
    {
        if (datagram.size() < kHeaderLen + kMacLen)
            return false;
        if (std::memcmp(datagram.constData(), kMagic, 4) != 0)
            return false;
        const quint16 len = get16(datagram.constData() + 22);
        if (datagram.size() != kHeaderLen + int(len) + kMacLen)
            return false;

        if (hasKeys_)
        {
            const QByteArray signedPart = datagram.left(datagram.size() - kMacLen);
            const QByteArray mac = crypto::hmacSha256(keys_.mac, signedPart).left(kMacLen);
            // 定长比较：防止通过提前返回的时序差异猜 MAC
            unsigned diff = 0;
            const QByteArray got = datagram.right(kMacLen);
            for (int i = 0; i < kMacLen; ++i)
                diff |= unsigned(quint8(mac.at(i)) ^ quint8(got.at(i)));
            if (diff != 0)
                return false;
        }

        *type = quint8(datagram.at(4));
        *flags = quint8(datagram.at(5));
        *seq = get32(datagram.constData() + 6);
        *base = get32(datagram.constData() + 10);
        *frame = get32(datagram.constData() + 14);
        *index = get16(datagram.constData() + 18);
        *total = get16(datagram.constData() + 20);

        // 对称的另一半：载荷原样取回（见 seal 里为什么不再 CTR）。
        *plain = datagram.mid(kHeaderLen, len);
        return true;
    }

    /** ── Sender ────────────────────────────────────────────────────────────── */
    QList<QByteArray> Sender::fragment(const QByteArray &payload, quint32 frame)
    {
        QList<QByteArray> out;
        const int total = (payload.size() + kMaxChunk - 1) / kMaxChunk;
        if (total <= 0 || total > 65535 || !codec_.hasKeys())
            return out;

        if (ring_.size() != kSendRing)
            ring_.resize(kSendRing);

        const quint32 base = nextSeq_;
        out.reserve(total);
        for (int i = 0; i < total; ++i)
        {
            const QByteArray chunk = payload.mid(i * kMaxChunk, kMaxChunk);
            const quint8 flags = (i == total - 1) ? 0x01 : 0x00;
            const quint32 seq = nextSeq_++;
            QByteArray dg =
                codec_.seal(Data, flags, seq, base, frame, quint16(i), quint16(total), chunk);
            Slot &slot = ring_[int(seq % quint32(kSendRing))];
            slot.bytes = dg;
            slot.frame = frame;
            slot.index = quint16(i);
            slot.used = true;
            out.append(std::move(dg));
        }
        nextFrame_ = frame + 1;  // 调用方传进来的帧号也只用来标识这一帧
        lastDataAt_ = QDateTime::currentMSecsSinceEpoch();
        return out;
    }

    QList<QByteArray> Sender::onNack(const QByteArray &datagram)
    {
        QList<QByteArray> out;
        quint8 type = 0, flags = 0;
        quint32 seq = 0, base = 0, frame = 0;
        quint16 index = 0, total = 0;
        QByteArray body;
        if (!codec_.open(datagram, &type, &flags, &seq, &base, &frame, &index, &total, &body))
            return out;
        if (type != Nack || body.size() < 6)
            return out;

        // NACK 体：frame(4) | count(2) | count × index(2)
        const quint32 wantFrame = get32(body.constData());
        const quint16 count = get16(body.constData() + 4);
        if (body.size() < 6 + 2 * int(count))
            return out;
        if (ring_.isEmpty())
            return out;
        for (quint16 i = 0; i < count; ++i)
        {
            const quint16 idx = get16(body.constData() + 6 + 2 * i);
            // 该帧的首片 seq 已知（base），index 顺推即可定位缓冲槽
            const quint32 s = base + quint32(idx);
            const Slot &slot = ring_.at(int(s % quint32(kSendRing)));
            if (!slot.used || slot.frame != wantFrame || slot.index != idx)
                continue;  // 已出缓冲（槽被新片覆盖），只能等接收端超时
            out.append(slot.bytes);
        }
        return out;
    }

    QByteArray Sender::control(quint8 type, const QByteArray &body) const
    {
        return codec_.seal(type, 0, 0, 0, 0, 0, 0, body);
    }

    qint64 Sender::idleMs() const
    {
        if (lastDataAt_ == 0)
            return -1;
        return QDateTime::currentMSecsSinceEpoch() - lastDataAt_;
    }

    /** ── Receiver ──────────────────────────────────────────────────────────── */
    void Receiver::flush(Frame &f, QList<QByteArray> *out)
    {
        QByteArray whole;
        whole.reserve(f.total * (kMaxChunk));
        for (const auto &c : f.chunks)
            whole += c;
        ++delivered_;
        f.total = 0;
        f.missing.clear();
        f.chunks.clear();
        out->append(std::move(whole));
    }

    int Receiver::findFrame(quint32 frame) const
    {
        for (int i = 0; i < frames_.size(); ++i)
            if (frames_.at(i).total != 0 && frames_.at(i).frame == frame)
                return i;
        return -1;
    }

    void Receiver::prune(bool *needKeyframe)
    {
        // 已交付/已放弃的帧（total == 0）和超时帧一起清；reorder 窗口外的也清
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        for (int i = frames_.size() - 1; i >= 0; --i)
        {
            Frame &f = frames_[i];
            if (f.total == 0)
            {
                frames_.removeAt(i);
                continue;
            }
            // 帧太老：整帧放弃（不计 dropped，除非它就是期望帧）
            if (now - f.firstAt > kFrameDeadlineMs)
            {
                if (f.frame == expectFrame_)
                {
                    ++expectFrame_;
                    ++dropped_;
                    if (needKeyframe)
                        *needKeyframe = true;  // 整帧丢了，后面全是 P 帧，必须补 IDR
                }
                frames_.removeAt(i);
                continue;
            }
            if (int(f.frame - expectFrame_) > kMaxReorderFrames)
            {
                frames_.removeAt(i);
                continue;
            }
        }
        while (frames_.size() > kMaxAssembling)
            frames_.removeFirst();
    }

    QList<QByteArray> Receiver::feed(const QByteArray &datagram, bool *needKeyframe)
    {
        QList<QByteArray> out;
        // 注意：不清零 needKeyframe。一次调用里可能先放弃超时帧、再交付新帧，
        // 两个分支都会走到；如果这里清零，放弃那条路径的信号就被后面覆盖掉了。
        // 调用方在每轮喂包前自己清零即可。

        quint8 type = 0, flags = 0;
        quint32 seq = 0, base = 0, frame = 0;
        quint16 index = 0, total = 0;
        QByteArray plain;
        if (!codec_.open(datagram, &type, &flags, &seq, &base, &frame, &index, &total, &plain))
            return out;
        if (type != Data || total == 0 || index >= total)
            return out;

        lastDataAt_ = QDateTime::currentMSecsSinceEpoch();
        if (!primed_)
        {
            primed_ = true;
            expectFrame_ = frame;  // 首帧直接对齐，否则会被当旧帧丢掉
        }
        // 已经越过它的帧（迟到片）直接丢；缺口过大说明中间丢了一整段
        if (int(frame - expectFrame_) < 0)
        {
            ++dupOrLate_;
            return out;
        }
        if (int(frame - expectFrame_) > kMaxReorderFrames)
        {
            // 中间整段丢失：跳过去。只跳过到达的这一帧之前的那些。
            expectFrame_ = frame;
            frames_.clear();
        }

        int slot = findFrame(frame);
        if (slot < 0)
        {
            Frame nf;
            nf.frame = frame;
            nf.base = base;
            nf.total = total;
            nf.firstAt = QDateTime::currentMSecsSinceEpoch();
            nf.lastAt = nf.firstAt;
            nf.chunks.resize(total);
            for (quint16 i = 0; i < total; ++i)
                nf.missing.insert(i);
            frames_.append(nf);
            slot = frames_.size() - 1;
        }
        // 注意：这里必须用下标而不是指针 —— 上面若发生了 append，
        // QList 会重新分配，任何在此之前取的元素指针都悬空了。
        {
            const Frame &chk = frames_.at(slot);
            if (chk.total != total || !chk.missing.contains(index))
                return out;  // 重复片
        }
        Frame &target = frames_[slot];

        // 校验 base 一致性：同一帧的所有片必须报同一个首片 seq，
        // 否则说明缓冲槽已被覆盖（seq 回绕），这一帧已无法正确拼装。
        if (target.base != base)
        {
            target.missing.clear();
            target.total = 0;
            if (target.frame == expectFrame_)
            {
                ++expectFrame_;
                ++dropped_;
                if (needKeyframe)
                    *needKeyframe = true;
            }
            return out;
        }

        target.chunks[index] = plain;
        target.missing.remove(index);
        target.lastAt = QDateTime::currentMSecsSinceEpoch();

        // 按帧序交付：只有等于 expectFrame_ 且凑齐的才能吐出去；
        // 更早的帧如果卡住，它的超时会让它被放弃，expectFrame_ 随之推进。
        for (;;)
        {
            int idx = -1;
            for (int i = 0; i < frames_.size(); ++i)
            {
                const Frame &f = frames_.at(i);
                if (f.total != 0 && f.frame == expectFrame_ && f.missing.isEmpty())
                {
                    idx = i;
                    break;
                }
            }
            if (idx < 0)
                break;
            const quint32 doneFrame = frames_.at(idx).frame;
            flush(frames_[idx], &out);
            frames_.removeAt(idx);
            expectFrame_ = doneFrame + 1;
        }

        prune(needKeyframe);
        return out;
    }

    QList<QByteArray> Receiver::pendingNacks()
    {
        QList<QByteArray> out;
        if (frames_.isEmpty() || !codec_.hasKeys())
            return out;
        // 只对最老的未完成帧报缺。报多了等于放大上行流量，而且
        // 后面的帧大多是自己丢的，先补老帧才有意义。
        const Frame *oldest = nullptr;
        for (const auto &f : frames_)
        {
            if (f.total == 0 || f.missing.isEmpty())
                continue;
            if (!oldest || int(f.frame - oldest->frame) < 0)
                oldest = &f;
        }
        if (!oldest || oldest->frame != expectFrame_)
            return out;  // 不是挡路的帧，先不补

        QByteArray body;
        put32(body, oldest->frame);
        put16(body, quint16(oldest->missing.size()));
        for (quint16 idx : oldest->missing)
            put16(body, idx);

        out.append(codec_.seal(Nack, 0, nextCtlSeq_++, oldest->base, oldest->frame, 0, 0, body));
        return out;
    }

    void Receiver::reset()
    {
        primed_ = false;
        expectFrame_ = 0;
        frames_.clear();
        lastDataAt_ = 0;
        dropped_ = 0;
        delivered_ = 0;
        dupOrLate_ = 0;
    }

    qint64 Receiver::silentMs() const
    {
        if (lastDataAt_ == 0)
            return -1;
        return QDateTime::currentMSecsSinceEpoch() - lastDataAt_;
    }
}  // namespace tl::rudp
