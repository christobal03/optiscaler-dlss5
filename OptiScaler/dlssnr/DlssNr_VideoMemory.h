#pragma once

// What Windows gives this game of the video memory, and what the game has taken of it. Above what it is given, Windows moves some of it
// into the computer's memory, where the GPU reads it slowly. Asked of the kernel, as DXGI does: nothing of the game's own is in between.

#include <windows.h>

#include <SysUtils.h>

#include <vector>

namespace DlssNr
{
struct VideoMemoryUse
{
    double given = 0.0;   // GB; 0 when it is not known
    double taken = 0.0;   // on the card
    double outside = 0.0; // in the computer's memory: what is always there, and what did not fit
};

class VideoMemory
{
  public:
    VideoMemoryUse Read()
    {
        if (!_tried)
            Init();

        VideoMemoryUse best;

        if (_query == nullptr)
            return best;

        constexpr double gb = 1024.0 * 1024.0 * 1024.0;

        // The card this game has most on.
        for (const D3DKMT_HANDLE adapter : _adapters)
        {
            D3DKMT_QUERYVIDEOMEMORYINFO q {};
            q.hAdapter = adapter;
            q.MemorySegmentGroup = D3DKMT_MEMORY_SEGMENT_GROUP_LOCAL;

            if (_query(&q) < 0 || q.Budget == 0 || (double) q.CurrentUsage / gb < best.taken)
                continue;

            VideoMemoryUse use;
            use.given = (double) q.Budget / gb, use.taken = (double) q.CurrentUsage / gb;
            q = {};
            q.hAdapter = adapter;
            q.MemorySegmentGroup = D3DKMT_MEMORY_SEGMENT_GROUP_NON_LOCAL;

            if (_query(&q) >= 0)
                use.outside = (double) q.CurrentUsage / gb;

            best = use;
        }

        return best;
    }

  private:
    void Init()
    {
        _tried = true;
        const HMODULE gdi = LoadLibraryExW(L"gdi32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);

        if (gdi == nullptr)
            return;

        using Enum = decltype(&D3DKMTEnumAdapters2);
        const auto list = reinterpret_cast<Enum>((void*) GetProcAddress(gdi, "D3DKMTEnumAdapters2"));
        const auto query = reinterpret_cast<Query>((void*) GetProcAddress(gdi, "D3DKMTQueryVideoMemoryInfo"));

        if (list == nullptr || query == nullptr)
            return;

        D3DKMT_ENUMADAPTERS2 all {};

        if (list(&all) < 0 || all.NumAdapters == 0)
            return;

        std::vector<D3DKMT_ADAPTERINFO> infos(all.NumAdapters);
        all.pAdapters = infos.data();

        if (list(&all) < 0)
            return;

        for (ULONG i = 0; i < all.NumAdapters && i < infos.size(); ++i)
            _adapters.push_back(infos[i].hAdapter);

        _query = query;
    }

    using Query = decltype(&D3DKMTQueryVideoMemoryInfo);
    bool _tried = false;
    Query _query = nullptr;
    std::vector<D3DKMT_HANDLE> _adapters; // of the process, until it ends
};
} // namespace DlssNr
