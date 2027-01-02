#include "core/frame_auth.hh"

#include <openssl/core_names.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

namespace tethrlink::crypto
{

    namespace
    {

        constexpr std::size_t kSha256Len = 32;

        /**
         * 热路径的 AES-GCM / AES-CTR EVP_CIPHER_CTX 复用（按密钥缓存 key schedule）：
         * 同一会话内密钥不变时跳过 `EVP_CIPHER_CTX_reset` + 完整 AES 轮密钥扩展，
         * 每帧仅更新 12/16 字节 IV，大幅降低输入/视频加解密单帧 CPU 开销。
         */
        struct KeyedCipherHolder
        {
            EVP_CIPHER_CTX *ctx = nullptr;
            std::array<std::uint8_t, proto::kKeyLen> cached_key{};
            int mode = 0;  // 0=未初始化, 1=CTR, 2=GCM-ENC, 3=GCM-DEC
            KeyedCipherHolder() { ctx = EVP_CIPHER_CTX_new(); }
            ~KeyedCipherHolder()
            {
                if (ctx != nullptr)
                    EVP_CIPHER_CTX_free(ctx);
            }
            KeyedCipherHolder(const KeyedCipherHolder &) = delete;
            auto operator=(const KeyedCipherHolder &) -> KeyedCipherHolder & = delete;
        };

        [[nodiscard]] inline auto tl_hmac_ctx(Bytes key) noexcept -> EVP_MAC_CTX *
        {
            struct HmacHolder
            {
                EVP_MAC *mac = nullptr;
                EVP_MAC_CTX *ctx = nullptr;
                std::array<std::uint8_t, proto::kKeyLen> cached_key{};
                std::size_t cached_len = 0;
                bool seeded = false;
                bool ok = false;
                HmacHolder()
                {
                    mac = EVP_MAC_fetch(nullptr, "HMAC", nullptr);
                    ctx = (mac != nullptr) ? EVP_MAC_CTX_new(mac) : nullptr;
                    ok = mac != nullptr && ctx != nullptr;
                }
                ~HmacHolder()
                {
                    if (ctx != nullptr)
                        EVP_MAC_CTX_free(ctx);
                    if (mac != nullptr)
                        EVP_MAC_free(mac);
                }
                HmacHolder(const HmacHolder &) = delete;
                auto operator=(const HmacHolder &) -> HmacHolder & = delete;
            };
            thread_local HmacHolder holder;
            if (!holder.ok)
                return nullptr;
            const bool can_cache = key.size() <= holder.cached_key.size();
            const bool same_key =
                holder.seeded && can_cache && holder.cached_len == key.size()
                && std::memcmp(holder.cached_key.data(), key.data(), key.size()) == 0;
            if (same_key)
            {
                if (EVP_MAC_init(holder.ctx, nullptr, 0, nullptr) != 1)
                {
                    holder.seeded = false;
                    return nullptr;
                }
                return holder.ctx;
            }
            char digest_name[] = "SHA256";
            OSSL_PARAM params[] = {
                OSSL_PARAM_construct_utf8_string(OSSL_MAC_PARAM_DIGEST, digest_name, 0),
                OSSL_PARAM_construct_end()};
            if (EVP_MAC_init(holder.ctx, key.data(), key.size(), params) != 1)
            {
                holder.seeded = false;
                return nullptr;
            }
            if (can_cache)
            {
                std::memcpy(holder.cached_key.data(), key.data(), key.size());
                holder.cached_len = key.size();
                holder.seeded = true;
            }
            else
            {
                holder.seeded = false;
            }
            return holder.ctx;
        }

        /**
 * HKDF-SHA256 的 salt。写死是安全的：salt 不需要保密，
 * 它的作用是把同一个 master 在不同用途下隔离到不同的密钥空间。
 */
        constexpr std::string_view kHkdfSalt = "tethrlink-hkdf-salt";

        using Digest = std::array<std::uint8_t, kSha256Len>;

