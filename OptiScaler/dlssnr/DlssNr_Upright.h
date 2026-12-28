#pragma once

// Which way up the picture reaches DLSS 5, on the bridge from Vulkan (IFeature_VkwDx12).

#include <Config.h>

#include <atomic>
#include <filesystem>

namespace DlssNr
{

enum class UprightStatus
{
    None, // no bridge has run
    Off,
    On,
    Impossible
};

inline std::atomic<UprightStatus> uprightStatus = UprightStatus::None;

// Detroit: Become Human draws upside down. Any other game by the setting alone.
inline bool UprightByGame()
{
    static const bool is = []
    {
        wchar_t exe[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        return _wcsicmp(std::filesystem::path(exe).stem().c_str(), L"DetroitBecomeHuman") == 0;
    }();
    return is;
}

inline bool UprightAsked() { return Config::Instance()->DlssNrUpright.value_or(UprightByGame()); }

} // namespace DlssNr
