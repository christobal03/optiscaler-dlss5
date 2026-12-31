#include "pch.h"
#include "DlssNr_GpuTrace.h"

#include <Config.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <iterator>

namespace DlssNr::GpuTrace
{
static std::atomic<bool> g_on = false;

static std::filesystem::path InFolder(const std::wstring& name)
{
    wchar_t base[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);

    if (n == 0 || n >= MAX_PATH)
        return {};

    return std::filesystem::path(base) / L"OptiScaler-DLSS5" / name;
}

static std::filesystem::path TracePath() { return InFolder(L"gpu-crash.txt"); }

// There once this game has lost the GPU: from then on it is recorded.
static std::filesystem::path LostPath()
{
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    return InFolder(L"lost-" + std::filesystem::path(exe).stem().wstring() + L".txt");
}

bool IsSilentHill2()
{
    static const bool is = []
    {
        wchar_t exe[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        return _wcsicmp(std::filesystem::path(exe).stem().c_str(), L"SHProto-Win64-Shipping") == 0;
    }();
    return is;
}

bool GameLostGpu()
{
    static const bool lost = []
    {
        std::error_code error;

        // Silent Hill 2 did before anything was written down about it.
        return IsSilentHill2() || std::filesystem::exists(LostPath(), error);
    }();
    return lost;
}

void Enable()
{
    if (!Config::Instance()->DlssNrCrashTrace.value_or_default() && !GameLostGpu())
        return;

    ID3D12DeviceRemovedExtendedDataSettings1* names = nullptr;
    ID3D12DeviceRemovedExtendedDataSettings* settings = nullptr;

    if (D3D12GetDebugInterface(IID_PPV_ARGS(&names)) == S_OK && names != nullptr)
    {
        names->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        names->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        names->SetBreadcrumbContextEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        names->Release();
        g_on = true;
    }
    else if (D3D12GetDebugInterface(IID_PPV_ARGS(&settings)) == S_OK && settings != nullptr)
    {
        settings->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        settings->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        settings->Release();
        g_on = true;
    }
}

void Mark(ID3D12GraphicsCommandList* list, const wchar_t* what)
{
    // 0: a wide string, as PIX takes it.
    if (g_on && list != nullptr)
        list->SetMarker(0, what, (UINT) ((wcslen(what) + 1) * sizeof(wchar_t)));
}

static std::string Narrow(const wchar_t* text)
{
    std::string out;

    for (int i = 0; text != nullptr && text[i] != 0 && i < 90; ++i)
        out += text[i] < 128 ? (char) text[i] : '?';

    return out.empty() ? "(unnamed)" : out;
}

static const char* OpName(int op)
{
    static const char* const names[] = { "marker", "begin event", "end event", "draw", "draw indexed", "execute indirect",
                                         "dispatch", "copy buffer", "copy texture", "copy resource", "copy tiles",
                                         "resolve", "clear render target", "clear uav", "clear depth", "barrier",
                                         "execute bundle", "present", "resolve queries", "begin submission",
                                         "end submission", "decode", "process frames", "atomic copy uint",
                                         "atomic copy uint64", "resolve region", "write immediate" };
    return op >= 0 && op < (int) std::size(names) ? names[op] : "other";
}

static const char* KindName(int kind)
{
    switch (kind)
    {
    case 19: return "command queue";
    case 20: return "command allocator";
    case 21: return "pipeline state";
    case 22: return "command list";
    case 23: return "fence";
    case 24: return "descriptor heap";
    case 25: return "heap";
    case 27: return "query heap";
    case 34: return "resource";
    default: return "object";
    }
}

template <typename Node> static void Crumbs(std::string& out, const Node* node)
{
    char line[256];
    int listed = 0, finished = 0;

    for (; node != nullptr; node = node->pNext)
    {
        const unsigned int total = node->BreadcrumbCount;
        const unsigned int done = node->pLastBreadcrumbValue != nullptr ? *node->pLastBreadcrumbValue : 0;

        if (done >= total)
        {
            ++finished;
            continue;
        }

        if (++listed > 10)
            continue;

        snprintf(line, sizeof(line), "List %s on queue %s: %u of %u operations%s\n",
                 Narrow(node->pCommandListDebugNameW).c_str(), Narrow(node->pCommandQueueDebugNameW).c_str(), done, total,
                 done == 0 ? " (not started)" : "");
        out += line;

        if (node->pCommandHistory == nullptr || done == 0)
            continue;

        const unsigned int from = done > 14 ? done - 14 : 0;
        const unsigned int to = std::min(done + 6, total);

        for (unsigned int i = from; i < to; ++i)
        {
            std::string context;

            if constexpr (requires { node->pBreadcrumbContexts; })
                for (unsigned int c = 0; c < node->BreadcrumbContextsCount && node->pBreadcrumbContexts != nullptr; ++c)
                    if (node->pBreadcrumbContexts[c].BreadcrumbIndex == i)
                        context = "  \"" + Narrow(node->pBreadcrumbContexts[c].pContextString) + "\"";

            // done operations were finished: the one after them is where it stopped, or one still running beside it.
            snprintf(line, sizeof(line), "  %s %5u %s%s\n", i == done ? "->" : "  ", i,
                     OpName((int) node->pCommandHistory[i]), context.c_str());
            out += line;
        }
    }

    snprintf(line, sizeof(line), "%d list(s) unfinished, %d finished\n", listed, finished);
    out += line;
}

template <typename Node> static void Allocations(std::string& out, const char* title, const Node* node)
{
    out += title;
    out += node == nullptr ? " none\n" : "\n";

    for (int i = 0; node != nullptr && i < 24; node = node->pNext, ++i)
        out += std::string("  ") + KindName((int) node->AllocationType) + " " + Narrow(node->ObjectNameW) + "\n";
}

static void Write(ID3D12Device* device)
{
    char line[160];
    SYSTEMTIME now {};
    GetLocalTime(&now);
    snprintf(line, sizeof(line), "GPU lost on %04u-%02u-%02u at %02u:%02u:%02u, reason 0x%08X\n", now.wYear, now.wMonth,
             now.wDay, now.wHour, now.wMinute, now.wSecond, (unsigned int) device->GetDeviceRemovedReason());
    std::string out = line;

    ID3D12DeviceRemovedExtendedData1* named = nullptr;
    ID3D12DeviceRemovedExtendedData* data = nullptr;
    unsigned long long address = 0;

    if (device->QueryInterface(IID_PPV_ARGS(&named)) == S_OK && named != nullptr)
    {
        D3D12_DRED_PAGE_FAULT_OUTPUT1 fault {};

        if (named->GetPageFaultAllocationOutput1(&fault) == S_OK && fault.PageFaultVA != 0)
        {
            address = fault.PageFaultVA;
            snprintf(line, sizeof(line), "Memory fault at 0x%llX\n", address);
            out += line;
            Allocations(out, "In use there:", fault.pHeadExistingAllocationNode);
            Allocations(out, "Freed there not long before:", fault.pHeadRecentFreedAllocationNode);
        }

        D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 crumbs {};

        if (named->GetAutoBreadcrumbsOutput1(&crumbs) == S_OK)
            Crumbs(out, crumbs.pHeadAutoBreadcrumbNode);

        named->Release();
    }
    else if (device->QueryInterface(IID_PPV_ARGS(&data)) == S_OK && data != nullptr)
    {
        D3D12_DRED_PAGE_FAULT_OUTPUT fault {};

        if (data->GetPageFaultAllocationOutput(&fault) == S_OK && fault.PageFaultVA != 0)
        {
            address = fault.PageFaultVA;
            snprintf(line, sizeof(line), "Memory fault at 0x%llX\n", address);
            out += line;
            Allocations(out, "In use there:", fault.pHeadExistingAllocationNode);
            Allocations(out, "Freed there not long before:", fault.pHeadRecentFreedAllocationNode);
        }

        D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT crumbs {};

        if (data->GetAutoBreadcrumbsOutput(&crumbs) == S_OK)
            Crumbs(out, crumbs.pHeadAutoBreadcrumbNode);

        data->Release();
    }
    else
    {
        out += "Windows recorded nothing.\n";
    }

    if (!g_on)
        out += "Not recorded this time. This game is recorded from its next launch on.\n";
    else if (address == 0)
        out += "No memory fault recorded.\n";

    const auto path = TracePath();

    if (path.empty())
        return;

    std::error_code error;
    std::filesystem::create_directories(path.parent_path(), error);
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file << out;
    std::ofstream(LostPath()) << "This game lost the GPU: CrashTrace is on for it. Delete this file to stop that.\n";
}

struct Watched
{
    ID3D12Device* device = nullptr;
    HANDLE lost = nullptr;
    ID3D12Fence* fence = nullptr;
};

static std::atomic<ID3D12Device*> g_watched = nullptr;

static DWORD WINAPI Wait(void* argument)
{
    auto* w = (Watched*) argument;

    // The game closing ends this thread with the rest.
    if (WaitForSingleObject(w->lost, INFINITE) == WAIT_OBJECT_0 && w->device->GetDeviceRemovedReason() != S_OK)
        Write(w->device);

    // The game can only start again once nobody holds the device that was lost.
    g_watched = nullptr;
    w->fence->Release();
    return 0;
}

void Watch(ID3D12Device* device)
{
    if (device == nullptr || g_watched.exchange(device) == device)
        return;

    // A fence no one ever signals: Windows completes every fence of a device that is lost. Kept until then.
    auto* w = new Watched { device, CreateEventW(nullptr, TRUE, FALSE, nullptr) };

    if (w->lost == nullptr || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&w->fence))) ||
        FAILED(w->fence->SetEventOnCompletion(~0ull, w->lost)))
        return;

    if (HANDLE thread = CreateThread(nullptr, 0, Wait, w, 0, nullptr); thread != nullptr)
        CloseHandle(thread);
}

std::string Last()
{
    std::ifstream in(TracePath(), std::ios::binary);

    if (!in)
        return {};

    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return text.substr(0, 16000);
}
} // namespace DlssNr::GpuTrace
