#pragma once

// The GPU's load from Windows' own counters, for when NVIDIA's driver does not give it: the busiest engine, over every
// process, as the Task Manager shows it. Reading them takes some milliseconds, so a thread of its own does it, once a
// second, and only from the first time somebody asks.

#include <windows.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <algorithm>
#include <atomic>
#include <map>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "pdh.lib")

namespace DlssNr::WindowsLoad
{

inline std::atomic<double> g_load = -1.0;
inline std::atomic<bool> g_started = false;

inline void Run()
{
    PDH_HQUERY query = nullptr;
    PDH_HCOUNTER counter = nullptr;

    if (PdhOpenQueryW(nullptr, 0, &query) != ERROR_SUCCESS)
        return;

    if (PdhAddEnglishCounterW(query, L"\\GPU Engine(*)\\Utilization Percentage", 0, &counter) != ERROR_SUCCESS)
    {
        PdhCloseQuery(query);
        return;
    }

    PdhCollectQueryData(query);
    std::vector<unsigned char> buffer;

    for (;;)
    {
        Sleep(1000);
        double load = -1.0;

        if (PdhCollectQueryData(query) == ERROR_SUCCESS)
        {
            DWORD size = 0, count = 0;

            if (PdhGetFormattedCounterArrayW(counter, PDH_FMT_DOUBLE, &size, &count, nullptr) == (PDH_STATUS) PDH_MORE_DATA)
            {
                buffer.resize(size);
                auto* items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(buffer.data());

                if (PdhGetFormattedCounterArrayW(counter, PDH_FMT_DOUBLE, &size, &count, items) == ERROR_SUCCESS)
                {
                    // pid_1234_luid_0x..._phys_0_eng_3_engtype_3D: from luid on it is the engine, whatever the process.
                    std::map<std::wstring, double> engines;

                    for (DWORD i = 0; i < count; ++i)
                    {
                        const std::wstring name = items[i].szName != nullptr ? items[i].szName : L"";
                        const auto at = name.find(L"luid_");

                        if (at != std::wstring::npos && items[i].FmtValue.CStatus == ERROR_SUCCESS)
                            engines[name.substr(at)] += items[i].FmtValue.doubleValue;
                    }

                    for (const auto& [name, value] : engines)
                        load = std::max(load, std::min(value, 100.0));
                }
            }
        }

        g_load = load;
    }
}

// Percent, or a negative value until there is one.
inline double Read()
{
    if (!g_started.exchange(true))
        std::thread(Run).detach();

    return g_load;
}

} // namespace DlssNr::WindowsLoad
