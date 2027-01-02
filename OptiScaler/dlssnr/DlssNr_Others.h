#pragma once

// What every program takes of the video memory, as the Task Manager has it, into the log: only where [DlssNr] MemoryReport asks for it, for it
// names what else runs on this computer. Once after a minute, then every five.

#include "DlssNr_OursTaken.h"

#include <windows.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <tlhelp32.h>

#include <algorithm>
#include <map>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "pdh.lib")

namespace DlssNr::Others
{
inline void Once(PDH_HQUERY query, PDH_HCOUNTER counter)
{
    DWORD size = 0, count = 0;

    if (PdhCollectQueryData(query) != ERROR_SUCCESS || PdhGetFormattedCounterArrayW(counter, PDH_FMT_LARGE, &size, &count, nullptr) != (PDH_STATUS) PDH_MORE_DATA)
        return;

    std::vector<unsigned char> buffer(size);
    auto* items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(buffer.data());

    if (PdhGetFormattedCounterArrayW(counter, PDH_FMT_LARGE, &size, &count, items) != ERROR_SUCCESS)
        return;

    std::map<DWORD, std::string> names;

    if (const HANDLE all = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0); all != INVALID_HANDLE_VALUE)
    {
        PROCESSENTRY32W e {};
        e.dwSize = sizeof(e);

        for (BOOL more = Process32FirstW(all, &e); more; more = Process32NextW(all, &e))
        {
            std::string name;

            for (const wchar_t* c = e.szExeFile; *c != 0; ++c)
                name += *c < 128 ? (char) *c : '?';

            names[e.th32ProcessID] = name;
        }

        CloseHandle(all);
    }

    // pid_1234_luid_0x..._phys_0. Several of the same program are one.
    std::map<std::string, double> taken;
    double sum = 0.0;

    for (DWORD i = 0; i < count; ++i)
    {
        const std::wstring name = items[i].szName != nullptr ? items[i].szName : L"";

        if (name.rfind(L"pid_", 0) != 0 || items[i].FmtValue.CStatus != ERROR_SUCCESS)
            continue;

        const DWORD pid = (DWORD) wcstoul(name.c_str() + 4, nullptr, 10);
        const double mb = (double) items[i].FmtValue.largeValue / 1048576.0;
        const auto known = names.find(pid);
        taken[pid == GetCurrentProcessId() ? "this game" : known != names.end() ? known->second : "?"] += mb;
        sum += mb;
    }

    std::vector<std::pair<double, std::string>> order;

    for (const auto& [name, mb] : taken)
        if (mb >= 5.0)
            order.emplace_back(mb, name);

    std::sort(order.rbegin(), order.rend());
    std::string text;

    for (size_t i = 0; i < order.size() && i < 25; ++i)
        text += std::format("{}{} {:.0f} MB", i == 0 ? "" : ", ", order[i].second, order[i].first);

    LOG_INFO("Video memory, who takes it ({:.0f} MB in all): {}", sum, text);
}

inline void Run()
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    PDH_HQUERY query = nullptr;
    PDH_HCOUNTER counter = nullptr;

    if (PdhOpenQueryW(nullptr, 0, &query) != ERROR_SUCCESS)
        return;

    if (PdhAddEnglishCounterW(query, L"\\GPU Process Memory(*)\\Dedicated Usage", 0, &counter) != ERROR_SUCCESS)
    {
        LOG_INFO("Video memory: Windows does not say who takes it");
        PdhCloseQuery(query);
        query = nullptr;
    }

    for (Sleep(60000);; Sleep(300000))
    {
        SayOurs();

        if (query != nullptr)
            Once(query, counter);
    }
}

inline void Start()
{
    static bool started = false;

    if (!started)
        started = true, std::thread(Run).detach();
}
} // namespace DlssNr::Others
