#include "client/protocol.hh"

#include <QtEndian>

namespace tl::proto
{
    namespace
    {
        void putU32(QByteArray &b, quint32 v)
        {
            b.append(char((v >> 24) & 0xff));
            b.append(char((v >> 16) & 0xff));
            b.append(char((v >> 8) & 0xff));
            b.append(char(v & 0xff));
        }
    }  // namespace

    QByteArray buildHello(const HelloOptions &opt)
    {
        QByteArray out;
        out.reserve(kHelloHead + kMaxDeviceName);
        out.append(kHello, 6);
        QByteArray id = opt.deviceId.left(16);
        id.append(QByteArray(16 - id.size(), '\0'));
        out.append(id);
        putU32(out, quint32(opt.screenW));
        putU32(out, quint32(opt.screenH));
        // 名字字段必须零填充至固定 64 字节（总头长 94 字节），与 HelloMessage.kt / HelloReader 对齐，
        // 避免后续 TLX1 扩展块被吞进设备名区导致握手失败。
        QByteArray name = opt.deviceName.toUtf8().left(kMaxDeviceName);
        name.append(QByteArray(kMaxDeviceName - name.size(), '\0'));
        out.append(name);
        return out;
    }

    QByteArray buildExtension(const ExtOptions &opt)
    {
        QByteArray payload(kExtLen, '\0');
        payload[0] = char(opt.caps);
        payload[1] = char((opt.fps >> 8) & 0xff);
        payload[2] = char(opt.fps & 0xff);
        uint8_t flags = kFlagServerNotice;
        if (opt.mirror)
            flags |= kFlagMirror;
        payload[3] = char(flags);
        payload[4] = char((opt.bitrateKbps >> 8) & 0xff);
        payload[5] = char(opt.bitrateKbps & 0xff);
        payload[6] = char((opt.width >> 8) & 0xff);
        payload[7] = char(opt.width & 0xff);
        payload[8] = char((opt.height >> 8) & 0xff);
        payload[9] = char(opt.height & 0xff);
        payload[10] = char(opt.codecPref);

        QByteArray tag(kClientTag);
        tag = tag.left(kTagLen);
        tag.append(QByteArray(kTagLen - tag.size(), '\0'));
        payload.replace(11, kTagLen, tag);

        QByteArray ver(kClientVersion);
        ver = ver.left(kVersionLen);
        ver.append(QByteArray(kVersionLen - ver.size(), '\0'));
        QByteArray connect = opt.connect.left(kConnectLen);
        connect.append(QByteArray(kConnectLen - connect.size(), '\0'));
        payload.replace(19, kConnectLen, connect);
        payload.replace(19 + kConnectLen, kVersionLen, ver);

        QByteArray nonce = opt.clientNonce.left(kNonceLen);
        nonce.append(QByteArray(kNonceLen - nonce.size(), '\0'));
        payload.replace(19 + kConnectLen + kVersionLen, kNonceLen, nonce);

        QByteArray out;
        out.append("TLX1", 4);
        out.append(char(kExtLen));
        out.append(payload);
        return out;
    }

    std::optional<Reply> parseReply(QByteArray &buf, QByteArray *magic)
    {
        if (buf.size() < 6)
            return std::nullopt;
        const QByteArray m = buf.left(6);
        if (magic)
            *magic = m;
        if (m != QByteArray(kOk) && m != QByteArray(kOk2))
            return std::nullopt;
        if (buf.size() < 15 + kNonceLen + kConnectLen)
            return std::nullopt;

        Reply r;
        r.inputNegotiated = (m == QByteArray(kOk2));
        r.width = qFromBigEndian<quint32>(reinterpret_cast<const uchar *>(buf.constData() + 6));
        r.height = qFromBigEndian<quint32>(reinterpret_cast<const uchar *>(buf.constData() + 10));
        r.codec = quint8(buf.at(14));
        r.serverNonce = buf.mid(15, kNonceLen);
        r.serverConnect = buf.mid(15 + kNonceLen, kConnectLen);
        buf.remove(0, 15 + kNonceLen + kConnectLen);

        if (buf.startsWith("TLPI1|"))
        {
            const int nl = buf.indexOf('\n');
            if (nl < 0 && buf.size() <= 512)
                return std::nullopt;
            if (nl > 0 && nl < 512)
            {
                r.udpCoordinate = buf.left(nl).trimmed();
                buf.remove(0, nl + 1);
            }
            else
            {
                buf.remove(0, qMin(int(buf.size()), 512));
            }
        }
        return r;
    }
}  // namespace tl::proto
