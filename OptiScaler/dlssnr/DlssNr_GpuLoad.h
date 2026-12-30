#pragma once

// The GPU's load as the NVIDIA driver reports it (the figure its own overlay shows): the percentage of the last
// second the graphics engine was busy. Read through NVAPI's public GetDynamicPstatesInfoEx. The few types it needs
// are declared here, so nothing else has to include nvapi.h.

#include <windows.h>
#include <algorithm>
#include "DlssNr_WindowsLoad.h"

namespace DlssNr
{

class GpuLoad
{
  public:
    // Percent, or a negative value when the driver gives none.
    double Read()
    {
        if (!_tried)
            Init();

        // No NVIDIA driver to ask: Windows' own counters, the figure of the Task Manager.
        if (_read == nullptr)
            return WindowsLoad::Read();

        double load = -1.0;

        // The busiest one: with several NVIDIA cards, that is the one the game runs on.
        for (unsigned int i = 0; i < _count; ++i)
        {
            Info info {};
            info.version = (unsigned int) sizeof(Info) | (1u << 16);

            if (_read(_gpus[i], &info) == 0 && (info.domain[0].present & 1u) != 0)
                load = std::max(load, (double) std::min(info.domain[0].percent, 100u));
        }

        return load >= 0.0 ? load : WindowsLoad::Read();
    }

    struct Memory
    {
        double usedGb = 0.0; // by everything on the card
        double totalGb = 0.0; // 0 when the driver does not say
        unsigned long long evictions = 0; // how many times something was moved out of it since the start of Windows
        double evictedGb = 0.0;
        // Of this game: what Windows gives it, and what it has taken. 0 when it is not known.
        double given = 0.0, taken = 0.0, outside = 0.0;
        // In the last seconds: how many times something had to be moved out, and how much of it.
        unsigned long long movedTimes = 0;
        double movedGb = 0.0;

        bool Full() const { return totalGb > 0.0 && totalGb - usedGb < 0.3; }
        // Full is what Windows likes it to be. It hurts where things have to go out for others to come in, again and again.
        bool Short() const { return Full() && (movedGb > 0.1 || movedTimes > 20); }
        double Over() const { return given > 0.0 ? std::max(taken - given, 0.0) : 0.0; }
    };

    // The first card's: with one NVIDIA card, the one the game runs on.
    Memory ReadMemory()
    {
        if (!_tried)
            Init();

        Memory m {};

        if (_count == 0 || _readMemory == nullptr)
            return m;

        MemoryInfo info {};
        info.version = (unsigned int) sizeof(MemoryInfo) | (1u << 16);

        if (_readMemory(_gpus[0], &info) != 0 || info.dedicated == 0 || info.free > info.dedicated)
            return m;

        constexpr double gb = 1024.0 * 1024.0 * 1024.0;
        m.totalGb = (double) info.dedicated / gb;
        m.usedGb = (double) (info.dedicated - info.free) / gb;
        m.evictions = info.evictions, m.evictedGb = (double) info.evictedSize / gb;
        return m;
    }

    const char* Name() const { return _name; }

  private:
    // NV_GPU_MEMORY_INFO_EX_V1, in bytes.
    struct MemoryInfo
    {
        unsigned int version;
        alignas(8) unsigned long long dedicated;
        unsigned long long availableAtStart;
        unsigned long long system;
        unsigned long long shared;
        unsigned long long free;
        unsigned long long evictedSize;
        unsigned long long evictions;
        unsigned long long promotedSize;
        unsigned long long promotions;
    };
    static_assert(sizeof(MemoryInfo) == 80);

    struct Info
    {
        unsigned int version;
        unsigned int flags;
        struct
        {
            unsigned int present; // bit 0
            unsigned int percent;
        } domain[8];
    };
    static_assert(sizeof(Info) == 72);

    using Query = void* (*) (unsigned int);
    using Initialize = int (*)();
    using EnumGpus = int (*)(void**, unsigned int*);
    using ReadInfo = int (*)(void*, Info*);
    using ReadMemoryInfo = int (*)(void*, MemoryInfo*);
    using GetName = int (*)(void*, char*);

    void Init()
    {
        _tried = true;
        HMODULE module = GetModuleHandleW(L"nvapi64.dll");

        if (module == nullptr)
            module = LoadLibraryExW(L"nvapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);

        if (module == nullptr)
            return;

        const auto query = reinterpret_cast<Query>((void*) GetProcAddress(module, "nvapi_QueryInterface"));

        if (query == nullptr)
            return;

        const auto initialize = reinterpret_cast<Initialize>(query(0x0150e828));
        const auto enumerate = reinterpret_cast<EnumGpus>(query(0xe5ac921f));
        const auto read = reinterpret_cast<ReadInfo>(query(0x60ded2ed));

        if (initialize == nullptr || enumerate == nullptr || read == nullptr || initialize() != 0)
            return;

        if (enumerate(_gpus, &_count) != 0)
            _count = 0;

        if (_count == 0)
            return;

        _read = read;
        _readMemory = reinterpret_cast<ReadMemoryInfo>(query(0xc0599498));

        if (const auto name = reinterpret_cast<GetName>(query(0xceee8e9f)); name == nullptr || name(_gpus[0], _name) != 0)
            _name[0] = 0;
    }

    bool _tried = false;
    ReadInfo _read = nullptr;
    ReadMemoryInfo _readMemory = nullptr;
    char _name[64] = {}; // NvAPI_ShortString
    void* _gpus[64] = {}; // NVAPI_MAX_PHYSICAL_GPUS
    unsigned int _count = 0;
};

} // namespace DlssNr
