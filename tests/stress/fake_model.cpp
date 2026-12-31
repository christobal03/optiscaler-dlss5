// Stands in for the model (nvngx.dll_dlssnr.dll and what it loads): the same functions, an answer that is the picture it was
// given, and a close look at everything it is handed. What a real one could not say -- a feature made on another device, a
// size that is not its own, one that has been let go -- is written to faults.txt.
#include "block.h"
#include <d3d12.h>
#include <atomic>
#include <set>

namespace
{
struct Feature
{
    unsigned int magic = 0x4D4F444C;
    ID3D12Device* device = nullptr;
    unsigned int width = 0, height = 0;
    ID3D12Resource* weights = nullptr; // the video memory a pass takes
    unsigned long long usedAt = 0; // the game's frame it last ran on
};

std::set<Feature*> g_alive;
std::mutex g_mutex;
std::atomic<int> g_created = 0, g_released = 0, g_ran = 0;
size_t g_most = 0;
unsigned long long g_frame = 0, g_done = 0; // the game's, given by stress_frame: the one being recorded, the last the GPU has finished

void Move(ID3D12GraphicsCommandList* list, ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
    D3D12_RESOURCE_BARRIER b {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter = to;
    list->ResourceBarrier(1, &b);
}

ID3D12Device* DeviceOf(ID3D12DeviceChild* child)
{
    ID3D12Device* device = nullptr;
    child->GetDevice(__uuidof(ID3D12Device), (void**) &device);

    if (device != nullptr)
        device->Release();

    return device;
}

int Setting(const char* name, int otherwise)
{
    char text[32];
    return GetEnvironmentVariableA(name, text, sizeof(text)) > 0 ? atoi(text) : otherwise;
}
} // namespace

#define API extern "C" __declspec(dllexport)

API int dlssnr_call_last_init = 1;
API int dlssnr_call_last_create = 1;

API void* dlssnr_call_create(const wchar_t*, const wchar_t*, ID3D12Device* device, ID3D12GraphicsCommandList* list, Block* block,
                             unsigned int width, unsigned int height, int, float, int, float, float, float, int, int)
{
    std::lock_guard<std::mutex> lock(g_mutex);

    if (block == nullptr || device == nullptr || list == nullptr || width == 0 || height == 0)
    {
        Fault("create: nothing to make it of (%ux%u)", width, height);
        return nullptr;
    }

    // As if the video memory were full: after so many.
    if (const int most = Setting("MODEL_MOST", 0); most > 0 && (int) g_alive.size() >= most)
    {
        dlssnr_call_last_create = (int) 0xBAD00008; // out of GPU memory
        return nullptr;
    }

    if (const int fails = Setting("MODEL_FAILS_AT", 0); fails > 0 && g_created + 1 == fails)
    {
        ++g_created;
        dlssnr_call_last_create = (int) 0xBAD00001;
        return nullptr;
    }

    block->SetUInt("DLSSNR.Width", width);

    auto* f = new Feature;
    f->device = device, f->width = width, f->height = height;

    if (DeviceOf(list) != device)
        Fault("create: the command list is of another device");

    D3D12_HEAP_PROPERTIES heap {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d {};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = 1 << 20, d.Height = 1, d.DepthOrArraySize = 1, d.MipLevels = 1, d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource),
                                    (void**) &f->weights);
    g_alive.insert(f);
    g_most = g_alive.size() > g_most ? g_alive.size() : g_most;
    ++g_created;
    dlssnr_call_last_create = 1;
    return f;
}

