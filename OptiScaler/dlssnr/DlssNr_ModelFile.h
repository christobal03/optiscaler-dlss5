#pragma once

// Which nvngx_dlssnr.dll is in use: its version and what its SHA-256 says it is. Several builds carry the same version
// number and differ in speed by half, so a report has to tell them apart. Read once, on a thread of its own: the file is
// some 250 MB.

#include <windows.h>
#include <bcrypt.h>
#include <softpub.h>
#include <wintrust.h>
#include <atomic>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <Util.h>

#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "wintrust.lib")

namespace DlssNr::ModelFile
{

struct Known
{
    const char* start; // of the SHA-256
    const char* name;
};

inline constexpr Known kKnown[] = {
    { "2bc19bc09a7b89dd", "NVIDIA's own" },
    { "cdfa6c1ec7848671", "FP16 build, for every RTX" },
    { "749daadb43f11b2f", "RTX 30 build 0.4.0, github.com/lmxxf/DLSS5-RTX-3080-laptop" },
    { "1190121f18a03080", "RTX 30 build 0.3.0, github.com/lmxxf/DLSS5-RTX-3080-laptop" },
};

inline std::mutex g_mutex;
inline std::string g_text = "still being read";
inline std::atomic<bool> g_started = false;

// NVIDIA's own file, whatever its version, or one that was made over for other cards: that is no longer signed.
enum class Kind { NotYet, Nvidias, MadeOver };
inline std::atomic<Kind> g_kind = Kind::NotYet;

inline bool Signed(const std::filesystem::path& path)
{
    const std::wstring name = path.wstring();
    WINTRUST_FILE_INFO file {};
    file.cbStruct = sizeof(file);
    file.pcwszFilePath = name.c_str();
    GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    WINTRUST_DATA data {};
    data.cbStruct = sizeof(data);
    data.dwUIChoice = WTD_UI_NONE;
    data.fdwRevocationChecks = WTD_REVOKE_NONE;
    data.dwUnionChoice = WTD_CHOICE_FILE;
    data.pFile = &file;
    data.dwStateAction = WTD_STATEACTION_VERIFY;
    data.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL;
    const LONG answer = WinVerifyTrust((HWND) INVALID_HANDLE_VALUE, &action, &data);
    data.dwStateAction = WTD_STATEACTION_CLOSE;
    WinVerifyTrust((HWND) INVALID_HANDLE_VALUE, &action, &data);
    return answer == ERROR_SUCCESS;
}

inline std::string Hash(const std::filesystem::path& path)
{
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    std::string text;

    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0)
        return text;

    if (BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) == 0)
    {
        std::ifstream file(path, std::ios::binary);
        std::vector<char> part(1 << 20);
        bool ok = file.good();

        while (ok && file)
        {
            file.read(part.data(), (std::streamsize) part.size());

            if (file.gcount() > 0)
                ok = BCryptHashData(hash, (PUCHAR) part.data(), (ULONG) file.gcount(), 0) == 0;
        }

        unsigned char result[32] {};

        if (ok && BCryptFinishHash(hash, result, sizeof(result), 0) == 0)
        {
            for (unsigned char b : result)
            {
                char two[3];
                snprintf(two, sizeof(two), "%02x", b);
                text += two;
            }
        }

        BCryptDestroyHash(hash);
    }

    BCryptCloseAlgorithmProvider(algorithm, 0);
    return text;
}

inline void Start()
{
    if (g_started.exchange(true))
        return;

    std::thread(
        []
        {
            std::string text = "not found";
            Kind kind = Kind::MadeOver;

            try
            {
                auto path = Util::FindFilePath(Util::DllPath().remove_filename(), "nvngx_dlssnr.dll");

                if (!path.has_value())
                    path = Util::FindFilePath(Util::ExePath().remove_filename(), "nvngx_dlssnr.dll");

                if (path.has_value())
                {
                    version_t v {};
                    char version[64] = "version unknown";

                    if (Util::GetFileVersion(path->wstring(), &v))
                        snprintf(version, sizeof(version), "%u.%u.%u.%u", (unsigned) v.major, (unsigned) v.minor,
                                 (unsigned) v.patch, (unsigned) v.reserved);

                    const std::string hash = Hash(*path);
                    const char* name = "a build this list does not know";
                    bool listed = false;

                    for (const Known& k : kKnown)
                        if (hash.starts_with(k.start))
                            name = k.name, listed = true, kind = &k == &kKnown[0] ? Kind::Nvidias : Kind::MadeOver;

                    if (!listed && Signed(*path))
                        name = "NVIDIA's own, of a version this list does not know", kind = Kind::Nvidias;

                    text = std::string(version) + ", " + (hash.empty() ? "could not be read" : name) +
                           (hash.empty() ? "" : " (" + hash.substr(0, 12) + ")");
                }
            }
            catch (...)
            {
                text = "could not be read";
            }

            LOG_INFO("DLSS-NR: nvngx_dlssnr.dll: {}", text);
            std::lock_guard<std::mutex> lock(g_mutex);
            g_text = text;
            g_kind = kind;
        })
        .detach();
}

// NotYet: it is still being read, a second or two.
inline Kind Which()
{
    Start();
    return g_kind;
}

inline std::string Describe()
{
    Start();
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_text;
}

} // namespace DlssNr::ModelFile
