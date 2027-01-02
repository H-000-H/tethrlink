#ifdef _WIN32

#include "core/frame_auth.hh"

// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <bcrypt.h>
#include <sddl.h>
// clang-format on

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

#ifndef NT_SUCCESS
#define NT_SUCCESS(Status) (static_cast<NTSTATUS>(Status) >= 0)
#endif

namespace tethrlink::crypto
{
    namespace
    {
        constexpr std::size_t kSha256Len = 32;
        constexpr std::string_view kHkdfSalt = "tethrlink-hkdf-salt";
        using Digest = std::array<std::uint8_t, kSha256Len>;

        struct AlgHandle
        {
            BCRYPT_ALG_HANDLE h = nullptr;
            AlgHandle(LPCWSTR alg_id, ULONG flags, const wchar_t *chain_mode = nullptr,
                      ULONG chain_bytes = 0) noexcept
            {
                if (NT_SUCCESS(BCryptOpenAlgorithmProvider(&h, alg_id, nullptr, flags))
                    && chain_mode != nullptr)
                {
                    (void)BCryptSetProperty(
                        h, BCRYPT_CHAINING_MODE,
                        reinterpret_cast<PUCHAR>(const_cast<wchar_t *>(chain_mode)), chain_bytes,
                        0);
                }
            }
            ~AlgHandle()
            {
                if (h != nullptr)
                    (void)BCryptCloseAlgorithmProvider(h, 0);
            }
            AlgHandle(const AlgHandle &) = delete;
            auto operator=(const AlgHandle &) -> AlgHandle & = delete;
        };

        struct HashHandle
        {
            BCRYPT_HASH_HANDLE h = nullptr;
            ~HashHandle()
            {
                if (h != nullptr)
                    (void)BCryptDestroyHash(h);
            }
            HashHandle() = default;
            HashHandle(const HashHandle &) = delete;
            auto operator=(const HashHandle &) -> HashHandle & = delete;
        };

        [[nodiscard]] auto hmac_alg() noexcept -> BCRYPT_ALG_HANDLE
        {
            static AlgHandle holder(BCRYPT_SHA256_ALGORITHM, BCRYPT_ALG_HANDLE_HMAC_FLAG);
            return holder.h;
        }

        [[nodiscard]] auto aes_ecb_alg() noexcept -> BCRYPT_ALG_HANDLE
        {
            static AlgHandle holder(BCRYPT_AES_ALGORITHM, 0, BCRYPT_CHAIN_MODE_ECB,
                                    static_cast<ULONG>(sizeof(BCRYPT_CHAIN_MODE_ECB)));
            return holder.h;
        }

        [[nodiscard]] auto aes_gcm_alg() noexcept -> BCRYPT_ALG_HANDLE
        {
            static AlgHandle holder(BCRYPT_AES_ALGORITHM, 0, BCRYPT_CHAIN_MODE_GCM,
                                    static_cast<ULONG>(sizeof(BCRYPT_CHAIN_MODE_GCM)));
            return holder.h;
        }

        [[nodiscard]] auto hmac_sha256_parts(Bytes key, std::span<const Bytes> parts,
                                             Digest &out) noexcept -> bool
        {
            BCRYPT_ALG_HANDLE alg = hmac_alg();
            if (alg == nullptr)
                return false;
            HashHandle hh;
            if (!NT_SUCCESS(BCryptCreateHash(
                    alg, &hh.h, nullptr, 0,
                    const_cast<PUCHAR>(reinterpret_cast<const UCHAR *>(key.data())),
                    static_cast<ULONG>(key.size()), 0)))
            {
                return false;
            }
            for (const auto part : parts)
            {
                if (!part.empty()
                    && !NT_SUCCESS(BCryptHashData(
                        hh.h, const_cast<PUCHAR>(reinterpret_cast<const UCHAR *>(part.data())),
                        static_cast<ULONG>(part.size()), 0)))
                {
                    return false;
                }
            }
            return NT_SUCCESS(
                BCryptFinishHash(hh.h, out.data(), static_cast<ULONG>(out.size()), 0));
        }

