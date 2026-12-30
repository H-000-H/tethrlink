#ifdef _WIN32

#include "core/host_fingerprint.hh"

// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <bcrypt.h>
// clang-format on

#include <array>
#include <cstring>
#include <mutex>
#include <string>

#ifndef NT_SUCCESS
#define NT_SUCCESS(Status) (static_cast<NTSTATUS>(Status) >= 0)
#endif

namespace tethrlink::core
{
    namespace
    {
        auto cached_hash() -> const ConnectHash &
        {
            static ConnectHash hash{};
            static bool ready = false;
            static std::mutex mu;

            const std::lock_guard<std::mutex> lock(mu);
            if (ready)
                return hash;

            char comp[256]{};
            DWORD comp_len = static_cast<DWORD>(sizeof(comp) - 1);
            if (!GetComputerNameExA(ComputerNamePhysicalDnsHostname, comp, &comp_len))
            {
                comp_len = static_cast<DWORD>(sizeof(comp) - 1);
                if (!GetComputerNameA(comp, &comp_len))
                    std::strncpy(comp, "windows-host", sizeof(comp) - 1);
            }

            SYSTEM_INFO si{};
            GetNativeSystemInfo(&si);
            const std::string seed = std::string("Windows ") + comp
                                   + " arch=" + std::to_string(si.wProcessorArchitecture);

            BCRYPT_ALG_HANDLE alg = nullptr;
            BCRYPT_HASH_HANDLE hh = nullptr;
            if (NT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0)))
            {
                if (NT_SUCCESS(BCryptCreateHash(alg, &hh, nullptr, 0, nullptr, 0, 0)))
                {
                    if (NT_SUCCESS(BCryptHashData(
                            hh, const_cast<PUCHAR>(reinterpret_cast<const UCHAR *>(seed.data())),
                            static_cast<ULONG>(seed.size()), 0)))
                    {
                        (void)BCryptFinishHash(hh, hash.data(), static_cast<ULONG>(hash.size()), 0);
                    }
                    (void)BCryptDestroyHash(hh);
                }
                (void)BCryptCloseAlgorithmProvider(alg, 0);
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

#endif  // _WIN32
