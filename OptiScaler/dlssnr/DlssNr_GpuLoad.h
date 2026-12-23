#pragma once

// The GPU's load as the NVIDIA driver reports it (the figure its own overlay shows): the percentage of the last
// second the graphics engine was busy. Read through NVAPI's public GetDynamicPstatesInfoEx. The few types it needs
// are declared here, so nothing else has to include nvapi.h.

#include <windows.h>
#include <algorithm>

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

        if (_read == nullptr)
            return -1.0;

        double load = -1.0;

        // The busiest one: with several NVIDIA cards, that is the one the game runs on.
        for (unsigned int i = 0; i < _count; ++i)
        {
            Info info {};
            info.version = (unsigned int) sizeof(Info) | (1u << 16);

            if (_read(_gpus[i], &info) == 0 && (info.domain[0].present & 1u) != 0)
                load = std::max(load, (double) std::min(info.domain[0].percent, 100u));
        }

        return load;
    }

  private:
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

        if (_count > 0)
            _read = read;
    }

    bool _tried = false;
    ReadInfo _read = nullptr;
    void* _gpus[64] = {}; // NVAPI_MAX_PHYSICAL_GPUS
    unsigned int _count = 0;
};

} // namespace DlssNr