        [[nodiscard]] auto hmac_sha256(Bytes key, Bytes data, Digest &out) noexcept -> bool
        {
            const std::array<Bytes, 1> parts{data};
            return hmac_sha256_parts(key, parts, out);
        }

        [[nodiscard]] auto hkdf_like(Bytes master, Bytes info, std::size_t length)
            -> Result<std::vector<std::uint8_t>>
        {
            Digest prk{};
            const Bytes salt(reinterpret_cast<const std::uint8_t *>(kHkdfSalt.data()),
                             kHkdfSalt.size());
            if (!hmac_sha256(salt, master, prk))
                return pse::err(internal("HKDF salt 步骤失败"));

            std::vector<std::uint8_t> out;
            out.reserve(length + kSha256Len);
            Digest t{};
            std::size_t t_len = 0;
            std::uint8_t counter = 1;

            while (out.size() < length)
            {
                const std::array<Bytes, 3> parts{
                    Bytes(t.data(), t_len),
                    info,
                    Bytes(&counter, 1),
                };
                if (!hmac_sha256_parts(prk, parts, t))
                    return pse::err(internal("HKDF expand 步骤失败"));
                t_len = kSha256Len;
                out.insert(out.end(), t.begin(), t.end());
                if (counter == 255)
                    return pse::err(internal("HKDF 输出长度超限"));
                ++counter;
            }
            out.resize(length);
            return pse::ok(std::move(out));
        }

        void increment_be128(std::array<std::uint8_t, 16> &ctr) noexcept
        {
            for (int i = 15; i >= 0; --i)
                if (++ctr[static_cast<std::size_t>(i)] != 0)
                    break;
        }

        /** 线程局部 AES-256 ECB 密钥缓存（用于批量生成 AES-256-CTR 密钥流）。 */
        struct CachedAesKey
        {
            BCRYPT_KEY_HANDLE h = nullptr;
            std::array<std::uint8_t, 32> key{};
            std::size_t key_len = 0;
            bool gcm = false;

            ~CachedAesKey()
            {
                if (h != nullptr)
                    (void)BCryptDestroyKey(h);
            }

            [[nodiscard]] auto get(BCRYPT_ALG_HANDLE alg, const std::uint8_t *k, std::size_t klen,
                                   bool is_gcm) noexcept -> BCRYPT_KEY_HANDLE
            {
                if (alg == nullptr || klen > key.size())
                    return nullptr;
                if (h != nullptr && key_len == klen && gcm == is_gcm
                    && std::memcmp(key.data(), k, klen) == 0)
                {
                    return h;
                }
                if (h != nullptr)
                {
                    (void)BCryptDestroyKey(h);
                    h = nullptr;
                }
                if (!NT_SUCCESS(BCryptGenerateSymmetricKey(
                        alg, &h, nullptr, 0, const_cast<PUCHAR>(reinterpret_cast<const UCHAR *>(k)),
                        static_cast<ULONG>(klen), 0)))
                {
                    h = nullptr;
                    return nullptr;
                }
                std::memcpy(key.data(), k, klen);
                key_len = klen;
                gcm = is_gcm;
                return h;
            }
        };

