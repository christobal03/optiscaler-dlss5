#pragma once

// Whether the screen shows each frame when it is there (G-Sync, FreeSync) or at its own fixed rate: V-Sync is for the second kind. Only
// NVIDIA's driver says it; on the others it is not known.

#include <windows.h>
#include <chrono>
#include <cstdint>

namespace Vrr
{
enum class State
{
    Unknown,
    Off,
    Possible, // the screen and the driver can, and it is not on for this window
    On
};

inline State Read(HWND window)
{
    // As in NVIDIA's nvapi.h.
    struct Info
    {
        uint32_t version;
        uint32_t enabled : 1, possible : 1, requested : 1, indicator : 1, inMode : 1, reserved : 27;
        uint32_t more[4];
    };
    using Query = void*(__cdecl*) (unsigned int);
    using Initialize = int(__cdecl*)();
    using DisplayId = int(__cdecl*)(const char*, uint32_t*);
    using GetInfo = int(__cdecl*)(uint32_t, Info*);

    struct Calls
    {
        DisplayId id = nullptr;
        GetInfo info = nullptr;

        Calls()
        {
            // Only where it is loaded already: that is an NVIDIA card.
            const HMODULE module = GetModuleHandleW(L"nvapi64.dll");
            const auto query = module != nullptr ? (Query) (void*) GetProcAddress(module, "nvapi_QueryInterface") : nullptr;

            if (query == nullptr)
                return;

            if (const auto begin = (Initialize) query(0x0150e828); begin == nullptr || begin() != 0)
                return;

            id = (DisplayId) query(0xae457190);
            info = (GetInfo) query(0xdf8fda57);
        }
    };
    static const Calls calls;

    if (calls.id == nullptr || calls.info == nullptr)
        return State::Unknown;

    MONITORINFOEXA monitor {};
    monitor.cbSize = sizeof(monitor);
    uint32_t id = 0;

    if (!GetMonitorInfoA(MonitorFromWindow(window, MONITOR_DEFAULTTOPRIMARY), &monitor) || calls.id(monitor.szDevice, &id) != 0)
        return State::Unknown;

    Info info {};
    info.version = (uint32_t) sizeof(Info) | (1u << 16);

    if (calls.info(id, &info) != 0)
        return State::Unknown;

    return info.enabled || info.inMode ? State::On : info.possible ? State::Possible : State::Off;
}

// Asked again every other second, while somebody looks.
inline State Now(HWND window)
{
    static State state = State::Unknown;
    static auto next = std::chrono::steady_clock::time_point {};

    if (const auto now = std::chrono::steady_clock::now(); now >= next)
        state = Read(window), next = now + std::chrono::seconds(2);

    return state;
}
} // namespace Vrr
