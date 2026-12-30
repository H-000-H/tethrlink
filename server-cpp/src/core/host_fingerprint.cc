#include "core/host_fingerprint.hh"

#include <openssl/evp.h>

#include <cctype>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

namespace tethrlink::core
{

    namespace
    {

        /**
 * / 只算一次：握手按连接调用，但 uname 输出在一次开机内不会变。
 * / 加锁是因为握手在多个线程上跑 —— std::string 的懒初始化不是线程安全的。
 */
        auto cached_hash() -> const ConnectHash &
        {
            static ConnectHash hash{};
            static bool ready = false;
            static std::mutex m;

            const std::lock_guard<std::mutex> lock(m);
            if (ready)
                return hash;

            std::string out;
            if (FILE *pipe = ::popen("uname -a", "r"); pipe != nullptr)
            {
                std::array<char, 512> buf{};
                while (std::fgets(buf.data(), static_cast<int>(buf.size()), pipe) != nullptr)
                    out += buf.data();
                // pclose 的返回值是子进程退出码；拿不到输出就没法算，保持全零。
                (void)::pclose(pipe);
            }

            // 去掉首尾空白，与 Python 的 `str.strip()` 对齐（尾部那个换行是主要的）。
            auto is_space = [](unsigned char c) { return std::isspace(c) != 0; };
            std::size_t b = 0;
            std::size_t e = out.size();
            while (b < e && is_space(static_cast<unsigned char>(out[b])))
                ++b;
            while (e > b && is_space(static_cast<unsigned char>(out[e - 1])))
                --e;

            if (e > b)
            {
                unsigned char digest[EVP_MAX_MD_SIZE]{};
                unsigned int digest_len = 0;
                if (EVP_Digest(out.data() + b, e - b, digest, &digest_len, EVP_sha256(), nullptr)
                        == 1
                    && digest_len == kConnectLen)
                {
                    std::memcpy(hash.data(), digest, kConnectLen);
                }
            }
            ready = true;
            return hash;
        }

    }  // namespace

    auto uname_hash() -> ConnectHash
    {
        return cached_hash();
    }

    auto uname_hash_hex() -> std::string
    {
        static constexpr char kHex[] = "0123456789abcdef";
        const auto hash = cached_hash();
        std::string out;
        out.reserve(kConnectLen * 2);
        for (const auto byte : hash)
        {
            out.push_back(kHex[byte >> 4]);
            out.push_back(kHex[byte & 0x0F]);
        }
        return out;
    }

}  // namespace tethrlink::core
