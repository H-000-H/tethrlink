#include "core/protocol.hh"

#include <QtEndian>

namespace tl::proto
{
    namespace
    {
        void putU16(QByteArray &b, quint16 v)
        {
            b.append(char(v >> 8));
            b.append(char(v & 0xff));
        }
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
        out.reserve(kHelloHead + opt.deviceName.toUtf8().size());
        out.append(kHello, 6);
        QByteArray id = opt.deviceId.left(16);
        id.append(QByteArray(16 - id.size(), '\0'));
        out.append(id);
        putU32(out, quint32(opt.screenW));
        putU32(out, quint32(opt.screenH));
        // 名字定长不上限：服务端按 64 字节截断，超长也不会把扩展块挤错位
        QByteArray name = opt.deviceName.toUtf8().left(kMaxDeviceName);
        out.append(name);
        return out;
    }

    QByteArray buildExtension(const ExtOptions &opt)
    {
        QByteArray payload(kExtLen, '\0');
        payload[0] = char(opt.caps);
        payload[1] = char((opt.fps >> 8) & 0xff);
        payload[2] = char(opt.fps & 0xff);
        payload[3] = char(opt.mirror ? 0x01 : 0x00);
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
        // connect 夹在 tag 与 version 之间：它是身份的一部分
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
        QByteArray m = buf.left(6);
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

        // 应答后是可选的文本行。**只在确实以 TLPI1 开头时才动 buf**：
        // 老服务端不发坐标，接下来的第一个字节就是帧长度的高位，
        // 乱找 '\n' 会把帧流咬掉一块。
        if (buf.startsWith("TLPI1|"))
        {
            // 坐标行一定会整行到达：服务端是一次 sendall 发出去的，而且
            // 它比 MTU 小得多，不会被拆包。真收不全就说明对端在胡来，
            // 直接当没有，退回 TCP —— 绝不能把半行留在 buf 里，否则它
            // 会被当帧长度读，整条流从第一个字节就错位。
            int nl = buf.indexOf('\n');
            if (nl < 0 && buf.size() <= 512)
                return std::nullopt;  // 调用方会回到"握手未完成"，下次再试
            if (nl > 0 && nl < 512)
            {
                r.udpCoordinate = buf.left(nl).trimmed();
                buf.remove(0, nl + 1);
            }
            else
            {
                buf.remove(0, qMin(buf.size(), 512));
            }
        }
        return r;
    }

    QByteArray buildInputFrame(uint8_t type, const QByteArray &body, const QByteArray &iv,
                               const QByteArray &tag, const QByteArray &ct)
    {
        QByteArray out;
        out.reserve(2 + body.size());
        out.append(char(type));
        out.append(char(body.size() & 0xff));
        out.append(body);
        return out;
    }
}  // namespace tl::proto
