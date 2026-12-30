#pragma once

#include <QByteArray>
#include <cstdint>

// / 帧加密：AES-256-CTR + HMAC-SHA256(截断 16)。
// / 与服务端 server/core/frame_auth.py 必须逐字节一致，否则连上就"静默丢帧"。
namespace tl::crypto
{
    inline constexpr int kIvLen = 12;
    inline constexpr int kTagLen = 16;
    inline constexpr int kKeyLen = 32;

    struct SessionKeys
    {
        QByteArray enc;
        QByteArray mac;
    };

    /**
     * / master = HMAC-SHA256(PSK, client_nonce || server_nonce)
     * / enc/mac = HKDF-SHA256(master, info="enc"/"mac")
     */
    SessionKeys derive(const QByteArray &psk, const QByteArray &clientNonce,
                       const QByteArray &serverNonce);

    QByteArray hmacSha256(const QByteArray &key, const QByteArray &data);
    QByteArray aesCtr(const QByteArray &key, const QByteArray &iv12, const QByteArray &data);

    // / 发送端：IV 单调递增，与 Python 端 int->12 字节大端一致。
    class Cryptor
    {
    public:
        explicit Cryptor(const SessionKeys &k);
        // / 视频帧：len(4) | iv(12) | tag(16) | ct
        QByteArray pack(const QByteArray &payload);
        // / 输入帧内容：iv(12) | tag(16) | ct，tag 覆盖 iv|type|ct
        QByteArray sealInput(uint8_t type, const QByteArray &plain);

    private:
        QByteArray nextIv();
        SessionKeys keys_;
        quint64 iv_ = 0;  // 高 32 位固定为 0，低 64 位递增
    };

    // / 接收端：验签 + IV 新鲜度 + 解密
    class Verifier
    {
    public:
        explicit Verifier(const SessionKeys &k);
        bool open(const QByteArray &iv, const QByteArray &tag, const QByteArray &ct,
                  QByteArray *out);

    private:
        SessionKeys keys_;
        quint64 lastIv_ = 0;
        bool hasLast_ = false;
    };
}  // namespace tl::crypto