        /** 原地 AES-256-CTR（iv16 = iv12 || 00 00 00 00，与 OpenSSL EVP_aes_256_ctr 逐字节一致）。 */
        [[nodiscard]] auto aes_ctr_inplace(std::uint8_t *data, std::size_t size, Bytes iv12,
                                           const SessionKeys &keys) noexcept -> bool
        {
            if (iv12.size() != proto::kIvLen)
                return false;
            if (size == 0)
                return true;

            thread_local CachedAesKey cache;
            BCRYPT_KEY_HANDLE kh =
                cache.get(aes_ecb_alg(), keys.enc.data(), keys.enc.size(), false);
            if (kh == nullptr)
                return false;

            std::array<std::uint8_t, 16> ctr{};
            std::copy(iv12.begin(), iv12.end(), ctr.begin());

            constexpr std::size_t kBatchBlocks = 64;
            std::array<std::uint8_t, kBatchBlocks * 16> ctr_buf{};
            std::array<std::uint8_t, kBatchBlocks * 16> ks_buf{};

            std::size_t off = 0;
            while (off < size)
            {
                const std::size_t rem = size - off;
                const std::size_t blocks = std::min(kBatchBlocks, (rem + 15) / 16);
                const std::size_t chunk_bytes = blocks * 16;

                for (std::size_t b = 0; b < blocks; ++b)
                {
                    std::memcpy(ctr_buf.data() + b * 16, ctr.data(), 16);
                    increment_be128(ctr);
                }

                ULONG out_len = 0;
                if (!NT_SUCCESS(BCryptEncrypt(kh, ctr_buf.data(), static_cast<ULONG>(chunk_bytes),
                                              nullptr, nullptr, 0, ks_buf.data(),
                                              static_cast<ULONG>(chunk_bytes), &out_len, 0))
                    || out_len != chunk_bytes)
                {
                    return false;
                }

                const std::size_t n = std::min(rem, chunk_bytes);
                for (std::size_t i = 0; i < n; ++i)
                    data[off + i] ^= ks_buf[i];
                off += n;
            }
            return true;
        }

        [[nodiscard]] auto aes_gcm_seal_inplace(std::uint8_t *data, std::size_t size, Bytes iv12,
                                                Bytes aad, const SessionKeys &keys,
                                                std::uint8_t tag_out[proto::kTagLen]) noexcept
            -> bool
        {
            if (iv12.size() != proto::kIvLen)
                return false;
            thread_local CachedAesKey cache;
            BCRYPT_KEY_HANDLE kh = cache.get(aes_gcm_alg(), keys.enc.data(), 16, true);
            if (kh == nullptr)
                return false;

            BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO auth{};
            BCRYPT_INIT_AUTH_MODE_INFO(auth);
            auth.pbNonce = const_cast<PUCHAR>(reinterpret_cast<const UCHAR *>(iv12.data()));
            auth.cbNonce = static_cast<ULONG>(iv12.size());
            auth.pbAuthData = aad.empty() ?
                                  nullptr :
                                  const_cast<PUCHAR>(reinterpret_cast<const UCHAR *>(aad.data()));
            auth.cbAuthData = static_cast<ULONG>(aad.size());
            auth.pbTag = tag_out;
            auth.cbTag = static_cast<ULONG>(proto::kTagLen);

            ULONG out_len = 0;
            std::uint8_t dummy = 0;
            UCHAR *buf = size > 0 ? data : &dummy;
            return NT_SUCCESS(BCryptEncrypt(kh, buf, static_cast<ULONG>(size), &auth, nullptr, 0,
                                            buf, static_cast<ULONG>(size), &out_len, 0))
                && out_len == size;
        }

