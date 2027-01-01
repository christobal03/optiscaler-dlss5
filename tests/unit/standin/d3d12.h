// The few words of Direct3D 12 that DlssNr_Made.h uses, for a compiler that has none of it.
#pragma once
#include <atomic>
#include <cstdint>

using HRESULT = long;
using UINT64 = uint64_t;
#define FAILED(x) ((x) < 0)
#define __uuidof(x) 0
enum DXGI_FORMAT { DXGI_FORMAT_UNKNOWN = 0, DXGI_FORMAT_R16G16B16A16_FLOAT = 10, DXGI_FORMAT_R16G16_FLOAT = 34 };
enum D3D12_RESOURCE_STATES { D3D12_RESOURCE_STATE_UNORDERED_ACCESS = 8, D3D12_RESOURCE_STATE_COPY_DEST = 0x400 };
enum { D3D12_HEAP_TYPE_DEFAULT = 1, D3D12_HEAP_FLAG_NONE = 0, D3D12_RESOURCE_DIMENSION_TEXTURE2D = 3, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS = 4 };
struct D3D12_HEAP_PROPERTIES { int Type; };
struct D3D12_RESOURCE_DESC { int Dimension; UINT64 Width; unsigned int Height; unsigned short DepthOrArraySize, MipLevels; DXGI_FORMAT Format; struct { unsigned int Count; } SampleDesc; int Flags; };
inline std::atomic<int> g_made = 0, g_alive = 0;
inline std::atomic<bool> g_fail = false;
struct IUnknown { virtual ~IUnknown() = default; std::atomic<int> refs = 1; int AddRef() { return ++refs; } virtual int Release() { const int left = --refs; if (left == 0) delete this; return left; } };
struct ID3D12Resource : IUnknown { ID3D12Resource() { ++g_made, ++g_alive; } ~ID3D12Resource() override { --g_alive; } };
struct ID3D12Device : IUnknown
{
    int Release() override { return --refs; }
    HRESULT CreateCommittedResource(const D3D12_HEAP_PROPERTIES*, int, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES, const void*, int, void** out)
    {
        if (g_fail)
            return -1;

        *out = new ID3D12Resource;
        return 0;
    }
};
