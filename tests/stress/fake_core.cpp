// Stands in for NVIDIA's _nvngx.dll: hands out parameter blocks, and takes them back when it is shut down, as the real one
// does. A block written to after that is a fault.
#include "block.h"
#include <cstdarg>
#include <vector>

namespace
{
std::vector<Block*> g_blocks;
int g_inits = 0;

int Init() { return ++g_inits, 1; }

int Give(Block** out)
{
    if (g_inits == 0 || out == nullptr)
        return (int) 0xBAD00007; // not initialised

    *out = new Block;
    g_blocks.push_back(*out);
    return 1;
}
} // namespace

#define API extern "C" __declspec(dllexport) int

API NVSDK_NGX_D3D12_Init(unsigned long long, const wchar_t*, void*, int) { return Init(); }
API NVSDK_NGX_D3D12_Init_Ext(unsigned long long, const wchar_t*, void*, int, const void*) { return Init(); }
API NVSDK_NGX_D3D12_Init_ProjectID(const char*, int, const char*, const wchar_t*, void*, int, const void*) { return Init(); }
API NVSDK_NGX_D3D12_GetParameters(Block** out) { return Give(out); }
API NVSDK_NGX_D3D12_AllocateParameters(Block** out) { return Give(out); }
API NVSDK_NGX_D3D12_GetCapabilityParameters(Block** out) { return Give(out); }
API NVSDK_NGX_D3D12_DestroyParameters(Block* block) { std::erase(g_blocks, block); delete block; return 1; }

API NVSDK_NGX_D3D12_Shutdown()
{
    // Spoiled, not only forgotten: whoever still writes to a block falls over here rather than on somebody's PC.
    for (Block* block : g_blocks)
        memset((void*) block, 0xDD, sizeof(void*));

    g_blocks.clear();
    g_inits = 0;
    return 1;
}

API NVSDK_NGX_D3D12_Shutdown1(void*, unsigned int* left)
{
    if (left != nullptr)
        *left = 0;

    return NVSDK_NGX_D3D12_Shutdown();
}

API NVSDK_NGX_D3D12_GetScratchBufferSize(int, const void*, size_t* size) { *size = 1024; return 1; }
API NVSDK_NGX_D3D12_CreateFeature(void*, int, void*, void**) { return (int) 0xBAD00001; }
API NVSDK_NGX_D3D12_EvaluateFeature(void*, const void*, void*, void*) { return (int) 0xBAD00001; }
API NVSDK_NGX_D3D12_ReleaseFeature(void*) { return 1; }

BOOL WINAPI DllMain(HINSTANCE, DWORD, LPVOID) { return TRUE; }