        [[nodiscard]] auto aes_gcm_open(Bytes ct, Bytes iv12, Bytes aad, Bytes tag,
                                        const SessionKeys &keys)
            -> std::optional<std::vector<std::uint8_t>>
        {
            if (iv12.size() != proto::kIvLen || tag.size() != proto::kTagLen)
                return std::nullopt;
            thread_local CachedAesKey cache;
            BCRYPT_KEY_HANDLE kh = cache.get(aes_gcm_alg(), keys.enc.data(), 16, true);
            if (kh == nullptr)
                return std::nullopt;

            std::vector<std::uint8_t> out(ct.size());
            std::array<std::uint8_t, proto::kTagLen> tag_copy{};
            std::copy(tag.begin(), tag.end(), tag_copy.begin());

            BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO auth{};
            BCRYPT_INIT_AUTH_MODE_INFO(auth);
            auth.pbNonce = const_cast<PUCHAR>(reinterpret_cast<const UCHAR *>(iv12.data()));
            auth.cbNonce = static_cast<ULONG>(iv12.size());
            auth.pbAuthData = aad.empty() ?
                                  nullptr :
                                  const_cast<PUCHAR>(reinterpret_cast<const UCHAR *>(aad.data()));
            auth.cbAuthData = static_cast<ULONG>(aad.size());
            auth.pbTag = tag_copy.data();
            auth.cbTag = static_cast<ULONG>(tag_copy.size());

            ULONG out_len = 0;
            std::uint8_t dummy = 0;
            const UCHAR *in_ptr = ct.empty() ? &dummy : ct.data();
            UCHAR *out_ptr = out.empty() ? &dummy : out.data();
            if (!NT_SUCCESS(BCryptDecrypt(kh, const_cast<PUCHAR>(in_ptr),
                                          static_cast<ULONG>(ct.size()), &auth, nullptr, 0, out_ptr,
                                          static_cast<ULONG>(out.size()), &out_len, 0))
                || out_len != ct.size())
            {
                return std::nullopt;
            }
            return out;
        }

        [[nodiscard]] auto read_small_file(const std::filesystem::path &p)
            -> std::optional<std::string>
        {
            std::ifstream f(p, std::ios::binary);
            if (!f)
                return std::nullopt;
            return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
        }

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

