#include "client/crypto.hh"

#include <QMessageAuthenticationCode>
#include <QRandomGenerator>
#include <algorithm>
#include <array>
#include <cstring>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#ifndef NT_SUCCESS
#define NT_SUCCESS(Status) (static_cast<NTSTATUS>(Status) >= 0)
#endif
#else
#include <openssl/evp.h>
#endif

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
        QMessageAuthenticationCode mac(QCryptographicHash::Sha256);
        mac.setKey(key);
        mac.addData(data);
        return mac.result();
    }

    QByteArray aesCtr(const QByteArray &key, const QByteArray &iv12, const QByteArray &data)
    {
        if (data.isEmpty())
            return {};
        std::array<unsigned char, 16> counter{};
        const int copyLen = std::min<int>(12, int(iv12.size()));
        if (copyLen > 0)
            std::memcpy(counter.data(), iv12.constData(), static_cast<std::size_t>(copyLen));

#ifdef _WIN32
        // Windows 原生 CNG AES-256-CTR（基于 ECB 加密 128 位大端计数器块），无需外部 OpenSSL DLL。
        BCRYPT_ALG_HANDLE alg = nullptr;
        BCRYPT_KEY_HANDLE kh = nullptr;
        if (!NT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_AES_ALGORITHM, nullptr, 0)))
            return {};
        if (!NT_SUCCESS(BCryptSetProperty(
                alg, BCRYPT_CHAINING_MODE,
                reinterpret_cast<PUCHAR>(const_cast<wchar_t *>(BCRYPT_CHAIN_MODE_ECB)),
                sizeof(BCRYPT_CHAIN_MODE_ECB), 0)))
        {
            BCryptCloseAlgorithmProvider(alg, 0);
            return {};
        }
        DWORD objLen = 0;
        DWORD cb = 0;
        if (!NT_SUCCESS(BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH,
                                          reinterpret_cast<PUCHAR>(&objLen), sizeof(objLen), &cb,
                                          0))
            || objLen == 0)
        {
            BCryptCloseAlgorithmProvider(alg, 0);
            return {};
        }
        QByteArray keyObj(int(objLen), '\0');
        if (!NT_SUCCESS(BCryptGenerateSymmetricKey(
                alg, &kh, reinterpret_cast<PUCHAR>(keyObj.data()), objLen,
                const_cast<PUCHAR>(reinterpret_cast<const unsigned char *>(key.constData())),
                static_cast<ULONG>(key.size()), 0)))
        {
            BCryptCloseAlgorithmProvider(alg, 0);
            return {};
        }

        // 批量生成整段计数器块一次 BCryptEncrypt，减少系统调用次数。
        const int total = int(data.size());
        const int blocks = (total + 15) / 16;
        QByteArray ks(blocks * 16, '\0');
        auto *ksPtr = reinterpret_cast<unsigned char *>(ks.data());
        for (int b = 0; b < blocks; ++b)
        {
            std::memcpy(ksPtr + static_cast<std::size_t>(b) * 16, counter.data(), 16);
            for (int i = 15; i >= 0; --i)
                if (++counter[static_cast<std::size_t>(i)] != 0)
                    break;
        }
        ULONG encLen = 0;
        const NTSTATUS st =
            BCryptEncrypt(kh, ksPtr, static_cast<ULONG>(ks.size()), nullptr, nullptr, 0, ksPtr,
                          static_cast<ULONG>(ks.size()), &encLen, 0);
        BCryptDestroyKey(kh);
        BCryptCloseAlgorithmProvider(alg, 0);
        if (!NT_SUCCESS(st))
            return {};

        QByteArray out(total, '\0');
        const auto *src = reinterpret_cast<const unsigned char *>(data.constData());
        auto *dst = reinterpret_cast<unsigned char *>(out.data());
        for (int i = 0; i < total; ++i)
            dst[i] = src[i] ^ ksPtr[i];
        return out;
#else
        EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
        if (!ctx)
            return {};
        QByteArray out(data.size() + 16, '\0');
        int outLen = 0;
        int finalLen = 0;
        EVP_EncryptInit_ex(ctx, EVP_aes_256_ctr(), nullptr,
                           reinterpret_cast<const unsigned char *>(key.constData()),
                           counter.data());
        EVP_EncryptUpdate(ctx, reinterpret_cast<unsigned char *>(out.data()), &outLen,
                          reinterpret_cast<const unsigned char *>(data.constData()),
                          int(data.size()));
        EVP_EncryptFinal_ex(ctx, reinterpret_cast<unsigned char *>(out.data()) + outLen, &finalLen);
        EVP_CIPHER_CTX_free(ctx);
        out.resize(outLen + finalLen);
        return out;
#endif
    }

    SessionKeys derive(const QByteArray &psk, const QByteArray &clientNonce,
                       const QByteArray &serverNonce)
    {
        const QByteArray master = hmacSha256(psk, clientNonce + serverNonce);
        const QByteArray prk = hmacSha256("tethrlink-hkdf-salt", master);

        SessionKeys k;
        k.enc = hkdfExpand(prk, "enc", kKeyLen);
        k.mac = hkdfExpand(prk, "mac", kKeyLen);
        return k;
    }

    Cryptor::Cryptor(const SessionKeys &k) : keys_(k)
    {
        const quint32 hi = quint32(QRandomGenerator::global()->generate());
        const quint32 lo = quint32(QRandomGenerator::global()->generate());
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
        const QByteArray iv = nextIv();
        const QByteArray ct = aesCtr(keys_.enc, iv, payload);
        const QByteArray tag = hmacSha256(keys_.mac, iv + ct).left(kTagLen);

        QByteArray out;
        out.reserve(4 + iv.size() + tag.size() + ct.size());
        const quint32 len = quint32(iv.size() + tag.size() + ct.size());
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
        const QByteArray iv = nextIv();
        const QByteArray ct = aesCtr(keys_.enc, iv, plain);
        const QByteArray tag =
            hmacSha256(keys_.mac, iv + QByteArray(1, char(type)) + ct).left(kTagLen);
        return iv + tag + ct;
    }

    Verifier::Verifier(const SessionKeys &k) : keys_(k) {}

    bool Verifier::open(const QByteArray &iv, const QByteArray &tag, const QByteArray &ct,
                        QByteArray *out)
    {
        if (iv.size() != kIvLen || tag.size() != kTagLen)
            return false;
        const QByteArray expect = hmacSha256(keys_.mac, iv + ct).left(kTagLen);
        if (expect != tag)
            return false;
        quint64 v = 0;
        for (char c : iv)
            v = (v << 8) | quint8(c);
        if (hasLast_ && v <= lastIv_)
            return false;
        lastIv_ = v;
        hasLast_ = true;
        if (out)
            *out = aesCtr(keys_.enc, iv, ct);
        return true;
    }
}  // namespace tl::crypto