static int Evaluate(ID3D12GraphicsCommandList* list, void* feature, Block* block, ID3D12Resource* colour, ID3D12Resource* depth,
                    ID3D12Resource* motion, ID3D12Resource* output, unsigned int width, unsigned int height, unsigned int guideWidth,
                    unsigned int guideHeight)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    auto* f = (Feature*) feature;

    if (!g_alive.contains(f))
    {
        Fault("evaluate: a model that is not there (%p)", feature);
        return (int) 0xBAD00005;
    }

    if (list == nullptr || colour == nullptr || depth == nullptr || motion == nullptr || output == nullptr)
    {
        Fault("evaluate: a picture is missing (%p %p %p %p)", (void*) colour, (void*) depth, (void*) motion, (void*) output);
        return (int) 0xBAD00005;
    }

    block->SetUInt("DLSSNR.Width", width);
    const auto cd = colour->GetDesc(), od = output->GetDesc(), dd = depth->GetDesc(), md = motion->GetDesc();
    int wrong = 0;

    for (ID3D12DeviceChild* child : { (ID3D12DeviceChild*) list, (ID3D12DeviceChild*) colour, (ID3D12DeviceChild*) depth,
                                      (ID3D12DeviceChild*) motion, (ID3D12DeviceChild*) output })
        if (DeviceOf(child) != f->device)
            ++wrong;

    if (wrong != 0)
        Fault("evaluate: %d of 5 are of another device than the model", wrong);

    if (f->width != width || f->height != height)
        Fault("evaluate: asked for %ux%u of a model made for %ux%u", width, height, f->width, f->height);

    if (cd.Width < width || cd.Height < height || od.Width < width || od.Height < height)
        Fault("evaluate: %ux%u read of a picture of %llux%u, written to one of %llux%u", width, height, cd.Width, cd.Height, od.Width, od.Height);

    if (dd.Width < guideWidth || dd.Height < guideHeight || md.Width == 0)
        Fault("evaluate: guides of %ux%u in a texture of %llux%u", guideWidth, guideHeight, dd.Width, dd.Height);

    if (wrong != 0 || cd.Width < width || cd.Height < height || od.Width < width || od.Height < height)
        return (int) 0xBAD00005;

    ++g_ran;
    f->usedAt = g_frame;

    if (cd.Format != od.Format)
    {
        Fault("evaluate: formats %d and %d", (int) cd.Format, (int) od.Format);
        return 1;
    }

    Move(list, colour, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Move(list, output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION from {}, to {};
    from.pResource = colour, from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    to.pResource = output, to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    // MODEL_SHIFTS: the picture a few pixels further left, for something brighter and something darker at every edge.
    static const unsigned int shift = getenv("MODEL_SHIFTS") ? (unsigned int) atoi(getenv("MODEL_SHIFTS")) : 0;
    const D3D12_BOX box { shift < width ? shift : 0, 0, 0, width, height, 1 };
    list->CopyTextureRegion(&to, 0, 0, 0, &from, &box);
    Move(list, colour, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Move(list, output, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    return 1;
}

API int dlssnr_call_evaluate(ID3D12GraphicsCommandList* list, void* feature, Block* block, ID3D12Resource* colour, ID3D12Resource* depth,
                             ID3D12Resource* motion, ID3D12Resource* output, unsigned int width, unsigned int height,
                             unsigned int guideWidth, unsigned int guideHeight, int, int, float, int, float, float, float, int, float mvX,
                             float mvY)
{
    if (!(mvX == mvX) || !(mvY == mvY))
        Fault("evaluate: the motion's scale is not a number");

    return Evaluate(list, feature, block, colour, depth, motion, output, width, height, guideWidth, guideHeight);
}

API int dlssnr_call_evaluate_rect(ID3D12GraphicsCommandList* list, void* feature, Block* block, ID3D12Resource* colour, ID3D12Resource* depth,
                                  ID3D12Resource* motion, ID3D12Resource* output, unsigned int width, unsigned int height,
                                  unsigned int guideWidth, unsigned int guideHeight, int, int, float, int, float, float, float, int, float,
                                  float, unsigned int, unsigned int, unsigned int, unsigned int, unsigned int, unsigned int)
{
    return Evaluate(list, feature, block, colour, depth, motion, output, width, height, guideWidth, guideHeight);
}

API void dlssnr_call_release(void* feature)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    auto* f = (Feature*) feature;

    if (g_alive.erase(f) == 0)
    {
        Fault("release: a model that is not there (%p)", feature);
        return;
    }

    if (f->usedAt > g_done)
        Fault("release: a model used on frame %llu, and the GPU is at %llu", f->usedAt, g_done);

    if (f->weights != nullptr)
        f->weights->Release();

    ++g_released;
    delete f;
}

API void dlssnr_call_set_float_slot(int) {}

API void dlssnr_call_probe_float(Block* block, const char* name, float value, int slot)
{
    if (slot == 6)
        block->SetFloat(name, value);
}

// For the test itself.
API void stress_frame(unsigned long long recording, unsigned long long done)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_frame = recording, g_done = done;
}

API void stress_model(int* created, int* released, int* ran, int* most)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    *created = g_created, *released = g_released, *ran = g_ran, *most = (int) g_most;
}

BOOL WINAPI DllMain(HINSTANCE, DWORD, LPVOID) { return TRUE; }
