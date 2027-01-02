// Stands in for the model (nvngx.dll_dlssnr.dll and what it loads): the same functions, an answer that is the picture it was
// given, and a close look at everything it is handed. What a real one could not say -- a feature made on another device, a
// size that is not its own, one that has been let go -- is written to faults.txt.
#include "block.h"
#include <d3d12.h>
#include <atomic>
#include <set>
#include "../../OptiScaler/dlssnr/DlssNr_Sizes.h"

namespace
{
struct Feature
{
    unsigned int magic = 0x4D4F444C;
    ID3D12Device* device = nullptr;
    unsigned int width = 0, height = 0;
    unsigned int atW = 0, atH = 0; // what it last worked at
    int forgot = 0; // runs in a row that were told to forget
    ID3D12Resource* weights = nullptr; // the video memory a pass takes
    ID3D12Resource* upload = nullptr;
    unsigned long long usedAt = 0; // the game's frame it last ran on
    int number = 0, runs = 0;
    bool sick = false;
    ID3D12Resource* green = nullptr;
};

std::set<Feature*> g_alive;
std::mutex g_mutex;
std::atomic<int> g_created = 0, g_released = 0, g_ran = 0, g_resized = 0;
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

    // As the real one takes its own: a large buffer, and one of the same size to fill it from (DlssNr_Weights.h).
    if (Setting("MODEL_WEIGHTS", 0) != 0)
    {
        if (f->weights != nullptr)
            f->weights->Release(), f->weights = nullptr;

        d.Width = 40ull << 20;
        device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), (void**) &f->weights);
        heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        d.Flags = D3D12_RESOURCE_FLAG_NONE;
        device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, __uuidof(ID3D12Resource), (void**) &f->upload);

        if (f->weights != nullptr && f->upload != nullptr)
        {
            Move(list, f->weights, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            list->CopyBufferRegion(f->weights, 0, f->upload, 0, d.Width);
            Move(list, f->weights, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }

        static std::set<ID3D12Resource*> kinds;
        kinds.insert(f->weights);
        printf("weights: %zu of them for %llu models\n", kinds.size(), (unsigned long long) g_created + 1);
    }

    g_alive.insert(f);
    g_most = g_alive.size() > g_most ? g_alive.size() : g_most;
    f->number = ++g_created;
    dlssnr_call_last_create = 1;
    return f;
}

static int Evaluate(ID3D12GraphicsCommandList* list, void* feature, Block* block, ID3D12Resource* colour, ID3D12Resource* depth,
                    ID3D12Resource* motion, ID3D12Resource* output, unsigned int width, unsigned int height, unsigned int guideWidth,
                    unsigned int guideHeight, bool reset)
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

    // A smaller picture is one it can work at, as the real one does, if it is told to forget what it remembers of the other.
    if ((f->width != width || f->height != height) && !DlssNrSizes::Holds({ f->width, f->height }, { width, height }))
        Fault("evaluate: asked for %ux%u of a model made for %ux%u", width, height, f->width, f->height);

    if (f->atW != 0 && (f->atW != width || f->atH != height))
    {
        ++g_resized;

        // MODEL_REFUSES_SIZE: as one that cannot.
        if (getenv("MODEL_REFUSES_SIZE") != nullptr)
            return (int) 0xBAD00005;

        if (!reset)
            Fault("evaluate: from %ux%u to %ux%u without being told to forget", f->atW, f->atH, width, height);
    }

    f->atW = width, f->atH = height;

    // Told on every run to forget what came before: it never settles, and the picture shimmers.
    f->forgot = reset ? f->forgot + 1 : 0;

    if (f->forgot == 12)
        Fault("evaluate: told to forget 12 times in a row, at %ux%u", width, height);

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

    // MODEL_SICK=from,runs,cure,models: from that model on, for that many models, its picture turns green after so many runs. cure 1: until it
    // is told to forget, 0: for good.
    static int from1 = 0, after1 = 0, cure1 = 0, models1 = 0;
    static const bool sicken = getenv("MODEL_SICK") != nullptr && sscanf(getenv("MODEL_SICK"), "%d,%d,%d,%d", &from1, &after1, &cure1, &models1) == 4;

    if (sicken && f->number >= from1 && f->number < from1 + models1)
    {
        if (++f->runs == after1)
            f->sick = true;
        else if (reset && cure1 != 0)
            f->sick = false;
    }

    if (f->sick && od.Format == DXGI_FORMAT_R16G16B16A16_FLOAT)
    {
        const UINT64 pitch = (width * 8ull + 255) & ~255ull;

        if (f->green == nullptr)
        {
            D3D12_HEAP_PROPERTIES up {};
            up.Type = D3D12_HEAP_TYPE_UPLOAD;
            D3D12_RESOURCE_DESC b {};
            b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            b.Width = pitch * height, b.Height = 1, b.DepthOrArraySize = 1, b.MipLevels = 1, b.SampleDesc.Count = 1;
            b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            unsigned char* data = nullptr;

            if (SUCCEEDED(f->device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, __uuidof(ID3D12Resource), (void**) &f->green)) &&
                SUCCEEDED(f->green->Map(0, nullptr, (void**) &data)))
            {
                static const unsigned short texel[4] = { 0x2C00, 0x3800, 0x2C00, 0x3C00 }; // green

                for (unsigned int y = 0; y < height; ++y)
                    for (unsigned int x = 0; x < width; ++x)
                        memcpy(data + y * pitch + x * 8, texel, 8);

                f->green->Unmap(0, nullptr);
            }
        }

        Move(list, output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TEXTURE_COPY_LOCATION g {}, o {};
        g.pResource = f->green, g.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        g.PlacedFootprint.Footprint = { od.Format, width, height, 1, (UINT) pitch };
        o.pResource = output, o.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        list->CopyTextureRegion(&o, 0, 0, 0, &g, nullptr);
        Move(list, output, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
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
                             unsigned int guideWidth, unsigned int guideHeight, int, int reset, float, int, float, float, float, int, float mvX,
                             float mvY)
{
    if (!(mvX == mvX) || !(mvY == mvY))
        Fault("evaluate: the motion's scale is not a number");

    return Evaluate(list, feature, block, colour, depth, motion, output, width, height, guideWidth, guideHeight, reset != 0);
}

API int dlssnr_call_evaluate_rect(ID3D12GraphicsCommandList* list, void* feature, Block* block, ID3D12Resource* colour, ID3D12Resource* depth,
                                  ID3D12Resource* motion, ID3D12Resource* output, unsigned int width, unsigned int height,
                                  unsigned int guideWidth, unsigned int guideHeight, int, int reset, float, int, float, float, float, int, float,
                                  float, unsigned int, unsigned int, unsigned int, unsigned int, unsigned int, unsigned int)
{
    return Evaluate(list, feature, block, colour, depth, motion, output, width, height, guideWidth, guideHeight, reset != 0);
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

    if (f->upload != nullptr)
        f->upload->Release();

    if (f->green != nullptr)
        f->green->Release();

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
