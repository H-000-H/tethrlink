#include "core/crypto.hh"

#include <QMessageAuthenticationCode>
#include <QRandomGenerator>
#include <cstring>
#include <openssl/evp.h>

namespace tl::crypto
{
    namespace
    {
        QByteArray hkdfExpand(const QByteArray &prk, const QByteArray &info, int len)
        {
            QByteArray out;
            QByteArray t;
            for (int counter = 1; out.size() < len; ++counter)
            {
                QByteArray msg = t + info + QByteArray(1, char(counter));
                t = hmacSha256(prk, msg);
                out += t;
            }
            return out.left(len);
        }
    }  // namespace

    QByteArray hmacSha256(const QByteArray &key, const QByteArray &data)
    {
        // 用 Qt 的实现而不是 OpenSSL 的 HMAC()：
        // OpenSSL 3.0 起 HMAC() 已是 deprecated 的便捷函数，4.x 里直接删掉了
        // （Windows 侧只能拿到 MSYS2 的 4.1，编译就断在这里）。
        // 结果与 Python 的 hmac.new(...).digest() 逐字节一致，算法本来就只有一种。
        QMessageAuthenticationCode mac(QCryptographicHash::Sha256);
        mac.setKey(key);
        mac.addData(data);
        return mac.result();
    }

    QByteArray aesCtr(const QByteArray &key, const QByteArray &iv12, const QByteArray &data)
    {
        QByteArray iv16 = iv12.left(12);
        iv16.append(QByteArray(4, '\0'));  // Python 端 iv16 = iv(12) + 4 个零

        EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
        if (!ctx)
            return {};
        QByteArray out(data.size() + 16, '\0');
        int outLen = 0, finalLen = 0;
        EVP_EncryptInit_ex(ctx, EVP_aes_256_ctr(), nullptr,
                           reinterpret_cast<const unsigned char *>(key.constData()),
                           reinterpret_cast<const unsigned char *>(iv16.constData()));
        EVP_EncryptUpdate(ctx, reinterpret_cast<unsigned char *>(out.data()), &outLen,
                          reinterpret_cast<const unsigned char *>(data.constData()), data.size());
        EVP_EncryptFinal_ex(ctx, reinterpret_cast<unsigned char *>(out.data()) + outLen, &finalLen);
        EVP_CIPHER_CTX_free(ctx);
        out.resize(outLen + finalLen);
        return out;
    }

    SessionKeys derive(const QByteArray &psk, const QByteArray &clientNonce,
                       const QByteArray &serverNonce)
    {
        QByteArray master = hmacSha256(psk, clientNonce + serverNonce);
        // Python: hmac.new(b"tethrlink-hkdf-salt", master) —— key 是 salt，msg 是 master
        QByteArray prk = hmacSha256("tethrlink-hkdf-salt", master);

        SessionKeys k;
        k.enc = hkdfExpand(prk, "enc", kKeyLen);
        k.mac = hkdfExpand(prk, "mac", kKeyLen);
        return k;
    }

    Cryptor::Cryptor(const SessionKeys &k) : keys_(k)
    {
        // 随机起点，之后严格 +1（服务端只校验单调性，不要求起始值）
        quint32 hi = quint32(QRandomGenerator::global()->generate());
        quint32 lo = quint32(QRandomGenerator::global()->generate());
        iv_ = (quint64(hi) << 32) | lo;
    }

    QByteArray Cryptor::nextIv()
    {
        iv_ = (iv_ + 1) & ((quint64(1) << 63) - 1);
        QByteArray iv(kIvLen, '\0');
        for (int i = 0; i < 8; ++i)
            iv[kIvLen - 1 - i] = char((iv_ >> (8 * i)) & 0xff);
        return iv;
    }

    QByteArray Cryptor::pack(const QByteArray &payload)
    {
        QByteArray iv = nextIv();
        QByteArray ct = aesCtr(keys_.enc, iv, payload);
        QByteArray tag = hmacSha256(keys_.mac, iv + ct).left(kTagLen);

        QByteArray out;
        out.reserve(4 + iv.size() + tag.size() + ct.size());
        quint32 len = quint32(iv.size() + tag.size() + ct.size());
        out.append(char((len >> 24) & 0xff));
        out.append(char((len >> 16) & 0xff));
        out.append(char((len >> 8) & 0xff));
        out.append(char(len & 0xff));
        out += iv;
        out += tag;
        out += ct;
        return out;
    }

    QByteArray Cryptor::sealInput(uint8_t type, const QByteArray &plain)
    {
        QByteArray iv = nextIv();
        QByteArray ct = aesCtr(keys_.enc, iv, plain);
        QByteArray tag = hmacSha256(keys_.mac, iv + QByteArray(1, char(type)) + ct).left(kTagLen);
        return iv + tag + ct;
    }

    Verifier::Verifier(const SessionKeys &k) : keys_(k) {}

    bool Verifier::open(const QByteArray &iv, const QByteArray &tag, const QByteArray &ct,
                        QByteArray *out)
    {
        if (iv.size() != kIvLen || tag.size() != kTagLen)
            return false;
        QByteArray expect = hmacSha256(keys_.mac, iv + ct).left(kTagLen);
        if (expect != tag)
            return false;
        quint64 v = 0;
        for (char c : iv)
            v = (v << 8) | quint8(c);
        if (hasLast_ && v <= lastIv_)
            return false;  // 重放
        lastIv_ = v;
        hasLast_ = true;
        if (out)
            *out = aesCtr(keys_.enc, iv, ct);
        return true;
    }
}  // namespace tl::crypto
