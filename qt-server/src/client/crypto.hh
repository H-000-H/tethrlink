#pragma once

#include <QByteArray>
#include <cstdint>

namespace tl::crypto
{
    inline constexpr int kKeyLen = 32;
    inline constexpr int kIvLen = 12;
    inline constexpr int kTagLen = 16;

    struct SessionKeys
    {
        QByteArray enc;  // 32 字节 AES-256
        QByteArray mac;  // 32 字节 HMAC-SHA256
    };

    QByteArray hmacSha256(const QByteArray &key, const QByteArray &data);
    QByteArray aesCtr(const QByteArray &key, const QByteArray &iv12, const QByteArray &data);

    /** HKDF-SHA256 派生（与服务端 core/frame_auth.cc 逐字节一致） */
    SessionKeys derive(const QByteArray &psk, const QByteArray &clientNonce,
                       const QByteArray &serverNonce);

    class Cryptor
    {
    public:
        explicit Cryptor(const SessionKeys &k);
        QByteArray pack(const QByteArray &payload);
        QByteArray sealInput(uint8_t type, const QByteArray &plain);

    private:
        QByteArray nextIv();
        SessionKeys keys_;
        quint64 iv_ = 0;
    };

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