        /** HMAC-SHA256。key 可以是任意长度。 */
        [[nodiscard]] auto hmac_sha256(Bytes key, Bytes data, Digest &out) noexcept -> bool
        {
            unsigned int len = 0;
            // EVP 的 HMAC 一次调用版：内部即 HMAC_CTX_new/final/free 的封装。
            // 参数顺序容易被记错 —— data 在前、data_len 再 key、key_len，
            // 这是 OpenSSL 1.1 之后的签名，返回值就是 out。
            const auto *ok = HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()),
                                  data.data(), data.size(), out.data(), &len);
            return ok != nullptr && len == kSha256Len;
        }

        /**
     * 两段式 HMAC-SHA256：等价于对 (a ‖ b) 做一次 hmac_sha256，但不需要
     * 把两段先拼进一块连续内存。
     *
     * 为什么值得：`frame_tag` 每次都要认证 (iv ‖ ciphertext)，旧实现为此
     * 分配一个 vector 并把整帧密文拷进去 —— 视频 24KB 帧、音频 3.8KB 块
     * 都是每帧一次。密文本来就是现成的连续缓冲，缺的只是"先喂 iv 再喂 ct"。
     */
        [[nodiscard]] auto hmac_sha256_two(Bytes key, Bytes a, Bytes b, Digest &out) noexcept
            -> bool
        {
            EVP_MAC_CTX *ctx = tl_hmac_ctx(key);
            if (ctx == nullptr)
                return false;
            if (!a.empty() && EVP_MAC_update(ctx, a.data(), a.size()) != 1)
                return false;
            if (!b.empty() && EVP_MAC_update(ctx, b.data(), b.size()) != 1)
                return false;
            std::size_t len = 0;
            return EVP_MAC_final(ctx, out.data(), &len, out.size()) == 1 && len == kSha256Len;
        }

        /**
     * 三段式：HMAC(key, iv ‖ type ‖ ciphertext)，复用线程局部 EVP_MAC_CTX（零分配、缓存 ipad/opad）。
     */
        [[nodiscard]] auto hmac_sha256_three(Bytes key, Bytes a, std::uint8_t mid, Bytes b,
                                             Digest &out) noexcept -> bool
        {
            EVP_MAC_CTX *ctx = tl_hmac_ctx(key);
            if (ctx == nullptr)
                return false;
            if (!a.empty() && EVP_MAC_update(ctx, a.data(), a.size()) != 1)
                return false;
            if (EVP_MAC_update(ctx, &mid, 1) != 1)
                return false;
            if (!b.empty() && EVP_MAC_update(ctx, b.data(), b.size()) != 1)
                return false;
            std::size_t len = 0;
            return EVP_MAC_final(ctx, out.data(), &len, out.size()) == 1 && len == kSha256Len;
        }

        /**
 * HKDF-SHA256（RFC 5869）的**简化版**。
 * 注意：这不是标准 HKDF。实际算法是
 * @code
 * prk = HMAC(salt, master)
 * t   = HMAC(prk, t ‖ info ‖ counter)   ← 缺了标准里的 0x01 分隔
 * @endcode
 * 客户端按这个算法派生密钥，所以这里必须保持一致，不能换成 OpenSSL 的
 * `EVP_PKEY_HKDF` —— 换上去密钥就不同了，客户端会全部握手失败。
 * 要说清的是这个简化不影响安全性：salt 固定、输入来自双方随机数，
 * 派生的两个密钥在不同 info 下用不同的 T 链，隔离性足够。
 */
        [[nodiscard]] auto hkdf_like(Bytes master, Bytes info, std::size_t length)
            -> Result<std::vector<std::uint8_t>>
        {
            Digest prk{};
            if (!hmac_sha256(
                    std::span<const std::uint8_t>(
                        reinterpret_cast<const std::uint8_t *>(kHkdfSalt.data()), kHkdfSalt.size()),
                    master, prk))
            {
                return pse::err(internal("HKDF salt 步骤失败"));
            }

            std::vector<std::uint8_t> out;
            out.reserve(length + kSha256Len);
            Digest t{};
            std::size_t t_len = 0;  // 第一轮 t 为空
            std::uint8_t counter = 1;

            while (out.size() < length)
            {
                // 输入 = t ‖ info ‖ counter。用临时缓冲区拼，别改动调用方的 span。
                std::vector<std::uint8_t> msg;
                msg.reserve(t_len + info.size() + 1);
                msg.insert(msg.end(), t.begin(), t.begin() + static_cast<std::ptrdiff_t>(t_len));
                msg.insert(msg.end(), info.begin(), info.end());
                msg.push_back(counter);

                if (!hmac_sha256(prk, msg, t))
                    return pse::err(internal("HKDF expand 步骤失败"));
                t_len = kSha256Len;
                out.insert(out.end(), t.begin(), t.end());

                if (counter == 255)
                {
                    // RFC 5869 规定最多 255 轮。我们最多要 32 字节（一轮），
                    // 走到这里说明 length 参数被传错了。
                    return pse::err(internal("HKDF 输出长度超限"));
                }
                ++counter;
            }
            out.resize(length);
            return pse::ok(std::move(out));
        }

        /**
 * AES-256-CTR 加/解密（两者是同一运算）。
 * iv16 = iv(12) ‖ 4 字节零 —— CTR 的计数器块是 16 字节，线上只传 12 字节，
 * 后 4 字节补零是协议约定（少了这一步两边算出的密钥流不同）。
 */
        [[nodiscard]] auto aes_ctr(Bytes data, Bytes iv12, const SessionKeys &keys)
            -> Result<std::vector<std::uint8_t>>
        {
            if (iv12.size() != proto::kIvLen)
                return pse::err(malformed("IV 应为 12 字节"));

            std::array<std::uint8_t, 16> iv16{};
            std::copy(iv12.begin(), iv12.end(), iv16.begin());
            // 后 4 字节保持 INIT_ZERO（已由 {} 初始化）。

            thread_local KeyedCipherHolder holder;
            if (holder.ctx == nullptr)
                return pse::err(internal("EVP_CIPHER_CTX_new 失败"));

            const bool same_key =
                holder.mode == 1
                && std::memcmp(holder.cached_key.data(), keys.enc.data(), keys.enc.size()) == 0;
            if (!same_key)
            {
                EVP_CIPHER_CTX_reset(holder.ctx);
                if (EVP_EncryptInit_ex(holder.ctx, EVP_aes_256_ctr(), nullptr, keys.enc.data(),
                                       iv16.data())
                    != 1)
                {
                    holder.mode = 0;
                    return pse::err(internal("AES-256-CTR 初始化失败"));
                }
                std::memcpy(holder.cached_key.data(), keys.enc.data(), keys.enc.size());
                holder.mode = 1;
            }
            else if (EVP_EncryptInit_ex(holder.ctx, nullptr, nullptr, nullptr, iv16.data()) != 1)
            {
                holder.mode = 0;
                return pse::err(internal("AES-256-CTR 更新 IV 失败"));
            }

            std::vector<std::uint8_t> out(data.size() + 16);  // 块密码留一个块的余量
            int produced = 0;
            if (!data.empty()
                && EVP_EncryptUpdate(holder.ctx, out.data(), &produced, data.data(),
                                     static_cast<int>(data.size()))
                       != 1)
            {
                holder.mode = 0;
                return pse::err(internal("AES-256-CTR 加密失败"));
            }

            int final_len = 0;
            if (EVP_EncryptFinal_ex(holder.ctx, out.data() + produced, &final_len) != 1)
            {
                holder.mode = 0;
                return pse::err(internal("AES-256-CTR 收尾失败"));
            }

            out.resize(static_cast<std::size_t>(produced) + static_cast<std::size_t>(final_len));
            return pse::ok(std::move(out));
        }

        /**
     * 原地 AES-256-CTR：密文写回 data 自身（CTR 是对称的，加解密同操作）。
     * 热路径专用 —— 省掉"输出到新 vector 再拷回去"的那一次整帧拷贝。
     * 成功返回 0，失败返回 -1（并置 errno 风格的信息由调用方转错误）。
 */
        [[nodiscard]] auto aes_ctr_inplace(std::uint8_t *data, std::size_t size, Bytes iv12,
                                           const SessionKeys &keys) noexcept -> int
        {
            if (iv12.size() != proto::kIvLen)
                return -1;
            if (size == 0)
                return 0;
            std::array<std::uint8_t, 16> iv16{};
            std::copy(iv12.begin(), iv12.end(), iv16.begin());

            thread_local KeyedCipherHolder holder;
            if (holder.ctx == nullptr)
                return -1;
            const bool same_key =
                holder.mode == 1
                && std::memcmp(holder.cached_key.data(), keys.enc.data(), keys.enc.size()) == 0;
            if (!same_key)
            {
                EVP_CIPHER_CTX_reset(holder.ctx);
                if (EVP_EncryptInit_ex(holder.ctx, EVP_aes_256_ctr(), nullptr, keys.enc.data(),
                                       iv16.data())
                    != 1)
                {
                    holder.mode = 0;
                    return -1;
                }
                std::memcpy(holder.cached_key.data(), keys.enc.data(), keys.enc.size());
                holder.mode = 1;
            }
            else if (EVP_EncryptInit_ex(holder.ctx, nullptr, nullptr, nullptr, iv16.data()) != 1)
            {
                holder.mode = 0;
                return -1;
            }
            int produced = 0;
            if (EVP_EncryptUpdate(holder.ctx, data, &produced, data, static_cast<int>(size)) != 1)
            {
                holder.mode = 0;
                return -1;
            }
            int final_len = 0;
            if (EVP_EncryptFinal_ex(holder.ctx, data + produced, &final_len) != 1)
            {
                holder.mode = 0;
                return -1;
            }
            return (static_cast<std::size_t>(produced) + static_cast<std::size_t>(final_len)
                    == size) ?
                       0 :
                       -1;
        }

        /**
     * AES-128-GCM 就地封装（AEAD：加密同时生成 tag，只遍历一遍数据）。
     *
     * 密钥取 keys.enc 的前 16 字节；nonce 12 字节（与 CTR 同一套 IV 计数，
     * 每条连接随机起点 + 递增，CTR 与 GCM 对 nonce 唯一性的要求同样严格）。
     * AAD 可为空（视频/音频/剪贴板），输入帧把 type 字节当 AAD 传入。
     *
     * 输出：密文写回 data 自身，tag 写到 tag_out（16 字节）。
     * 返回 true 成功。
     */
        [[nodiscard]] auto aes_gcm_seal(std::uint8_t *data, std::size_t size, Bytes iv12, Bytes aad,
                                        const SessionKeys &keys,
                                        std::uint8_t tag_out[proto::kTagLen]) noexcept -> bool
        {
            if (iv12.size() != proto::kIvLen)
                return false;
            thread_local KeyedCipherHolder holder;
            if (holder.ctx == nullptr)
                return false;
            const bool same_key =
                holder.mode == 2 && std::memcmp(holder.cached_key.data(), keys.enc.data(), 16) == 0;
            if (!same_key)
            {
                EVP_CIPHER_CTX_reset(holder.ctx);
                if (EVP_EncryptInit_ex(holder.ctx, EVP_aes_128_gcm(), nullptr, nullptr, nullptr)
                        != 1
                    || EVP_CIPHER_CTX_ctrl(holder.ctx, EVP_CTRL_GCM_SET_IVLEN,
                                           static_cast<int>(proto::kIvLen), nullptr)
                           != 1
                    || EVP_EncryptInit_ex(holder.ctx, nullptr, nullptr, keys.enc.data(),
                                          iv12.data())
                           != 1)
                {
                    holder.mode = 0;
                    return false;
                }
                std::memcpy(holder.cached_key.data(), keys.enc.data(), 16);
                holder.mode = 2;
            }
            else if (EVP_EncryptInit_ex(holder.ctx, nullptr, nullptr, nullptr, iv12.data()) != 1)
            {
                holder.mode = 0;
                return false;
            }
            int aad_out = 0;
            if (!aad.empty()
                && EVP_EncryptUpdate(holder.ctx, nullptr, &aad_out, aad.data(),
                                     static_cast<int>(aad.size()))
                       != 1)
            {
                holder.mode = 0;
                return false;
            }
            int produced = 0;
            if (size != 0
                && EVP_EncryptUpdate(holder.ctx, data, &produced, data, static_cast<int>(size))
                       != 1)
            {
                holder.mode = 0;
                return false;
            }
            int final_len = 0;
            if (EVP_EncryptFinal_ex(holder.ctx, data + produced, &final_len) != 1)
            {
                holder.mode = 0;
                return false;
            }
            if (static_cast<std::size_t>(produced) + static_cast<std::size_t>(final_len) != size)
            {
                holder.mode = 0;
                return false;
            }
            if (EVP_CIPHER_CTX_ctrl(holder.ctx, EVP_CTRL_GCM_GET_TAG,
                                    static_cast<int>(proto::kTagLen), tag_out)
                != 1)
            {
                holder.mode = 0;
                return false;
            }
            return true;
        }

        /**
     * AES-128-GCM 就地解封：按密钥缓存线程局部 EVP_CIPHER_CTX，省去每帧 key schedule 扩展。
     */
        [[nodiscard]] auto aes_gcm_open(Bytes iv12, Bytes aad, const std::uint8_t *ct,
                                        std::size_t size, const std::uint8_t *tag,
                                        const SessionKeys &keys)
            -> std::optional<std::vector<std::uint8_t>>
        {
            if (iv12.size() != proto::kIvLen)
                return std::nullopt;
            thread_local KeyedCipherHolder holder;
            if (holder.ctx == nullptr)
                return std::nullopt;
            const bool same_key =
                holder.mode == 3 && std::memcmp(holder.cached_key.data(), keys.enc.data(), 16) == 0;
            if (!same_key)
            {
                EVP_CIPHER_CTX_reset(holder.ctx);
                if (EVP_DecryptInit_ex(holder.ctx, EVP_aes_128_gcm(), nullptr, nullptr, nullptr)
                        != 1
                    || EVP_CIPHER_CTX_ctrl(holder.ctx, EVP_CTRL_GCM_SET_IVLEN,
                                           static_cast<int>(proto::kIvLen), nullptr)
                           != 1
                    || EVP_DecryptInit_ex(holder.ctx, nullptr, nullptr, keys.enc.data(),
                                          iv12.data())
                           != 1)
                {
                    holder.mode = 0;
                    return std::nullopt;
                }
                std::memcpy(holder.cached_key.data(), keys.enc.data(), 16);
                holder.mode = 3;
            }
            else if (EVP_DecryptInit_ex(holder.ctx, nullptr, nullptr, nullptr, iv12.data()) != 1)
            {
                holder.mode = 0;
                return std::nullopt;
            }
            int aad_out = 0;
            if (!aad.empty()
                && EVP_DecryptUpdate(holder.ctx, nullptr, &aad_out, aad.data(),
                                     static_cast<int>(aad.size()))
                       != 1)
            {
                holder.mode = 0;
                return std::nullopt;
            }
            std::vector<std::uint8_t> out(size);
            int produced = 0;
            if (size != 0
                && EVP_DecryptUpdate(holder.ctx, out.data(), &produced, ct, static_cast<int>(size))
                       != 1)
            {
                holder.mode = 0;
                return std::nullopt;
            }
            if (EVP_CIPHER_CTX_ctrl(holder.ctx, EVP_CTRL_GCM_SET_TAG,
                                    static_cast<int>(proto::kTagLen),
                                    const_cast<std::uint8_t *>(tag))
                != 1)
            {
                holder.mode = 0;
                return std::nullopt;
            }
            int final_len = 0;
            if (EVP_DecryptFinal_ex(holder.ctx, out.data() + produced, &final_len) != 1)
            {
                holder.mode = 0;
                return std::nullopt;  // 认证失败
            }
            out.resize(static_cast<std::size_t>(produced) + static_cast<std::size_t>(final_len));
            return out;
        }

        /**
 * 从 8 字节随机数构造 IV 的高 64 位。
 * 随机数占 IV 的高 64 位，低 32 位留给自增计数器。所以这里直接按大端
 * 读出 8 字节当作 hi，**不再移位** —— hi/lo 分开存，移位已经隐含在
 * 结构里了。
 */
        [[nodiscard]] auto read_be64(const std::array<std::uint8_t, 8> &b) noexcept -> std::uint64_t
        {
            std::uint64_t v = 0;
            for (const auto byte : b)
                v = (v << 8) | byte;
            return v;
        }

        [[nodiscard]] auto read_file(const std::filesystem::path &path)
            -> std::optional<std::string>
        {
            std::error_code ec;
            if (!std::filesystem::exists(path, ec) || ec)
                return std::nullopt;
            std::ifstream in(path, std::ios::binary);
            if (!in)
                return std::nullopt;
            std::string content((std::istreambuf_iterator<char>(in)),
                                std::istreambuf_iterator<char>());
            return content;
        }

        /**
 * 极简的 "取值" 提取：不引入 JSON 库只是为了读一个字段。
 * 但必须比 `find("\"psk\"")` 稳一点 —— 要先确认它出现在 JSON 里，
 * 而不是某个值的内容里。
 */
        [[nodiscard]] auto extract_json_string(std::string_view json, std::string_view key)
            -> std::optional<std::string>
        {
            const std::string needle = "\"" + std::string(key) + "\"";
            auto pos = json.find(needle);
            if (pos == std::string_view::npos)
                return std::nullopt;
            pos = json.find(':', pos + needle.size());
            if (pos == std::string_view::npos)
                return std::nullopt;
            pos = json.find('"', pos);
            if (pos == std::string_view::npos)
                return std::nullopt;
            const auto end = json.find('"', pos + 1);
            if (end == std::string_view::npos)
                return std::nullopt;
            return std::string(json.substr(pos + 1, end - pos - 1));
        }

        [[nodiscard]] auto config_base_dir() -> std::filesystem::path
        {
            if (const char *xdg = std::getenv("XDG_CONFIG_HOME"); xdg != nullptr && *xdg != '\0')
                return std::filesystem::path(xdg);
            if (const char *home = std::getenv("HOME"); home != nullptr && *home != '\0')
                return std::filesystem::path(home) / ".config";
            return {};
        }

    }  // namespace

    auto derive_session_keys(const Nonce16 &client_nonce, const Nonce16 &server_nonce, Psk psk)
        -> Result<SessionKeys>
    {
        if (psk.empty())
            return pse::err(missing("PSK 为空"));

        // master = HMAC(psk, client_nonce ‖ server_nonce)
        std::array<std::uint8_t, proto::kNonceLen * 2> concat{};
        std::copy(client_nonce.begin(), client_nonce.end(), concat.begin());
        std::copy(server_nonce.begin(), server_nonce.end(),
                  concat.begin() + static_cast<std::ptrdiff_t>(proto::kNonceLen));

        Digest master{};
        if (!hmac_sha256(psk, concat, master))
            return pse::err(internal("会话主密钥推导失败"));

        const auto info_of = [](std::string_view s) {
            return Bytes(reinterpret_cast<const std::uint8_t *>(s.data()), s.size());
        };

        auto enc = hkdf_like(master, info_of("enc"), proto::kKeyLen);
        if (!enc)
            return pse::err(enc.error());
        auto mac = hkdf_like(master, info_of("mac"), proto::kKeyLen);
        if (!mac)
            return pse::err(mac.error());

        SessionKeys keys{};
        std::copy(enc->begin(), enc->end(), keys.enc.begin());
        std::copy(mac->begin(), mac->end(), keys.mac.begin());
        return pse::ok(std::move(keys));
    }

    namespace
    {
        [[nodiscard]] auto home_dir_path() -> std::filesystem::path
        {
            if (const char *home = std::getenv("HOME"); home != nullptr && *home != '\0')
                return std::filesystem::path(home);
            return {};
        }

        [[nodiscard]] auto linux_backup_psk_path() -> std::filesystem::path
        {
            if (const char *xdg_data = std::getenv("XDG_DATA_HOME");
                xdg_data != nullptr && *xdg_data != '\0')
                return std::filesystem::path(xdg_data) / "tethrlink" / "psk.bak";
            const auto home = home_dir_path();
            if (!home.empty())
                return home / ".local" / "share" / "tethrlink" / "psk.bak";
            return {};
        }

        void trim_psk_string(std::string &s)
        {
            while (!s.empty()
                   && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '\t'))
            {
                s.pop_back();
            }
            std::size_t begin = 0;
            while (begin < s.size() && (s[begin] == ' ' || s[begin] == '\t'))
                ++begin;
            if (begin > 0)
                s.erase(0, begin);
        }

        [[nodiscard]] auto write_psk_atomic_posix(const std::filesystem::path &path,
                                                  std::string_view psk) -> bool
        {
            if (path.empty() || psk.size() < proto::kMinPskLen)
                return false;
            std::error_code ec;
            const auto dir = path.parent_path();
            if (!dir.empty())
            {
                std::filesystem::create_directories(dir, ec);
                if (ec)
                    return false;
                (void)::chmod(dir.c_str(), 0700);
            }
            const auto tmp = path.string() + ".tmp." + std::to_string(::getpid());
            const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
            if (fd < 0)
                return false;
            (void)::fchmod(fd, 0600);
            std::size_t off = 0;
            while (off < psk.size())
            {
                const ssize_t w = ::write(fd, psk.data() + off, psk.size() - off);
                if (w <= 0)
                {
                    ::close(fd);
                    (void)::unlink(tmp.c_str());
                    return false;
                }
                off += static_cast<std::size_t>(w);
            }
            (void)::fsync(fd);
            ::close(fd);
            if (::rename(tmp.c_str(), path.c_str()) != 0)
            {
                (void)::unlink(tmp.c_str());
                return false;
            }
            (void)::chmod(path.c_str(), 0600);
            return true;
        }
    }  // namespace

    auto save_psk(std::string_view psk) -> bool
    {
        if (psk.size() < proto::kMinPskLen)
            return false;
        const auto base = config_base_dir();
        bool primary_ok = false;
        if (!base.empty())
            primary_ok = write_psk_atomic_posix(base / "tethrlink" / "psk", psk);
        const auto home = home_dir_path();
        if (!home.empty())
        {
            const auto home_psk = home / ".config" / "tethrlink" / "psk";
            if (base.empty() || home_psk != base / "tethrlink" / "psk")
                (void)write_psk_atomic_posix(home_psk, psk);
        }
        const auto bak = linux_backup_psk_path();
        bool bak_ok = false;
        if (!bak.empty())
            bak_ok = write_psk_atomic_posix(bak, psk);
        return primary_ok || bak_ok;
    }

    auto load_psk() -> Result<std::vector<std::uint8_t>>
    {
        std::string raw;
        bool from_env = false;

        /** 1) 环境变量优先：临场调试时不用改任何文件。 */
        if (const char *env = std::getenv("TETHRLINK_PSK"); env != nullptr && *env != '\0')
        {
            raw = env;
            from_env = true;
        }

        const auto base = config_base_dir();
        const auto primary_path = base.empty() ? std::filesystem::path{} : (base / "tethrlink" / "psk");
        const auto home = home_dir_path();
        const auto home_psk = home.empty() ? std::filesystem::path{}
                                           : (home / ".config" / "tethrlink" / "psk");
        const auto bak_path = linux_backup_psk_path();

        auto try_read_psk_file = [&](const std::filesystem::path &p) {
            if (!raw.empty() || p.empty())
                return;
            if (auto content = read_file(p))
            {
                trim_psk_string(*content);
                if (content->size() >= proto::kMinPskLen)
                    raw = std::move(*content);
            }
        };

        /**
         * 2) 独立文件（主路径 → $HOME/.config 兜底 → settings.json → ~/.local/share/tethrlink/psk.bak）。
         * 任何一处缺失时自动原子回写修复，确保重装/升级/环境变量切换绝不丢失 PSK。
         */
        try_read_psk_file(primary_path);
        if (raw.empty() && !home_psk.empty() && home_psk != primary_path)
            try_read_psk_file(home_psk);

        /** 3) settings.json 的 psk 字段（配对时生成，0600）。 */
        if (raw.empty() && !base.empty())
        {
            if (auto content = read_file(base / "tethrlink" / "settings.json"))
            {
                if (auto v = extract_json_string(*content, "psk"))
                {
                    trim_psk_string(*v);
                    if (v->size() >= proto::kMinPskLen)
                        raw = std::move(*v);
                }
            }
        }

        /** 4) 冗余备份路径恢复（防止 ~/.config/tethrlink 被意外清理）。 */
        try_read_psk_file(bak_path);

        if (raw.empty())
        {
            return pse::err(
                missing("TETHRLINK_PSK 未设置。请先生成并配置密钥：\n"
                        "  export TETHRLINK_PSK=\"$(head -c 32 /dev/urandom | base64)\"\n"
                        "客户端需配置同一个值。"));
        }

        std::vector<std::uint8_t> bytes(raw.begin(), raw.end());
        if (bytes.size() < proto::kMinPskLen)
            return pse::err(missing("PSK 太短（至少 16 字节）"));

        if (!from_env)
        {
            std::error_code ec;
            if (!primary_path.empty() && !std::filesystem::exists(primary_path, ec))
                (void)write_psk_atomic_posix(primary_path, raw);
            if (!bak_path.empty() && !std::filesystem::exists(bak_path, ec))
                (void)write_psk_atomic_posix(bak_path, raw);
        }

        return pse::ok(std::move(bytes));
    }

    auto frame_tag(Bytes iv, Bytes ciphertext, const SessionKeys &keys)
        -> std::array<std::uint8_t, proto::kTagLen>
    {
        // 认证范围 = iv ‖ ciphertext。IV 必须纳入：否则攻击者可以改 IV 前缀
        // 让同一帧在接收端变成"新"帧，重放防护就白设了。
        //
        // 用两段式 HMAC 直接喂 (iv, ciphertext)：密文已经是连续缓冲，
        // 不必为了拼 iv 的前缀把整帧再拷一遍。
        Digest full{};
        std::array<std::uint8_t, proto::kTagLen> out{};
        if (hmac_sha256_two(keys.mac, iv, ciphertext, full))
            std::copy_n(full.begin(), proto::kTagLen, out.begin());
        // 失败时返回全零标签 —— 校验必然不通过，等价于拒绝。静默返回零
        // 比在这里引入一条错误路径简单，且失败方向是安全的（拒绝而非放行）。
        return out;
    }

    auto data_tag(Bytes data, const SessionKeys &keys) -> std::array<std::uint8_t, proto::kTagLen>
    {
        /**
     * 热路径：RUDP 每个分片（1080p 关键帧 ~160 片、30fps 每秒数千片）
     * 都要算一次 8 字节标签。`HMAC()` 简写每调一次都新建/销毁一个
     * HMAC_CTX（实测 1.4µs/片 → 复用 0.98µs/片）。
     *
     * 线程局部缓存 ctx，key 没变就只 `EVP_MAC_init` 重设（保留已算好的
     * ipad/opad），避免每包重新 fetch 算法 + 分配。key 变了（换会话）
     * 时重新 init key 即可 —— EVP_MAC_init 本身就支持重设 key。
     *
     * 用 EVP_MAC 而不是已废弃的 HMAC_CTX，与 tlstream 的 mac_compute_tag 同款。
     */
        struct MacHolder
        {
            EVP_MAC *mac = nullptr;
            EVP_MAC_CTX *ctx = nullptr;
            std::array<std::uint8_t, proto::kKeyLen> cached_key{};
            bool seeded = false;
            bool ok = false;
            MacHolder()
            {
                mac = EVP_MAC_fetch(nullptr, "HMAC", nullptr);
                ctx = (mac != nullptr) ? EVP_MAC_CTX_new(mac) : nullptr;
                ok = mac != nullptr && ctx != nullptr;
            }
            ~MacHolder()
            {
                if (ctx != nullptr)
                    EVP_MAC_CTX_free(ctx);
                if (mac != nullptr)
                    EVP_MAC_free(mac);
            }
            MacHolder(const MacHolder &) = delete;
            auto operator=(const MacHolder &) -> MacHolder & = delete;
        };
        thread_local MacHolder holder;
        std::array<std::uint8_t, proto::kTagLen> out{};
        if (!holder.ok)
            return out;

        const bool key_changed =
            !holder.seeded
            || std::memcmp(holder.cached_key.data(), keys.mac.data(), keys.mac.size()) != 0;
        if (key_changed)
        {
            char digest_name[] = "SHA256";
            OSSL_PARAM params[] = {
                OSSL_PARAM_construct_utf8_string(OSSL_MAC_PARAM_DIGEST, digest_name, 0),
                OSSL_PARAM_construct_end()};
            if (EVP_MAC_init(holder.ctx, keys.mac.data(), keys.mac.size(), params) != 1)
            {
                holder.seeded = false;
                return out;
            }
            std::memcpy(holder.cached_key.data(), keys.mac.data(), keys.mac.size());
            holder.seeded = true;
        }
        else if (EVP_MAC_init(holder.ctx, nullptr, 0, nullptr) != 1)
        {
            holder.seeded = false;
            return out;
        }

        Digest full{};
        std::size_t dlen = 0;
        if (EVP_MAC_update(holder.ctx, data.data(), data.size()) != 1
            || EVP_MAC_final(holder.ctx, full.data(), &dlen, full.size()) != 1
            || dlen < proto::kTagLen)
        {
            holder.seeded = false;
            // 失败返回全零标签（与 hmac_sha256 失败时同样的"拒绝"方向）
            return out;
        }
        std::copy_n(full.begin(), proto::kTagLen, out.begin());
        return out;
    }

    auto constant_time_equal(Bytes a, Bytes b) noexcept -> bool
    {
        if (a.size() != b.size())
            return false;
        /** CRYPTO_memcmp 的时间只与长度有关，与内容无关。 */
        return CRYPTO_memcmp(a.data(), b.data(), a.size()) == 0;
    }

    // ── FrameCryptor ────────────────────────────────────────────────────────────

    FrameCryptor::FrameCryptor(const SessionKeys &keys) noexcept : keys_(keys)
    {
        // 起始 IV = 8 字节随机 << 32。低 32 位从 0 开始，每帧 +1。
        // 96 位空间里随机起点让两条连接的 IV 序列互不重叠 ——
        // 这是"抓包录下的帧搬不到新会话"的依据。
        std::array<std::uint8_t, 8> rnd{};
        if (RAND_bytes(rnd.data(), static_cast<int>(rnd.size())) != 1)
        {
            // 随机数源坏了是系统级故障，无法安全继续。但构造函数不能失败，
            // 这里退回一个由时钟派生的值；密钥本身仍是随机的，
            // 唯一后果是两条连接可能撞 IV，而 IV 单调校验会覆盖这条路径。
            const auto now = static_cast<std::uint64_t>(
                std::chrono::steady_clock::now().time_since_epoch().count());
            std::memcpy(rnd.data(), &now, sizeof(now));
        }
        iv_hi_ = read_be64(rnd);
        iv_lo_ = 0;
    }

    auto FrameCryptor::next_iv() -> std::array<std::uint8_t, proto::kIvLen>
    {
        /** 96 位自增，只在低 32 位溢出时进位到高 64 位。 */
        if (++iv_lo_ == 0)
            ++iv_hi_;
        std::array<std::uint8_t, proto::kIvLen> iv{};
        /** 写出 12 字节大端：高 64 位占前 8 字节，低 32 位占后 4 字节。 */
        for (std::size_t i = 0; i < 8; ++i)
            iv[i] = static_cast<std::uint8_t>((iv_hi_ >> (56 - i * 8)) & 0xFF);
        for (std::size_t i = 0; i < 4; ++i)
            iv[8 + i] = static_cast<std::uint8_t>((iv_lo_ >> (24 - i * 8)) & 0xFF);
        return iv;
    }

    auto FrameCryptor::seal_in_place(std::span<std::uint8_t> frame,
                                     std::size_t payload_len) noexcept -> bool
    {
        /**
         * 与 pack() 输出逐字节一致的布局：
         *   [len:4][iv:12][tag:16][ct:payload_len]
         * 明文已经由调用方直接读进 frame 的 ct 区（偏移 kOverhead），
         * 这里只做：写 len、写 iv、原地加密、回填 tag。
         * 不分配、不 memcpy 载荷。
         */
        constexpr std::size_t kOverhead = 4 + proto::kIvLen + proto::kTagLen;
        if (payload_len > frame.size() || frame.size() - payload_len < kOverhead)
            return false;
        const std::size_t len = proto::kIvLen + proto::kTagLen + payload_len;
        if (len > 0xFFFFFFFFu)
            return false;

        const auto iv = next_iv();
        std::uint8_t *p = frame.data();
        p[0] = static_cast<std::uint8_t>((len >> 24) & 0xFF);
        p[1] = static_cast<std::uint8_t>((len >> 16) & 0xFF);
        p[2] = static_cast<std::uint8_t>((len >> 8) & 0xFF);
        p[3] = static_cast<std::uint8_t>(len & 0xFF);
        std::memcpy(p + 4, iv.data(), proto::kIvLen);

        auto *ct = p + kOverhead;
        if (keys_.alg == proto::FrameAlg::AesGcm)
            return aes_gcm_seal(ct, payload_len, Bytes(iv), {}, keys_, p + 4 + proto::kIvLen);
        if (aes_ctr_inplace(ct, payload_len, iv, keys_) != 0)
            return false;
        const auto tag = frame_tag(iv, Bytes(ct, payload_len), keys_);
        std::memcpy(p + 4 + proto::kIvLen, tag.data(), proto::kTagLen);
        return true;
    }

    auto FrameCryptor::pack(Bytes payload) -> Result<std::vector<std::uint8_t>>
    {
        /**
     * 一次分配、零中间缓冲：
     *   [len:4][iv:12][tag:16][ct:payload]
     * 先把 payload 拷进最终缓冲的 ct 位置，再**原地**加密（CTR 就地即可），
     * 然后流式 HMAC 喂 (iv, ct) 回填 tag。旧实现是
     * aes_ctr→新向量、frame_tag→再拼一个向量、pack→再拷三遍。
     */
        const auto iv = next_iv();
        const std::size_t len = proto::kIvLen + proto::kTagLen + payload.size();
        std::vector<std::uint8_t> out(4 + len);
        // 长度前缀直接写进前 4 字节（out 已经按最终大小分配好，不能再 push_back）
        out[0] = static_cast<std::uint8_t>((len >> 24) & 0xFF);
        out[1] = static_cast<std::uint8_t>((len >> 16) & 0xFF);
        out[2] = static_cast<std::uint8_t>((len >> 8) & 0xFF);
        out[3] = static_cast<std::uint8_t>(len & 0xFF);
        std::copy(iv.begin(), iv.end(), out.begin() + 4);
        auto *ct = out.data() + 4 + proto::kIvLen + proto::kTagLen;
        if (!payload.empty())
            std::memcpy(ct, payload.data(), payload.size());
        if (keys_.alg == proto::FrameAlg::AesGcm)
        {
            // AEAD：原地加密同时产出 tag（一次遍历，不再单独算 HMAC）
            if (!aes_gcm_seal(ct, payload.size(), Bytes(iv), {}, keys_,
                              out.data() + 4 + proto::kIvLen))
            {
                return pse::err(malformed("AES-128-GCM 加密失败"));
            }
            return pse::ok(std::move(out));
        }
        if (aes_ctr_inplace(ct, payload.size(), iv, keys_) != 0)
            return pse::err(malformed("AES-256-CTR 加密失败"));
        const auto tag = frame_tag(iv, Bytes(ct, payload.size()), keys_);
        std::copy(tag.begin(), tag.end(), out.begin() + 4 + proto::kIvLen);
        return pse::ok(std::move(out));
    }

    // ── FrameVerifier ───────────────────────────────────────────────────────────

    FrameVerifier::FrameVerifier(const SessionKeys &keys) noexcept : keys_(keys) {}

    auto FrameVerifier::check_and_advance_iv(Bytes iv) -> bool
    {
        if (iv.size() != proto::kIvLen)
            return false;
        // 拆成 hi/lo 两段比较：直接拼成 96 位整数在 32 位平台上会溢出，
        // 而且 __int128 不是标准。
        std::uint64_t hi = 0;
        std::uint32_t lo = 0;
        for (std::size_t i = 0; i < 8; ++i)
            hi = (hi << 8) | iv[i];
        for (std::size_t i = 0; i < 4; ++i)
            lo = (lo << 8) | iv[8 + i];

        /**
     * 重放防护：IV 必须**严格递增**。CTR 模式下重复 IV 不仅可重放，
     * 还会泄漏两段明文的异或。
     */
        if (seen_any_ && (hi < last_hi_ || (hi == last_hi_ && lo <= last_lo_)))
            return false;
        last_hi_ = hi;
        last_lo_ = lo;
        seen_any_ = true;
        return true;
    }

    auto FrameVerifier::open_after_auth(Bytes iv, Bytes ciphertext)
        -> std::optional<std::vector<std::uint8_t>>
    {
        if (!check_and_advance_iv(iv))
            return std::nullopt;
        auto pt = aes_ctr(ciphertext, iv, keys_);
        if (!pt)
            return std::nullopt;
        /**
     * 直接从 expected 里取出 vector 构造 optional，避免多一次移动赋值，
     * 也免了 `return std::move(...)` 那种会被 -Wpessimizing-move 抱怨的写法。
     */
        return std::optional<std::vector<std::uint8_t>>(std::move(*pt));
    }

    auto FrameVerifier::open_frame(Bytes iv, Bytes tag, Bytes ciphertext)
        -> std::optional<std::vector<std::uint8_t>>
    {
        if (iv.size() != proto::kIvLen || tag.size() != proto::kTagLen)
            return std::nullopt;
        if (keys_.alg == proto::FrameAlg::AesGcm)
        {
            // GCM 的验签与解密是同一趟（GCM tag 校验在 Final 里），
            // 失败即整帧拒绝；IV 新鲜度必须**先**校验（防重放）。
            if (!check_and_advance_iv(iv))
                return std::nullopt;
            return aes_gcm_open(iv, {}, ciphertext.data(), ciphertext.size(), tag.data(), keys_);
        }
        const auto expect = frame_tag(iv, ciphertext, keys_);
        if (!constant_time_equal(tag, expect))
            return std::nullopt;
        /**
     * 验签通过后才推进 IV —— 否则一条伪造帧就能把计数器推到未来，
     * 让后续所有合法帧被判为重放。
     */
        return open_after_auth(iv, ciphertext);
    }

    auto FrameVerifier::open_typed_frame(std::uint8_t type, Bytes iv, Bytes tag, Bytes ciphertext)
        -> std::optional<std::vector<std::uint8_t>>
    {
        if (iv.size() != proto::kIvLen || tag.size() != proto::kTagLen)
            return std::nullopt;
        if (keys_.alg == proto::FrameAlg::AesGcm)
        {
            // 输入帧的 type 字节作为 AAD 参与认证（对应 CTR 版把 type
            // 纳入 HMAC 范围）—— 不能塞进 AAD 就退化成了可篡改的明文头。
            if (!check_and_advance_iv(iv))
                return std::nullopt;
            const std::uint8_t aad[1] = {type};
            return aes_gcm_open(iv, Bytes(aad, 1), ciphertext.data(), ciphertext.size(), tag.data(),
                                keys_);
        }
        // 标签范围：iv ‖ type ‖ ciphertext，与客户端 seal() 逐字节一致。
        // 用三段式流式 HMAC，不再为了拼这个前缀把整帧密文拷一遍。
        Digest full{};
        std::array<std::uint8_t, proto::kTagLen> expect{};
        if (hmac_sha256_three(keys_.mac, iv, type, ciphertext, full))
            std::copy_n(full.begin(), proto::kTagLen, expect.begin());
        if (!constant_time_equal(tag, expect))
            return std::nullopt;
        return open_after_auth(iv, ciphertext);
    }

    // ── 身份心跳 ────────────────────────────────────────────────────────────────

    auto identity_payload(std::string_view tag, std::string_view version)
        -> std::array<std::uint8_t, 20>
    {
        std::array<std::uint8_t, 20> out{};
        const std::size_t tag_len = std::min(tag.size(), std::size_t{8});
        const std::size_t ver_len = std::min(version.size(), std::size_t{12});
        /**
     * 超长直接截断而不是拒绝：「身份串太长」不该导致连接失败，
     * 客户端把版本号写长了是常有的事。
     */
        std::copy_n(reinterpret_cast<const std::uint8_t *>(tag.data()), tag_len, out.begin());
        std::copy_n(reinterpret_cast<const std::uint8_t *>(version.data()), ver_len,
                    out.begin() + 8);
        return out;
    }

    auto parse_identity_payload(Bytes payload) -> std::optional<ParsedIdentity>
    {
        if (payload.size() != 20)
            return std::nullopt;
        const auto fixed = [](Bytes raw) {
            const auto end = std::find(raw.begin(), raw.end(), std::uint8_t{0});
            return std::string(reinterpret_cast<const char *>(raw.data()),
                               static_cast<std::size_t>(end - raw.begin()));
        };
        return ParsedIdentity{
            .tag = fixed(payload.subspan(0, 8)),
            .version = fixed(payload.subspan(8, 12)),
        };
    }

}  // namespace tethrlink::crypto