        void trim_ascii_ws(std::string &s)
        {
            while (!s.empty()
                   && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '\t'))
            {
                s.pop_back();
            }
            std::size_t b = 0;
            while (b < s.size() && (s[b] == ' ' || s[b] == '\t'))
                ++b;
            if (b > 0)
                s.erase(0, b);
        }

    }  // namespace

    auto constant_time_equal(Bytes a, Bytes b) noexcept -> bool
    {
        if (a.size() != b.size())
            return false;
        std::uint8_t diff = 0;
        for (std::size_t i = 0; i < a.size(); ++i)
            diff |= static_cast<std::uint8_t>(a[i] ^ b[i]);
        return diff == 0;
    }

    auto derive_session_keys(const Nonce16 &client_nonce, const Nonce16 &server_nonce, Psk psk)
        -> Result<SessionKeys>
    {
        if (psk.empty())
            return pse::err(missing("PSK 为空"));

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
        [[nodiscard]] auto is_system_profile_path(const std::filesystem::path &p) -> bool
        {
            std::string s = p.string();
            for (char &c : s)
                if (c >= 'A' && c <= 'Z')
                    c = static_cast<char>(c - 'A' + 'a');
            return s.find("systemprofile") != std::string::npos
                || s.find("localservice") != std::string::npos
                || s.find("networkservice") != std::string::npos;
        }

        [[nodiscard]] auto win_programdata_dir() -> std::filesystem::path
        {
            if (const char *pd = std::getenv("ProgramData"); pd != nullptr && *pd != '\0')
                return std::filesystem::path(pd) / "TethrLink";
            return std::filesystem::path(L"C:\\ProgramData\\TethrLink");
        }

        [[nodiscard]] auto ensure_shared_dir(const std::filesystem::path &dir,
                                             bool shared_acl) -> bool
        {
            std::error_code ec;
            if (std::filesystem::exists(dir, ec))
                return true;
            if (!shared_acl)
            {
                std::filesystem::create_directories(dir, ec);
                return !ec;
            }
            const auto parent = dir.parent_path();
            if (!parent.empty())
                std::filesystem::create_directories(parent, ec);
            PSECURITY_DESCRIPTOR sd = nullptr;
            if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
                    L"D:(A;OICI;GA;;;SY)(A;OICI;GA;;;BA)(A;OICI;GRGW;;;AU)", SDDL_REVISION_1, &sd,
                    nullptr)
                != FALSE)
            {
                SECURITY_ATTRIBUTES sa{};
                sa.nLength = sizeof(sa);
                sa.lpSecurityDescriptor = sd;
                sa.bInheritHandle = FALSE;
                const BOOL ok = CreateDirectoryW(dir.c_str(), &sa);
                const DWORD err = ok ? 0u : GetLastError();
                LocalFree(sd);
                if (ok || err == ERROR_ALREADY_EXISTS)
                    return true;
            }
            std::filesystem::create_directories(dir, ec);
            return !ec;
        }

        [[nodiscard]] auto write_psk_atomic_win(const std::filesystem::path &path,
                                                std::string_view psk, bool shared_acl) -> bool
        {
            if (path.empty() || psk.size() < proto::kMinPskLen)
                return false;
            try
            {
                if (!ensure_shared_dir(path.parent_path(), shared_acl))
                    return false;
                auto tmp = path;
                tmp += L".tmp." + std::to_wstring(GetCurrentProcessId());
                {
                    std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
                    if (!f)
                        return false;
                    f.write(psk.data(), static_cast<std::streamsize>(psk.size()));
                    f.put('\n');
                    f.flush();
                    if (!f.good())
                    {
                        std::error_code ec;
                        std::filesystem::remove(tmp, ec);
                        return false;
                    }
                }
                if (MoveFileExW(tmp.c_str(), path.c_str(),
                                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)
                    == FALSE)
                {
                    std::error_code ec;
                    std::filesystem::remove(tmp, ec);
                    return false;
                }
                return true;
            }
            catch (...)
            {
                return false;
            }
        }

        [[nodiscard]] auto read_psk_from_dir(const std::filesystem::path &d) -> std::string
        {
            if (d.empty())
                return {};
            if (auto content = read_small_file(d / "psk"))
            {
                trim_ascii_ws(*content);
                if (content->size() >= proto::kMinPskLen)
                    return *content;
            }
            if (auto content = read_small_file(d / "settings.json"))
            {
                if (auto v = extract_json_string(*content, "psk"))
                {
                    trim_ascii_ws(*v);
                    if (v->size() >= proto::kMinPskLen)
                        return *v;
                }
            }
            return {};
        }

        [[nodiscard]] auto scan_user_profiles_psk() -> std::string
        {
            std::string best;
            std::filesystem::file_time_type best_time{};
            bool has_best = false;
            try
            {
                const std::filesystem::path users_root = L"C:\\Users";
                std::error_code ec;
                if (!std::filesystem::exists(users_root, ec))
                    return {};
                for (const auto &entry : std::filesystem::directory_iterator(users_root, ec))
                {
                    if (ec || !entry.is_directory(ec))
                        continue;
                    std::string uname = entry.path().filename().string();
                    for (char &c : uname)
                        if (c >= 'A' && c <= 'Z')
                            c = static_cast<char>(c - 'A' + 'a');
                    if (uname == "public" || uname == "default" || uname == "default user"
                        || uname == "all users")
                    {
                        continue;
                    }
                    const std::filesystem::path dirs[] = {
                        entry.path() / L"AppData" / L"Roaming" / L"tethrlink",
                        entry.path() / L".config" / L"tethrlink",
                    };
                    for (const auto &d : dirs)
                    {
                        std::string v = read_psk_from_dir(d);
                        if (v.size() < proto::kMinPskLen)
                            continue;
                        std::error_code tec;
                        auto psk_f = d / L"psk";
                        auto mtime = std::filesystem::exists(psk_f, tec)
                                         ? std::filesystem::last_write_time(psk_f, tec)
                                         : std::filesystem::last_write_time(d / L"settings.json",
                                                                            tec);
                        if (!has_best || (!tec && mtime > best_time))
                        {
                            best = std::move(v);
                            best_time = mtime;
                            has_best = true;
                        }
                    }
                }
            }
            catch (...)
            {
            }
            return best;
        }
    }  // namespace

    auto save_psk(std::string_view psk) -> bool
    {
        if (psk.size() < proto::kMinPskLen)
            return false;
        bool ok_shared = write_psk_atomic_win(win_programdata_dir() / L"psk", psk, true);
        bool ok_user = false;
        if (const char *appdata = std::getenv("APPDATA"); appdata != nullptr && *appdata != '\0')
        {
            const auto d = std::filesystem::path(appdata) / "tethrlink";
            if (!is_system_profile_path(d))
                ok_user = write_psk_atomic_win(d / L"psk", psk, false);
        }
        else if (const char *prof = std::getenv("USERPROFILE"); prof != nullptr && *prof != '\0')
        {
            const auto d = std::filesystem::path(prof) / ".config" / "tethrlink";
            if (!is_system_profile_path(d))
                ok_user = write_psk_atomic_win(d / L"psk", psk, false);
        }
        return ok_user || ok_shared;
    }

    auto load_psk() -> Result<std::vector<std::uint8_t>>
    {
        std::string raw;
        bool from_env = false;
        if (const char *env = std::getenv("TETHRLINK_PSK"); env != nullptr && *env != '\0')
        {
            raw = env;
            from_env = true;
        }

        const auto shared_dir = win_programdata_dir();
        std::filesystem::path user_appdata_dir;
        std::filesystem::path sys_appdata_dir;
        std::filesystem::path user_cfg_dir;

        if (const char *appdata = std::getenv("APPDATA"); appdata != nullptr && *appdata != '\0')
        {
            auto d = std::filesystem::path(appdata) / "tethrlink";
            if (is_system_profile_path(d))
                sys_appdata_dir = std::move(d);
            else
                user_appdata_dir = std::move(d);
        }
        if (const char *profile = std::getenv("USERPROFILE");
            profile != nullptr && *profile != '\0')
        {
            auto d = std::filesystem::path(profile) / ".config" / "tethrlink";
            if (!is_system_profile_path(d))
                user_cfg_dir = std::move(d);
        }

        // 优先级：
        // 1) 当前交互用户 %APPDATA%\tethrlink
        // 2) 全机共享 %ProgramData%\TethrLink（普通用户与 SYSTEM 服务统一读写，升级不丢）
        // 3) 当前用户 %USERPROFILE%\.config\tethrlink
        // 4) 扫描 C:\Users\*\AppData\Roaming\tethrlink（SYSTEM 服务冷启动或 UAC 提权换账号升级时自动找回旧 PSK）
        // 5) 兜底 systemprofile（兼容此前已由 SYSTEM 服务生成的旧密钥）
        if (raw.empty() && !user_appdata_dir.empty())
            raw = read_psk_from_dir(user_appdata_dir);
        if (raw.empty())
            raw = read_psk_from_dir(shared_dir);
        if (raw.empty() && !user_cfg_dir.empty())
            raw = read_psk_from_dir(user_cfg_dir);
        if (raw.empty())
            raw = scan_user_profiles_psk();
        if (raw.empty() && !sys_appdata_dir.empty())
            raw = read_psk_from_dir(sys_appdata_dir);

        if (raw.empty())
        {
            return pse::err(
                missing("TETHRLINK_PSK 未设置。请通过 --psk=<密钥>、环境变量 TETHRLINK_PSK 或 "
                        "%APPDATA%\\tethrlink\\psk 配置至少 16 字节的共享密钥。"));
        }

        std::vector<std::uint8_t> bytes(raw.begin(), raw.end());
        if (bytes.size() < proto::kMinPskLen)
            return pse::err(missing("PSK 太短（至少 16 字节）"));

        // 自动双写对齐到 %ProgramData%\TethrLink\psk 和用户目录，避免用户态与 SYSTEM 服务分裂丢密钥。
        if (!from_env)
        {
            const auto cur_shared = read_psk_from_dir(shared_dir);
            if (cur_shared.empty())
                (void)write_psk_atomic_win(shared_dir / L"psk", raw, true);
            if (!user_appdata_dir.empty() && read_psk_from_dir(user_appdata_dir).empty())
                (void)write_psk_atomic_win(user_appdata_dir / L"psk", raw, false);
        }

        return pse::ok(std::move(bytes));
    }

    auto frame_tag(Bytes iv, Bytes ciphertext, const SessionKeys &keys)
        -> std::array<std::uint8_t, proto::kTagLen>
    {
        Digest full{};
        std::array<std::uint8_t, proto::kTagLen> out{};
        const std::array<Bytes, 2> parts{iv, ciphertext};
        if (hmac_sha256_parts(keys.mac, parts, full))
            std::copy_n(full.begin(), proto::kTagLen, out.begin());
        return out;
    }

    auto data_tag(Bytes data, const SessionKeys &keys) -> std::array<std::uint8_t, proto::kTagLen>
    {
        Digest full{};
        std::array<std::uint8_t, proto::kTagLen> out{};
        if (hmac_sha256(keys.mac, data, full))
            std::copy_n(full.begin(), proto::kTagLen, out.begin());
        return out;
    }

    FrameCryptor::FrameCryptor(const SessionKeys &keys) noexcept : keys_(keys)
    {
        std::uint64_t r = 0;
        (void)BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&r), sizeof(r),
                              BCRYPT_USE_SYSTEM_PREFERRED_RNG);
        iv_hi_ = r;
        iv_lo_ = 0;
    }

    auto FrameCryptor::next_iv() -> std::array<std::uint8_t, proto::kIvLen>
    {
        if (++iv_lo_ == 0)
            ++iv_hi_;
        std::array<std::uint8_t, proto::kIvLen> iv{};
        for (int i = 0; i < 8; ++i)
            iv[static_cast<std::size_t>(i)] =
                static_cast<std::uint8_t>((iv_hi_ >> (8 * (7 - i))) & 0xFFu);
        for (int i = 0; i < 4; ++i)
            iv[static_cast<std::size_t>(8 + i)] =
                static_cast<std::uint8_t>((iv_lo_ >> (8 * (3 - i))) & 0xFFu);
        return iv;
    }

    auto FrameCryptor::seal_in_place(std::span<std::uint8_t> frame,
                                     std::size_t payload_len) noexcept -> bool
    {
        constexpr std::size_t kOverhead = 4 + proto::kIvLen + proto::kTagLen;
        if (frame.size() < kOverhead + payload_len)
            return false;
        const auto iv = next_iv();
        const std::uint32_t body_len =
            static_cast<std::uint32_t>(proto::kIvLen + proto::kTagLen + payload_len);
        frame[0] = static_cast<std::uint8_t>((body_len >> 24) & 0xFFu);
        frame[1] = static_cast<std::uint8_t>((body_len >> 16) & 0xFFu);
        frame[2] = static_cast<std::uint8_t>((body_len >> 8) & 0xFFu);
        frame[3] = static_cast<std::uint8_t>(body_len & 0xFFu);
        std::memcpy(frame.data() + 4, iv.data(), proto::kIvLen);

        std::uint8_t *tag_ptr = frame.data() + 4 + proto::kIvLen;
        std::uint8_t *ct_ptr = frame.data() + kOverhead;

        if (keys_.alg == proto::FrameAlg::AesGcm)
            return aes_gcm_seal_inplace(ct_ptr, payload_len, iv, {}, keys_, tag_ptr);
        if (!aes_ctr_inplace(ct_ptr, payload_len, iv, keys_))
            return false;
        const auto tag = frame_tag(iv, Bytes(ct_ptr, payload_len), keys_);
        std::memcpy(tag_ptr, tag.data(), proto::kTagLen);
        return true;
    }

    auto FrameCryptor::pack(Bytes payload) -> Result<std::vector<std::uint8_t>>
    {
        constexpr std::size_t kOverhead = 4 + proto::kIvLen + proto::kTagLen;
        std::vector<std::uint8_t> out(kOverhead + payload.size());
        if (!payload.empty())
            std::memcpy(out.data() + kOverhead, payload.data(), payload.size());
        if (!seal_in_place(out, payload.size()))
            return pse::err(internal("帧加密失败"));
        return pse::ok(std::move(out));
    }

    FrameVerifier::FrameVerifier(const SessionKeys &keys) noexcept : keys_(keys) {}

    auto FrameVerifier::check_and_advance_iv(Bytes iv) -> bool
    {
        if (iv.size() != proto::kIvLen)
            return false;
        std::uint64_t hi = 0;
        for (std::size_t i = 0; i < 8; ++i)
            hi = (hi << 8) | iv[i];
        std::uint32_t lo = 0;
        for (std::size_t i = 0; i < 4; ++i)
            lo = (lo << 8) | iv[8 + i];

        if (seen_any_)
        {
            if (hi < last_hi_ || (hi == last_hi_ && lo <= last_lo_))
                return false;
        }
        seen_any_ = true;
        last_hi_ = hi;
        last_lo_ = lo;
        return true;
    }

    auto FrameVerifier::open_after_auth(Bytes iv, Bytes ciphertext)
        -> std::optional<std::vector<std::uint8_t>>
    {
        if (!check_and_advance_iv(iv))
            return std::nullopt;
        std::vector<std::uint8_t> plain(ciphertext.begin(), ciphertext.end());
        if (!aes_ctr_inplace(plain.data(), plain.size(), iv, keys_))
            return std::nullopt;
        return plain;
    }

    auto FrameVerifier::open_frame(Bytes iv, Bytes tag, Bytes ciphertext)
        -> std::optional<std::vector<std::uint8_t>>
    {
        if (iv.size() != proto::kIvLen || tag.size() != proto::kTagLen)
            return std::nullopt;
        if (keys_.alg == proto::FrameAlg::AesGcm)
        {
            auto plain = aes_gcm_open(ciphertext, iv, {}, tag, keys_);
            if (!plain || !check_and_advance_iv(iv))
                return std::nullopt;
            return plain;
        }
        const auto expected = frame_tag(iv, ciphertext, keys_);
        if (!constant_time_equal(expected, tag))
            return std::nullopt;
        return open_after_auth(iv, ciphertext);
    }

    auto FrameVerifier::open_typed_frame(std::uint8_t type, Bytes iv, Bytes tag, Bytes ciphertext)
        -> std::optional<std::vector<std::uint8_t>>
    {
        if (iv.size() != proto::kIvLen || tag.size() != proto::kTagLen)
            return std::nullopt;
        if (keys_.alg == proto::FrameAlg::AesGcm)
        {
            auto plain = aes_gcm_open(ciphertext, iv, Bytes(&type, 1), tag, keys_);
            if (!plain || !check_and_advance_iv(iv))
                return std::nullopt;
            return plain;
        }
        Digest full{};
        const std::array<Bytes, 3> parts{iv, Bytes(&type, 1), ciphertext};
        if (!hmac_sha256_parts(keys_.mac, parts, full))
            return std::nullopt;
        if (!constant_time_equal(Bytes(full.data(), proto::kTagLen), tag))
            return std::nullopt;
        return open_after_auth(iv, ciphertext);
    }

    auto identity_payload(std::string_view tag, std::string_view version)
        -> std::array<std::uint8_t, 20>
    {
        std::array<std::uint8_t, 20> out{};
        std::memcpy(out.data(), tag.data(), std::min<std::size_t>(tag.size(), 8));
        std::memcpy(out.data() + 8, version.data(), std::min<std::size_t>(version.size(), 12));
        return out;
    }

    auto parse_identity_payload(Bytes payload) -> std::optional<ParsedIdentity>
    {
        if (payload.size() < 20)
            return std::nullopt;
        auto trim_nul = [](const std::uint8_t *p, std::size_t max_len) {
            std::size_t n = 0;
            while (n < max_len && p[n] != 0)
                ++n;
            return std::string(reinterpret_cast<const char *>(p), n);
        };
        return ParsedIdentity{
            .tag = trim_nul(payload.data(), 8),
            .version = trim_nul(payload.data() + 8, 12),
        };
    }

}  // namespace tethrlink::crypto

#endif  // _WIN32
