// A small game for tests/stress: DirectX 12, a window, and DLSS asked for as a game asks for it. OptiScaler answers, with
// fake_core.cpp and fake_model.cpp in NVIDIA's place, so that everything of ours runs, on any PC.
//
//   game.exe <frames> [frame:what[:value],...]
//   game.exe alike <one.raw> <two.raw>          the pictures two runs ended with
//
//   size:WxH      another output size, everything made again       feature       DLSS let go and made again
//   drag:N        another size on each of the next N frames        ngx           NGX shut down and started again
//   resized:N     the same, without DLSS being made again          device        another device, everything made again
//   two:0|1       two views a frame, of two sizes                  lost          the GPU is lost first
//   pause:MS      nothing for a while                              full:0|1      full screen
//   set:K=V;K=V   settings of DLSS 5, while it runs                depth:FORMAT  another depth format
//   output:FORMAT another output format                            still:0|1     nothing moves
//   split:0|1     two views a frame, of the same size
//   again:N       another size every N frames, from here on
//   chains        a second swap chain is made and let go           reset         the game asks for a fresh start
#include "block.h"
#include <d3d12.h>
#include <d3dcompiler.h>
#include <d3d12sdklayers.h>
#include <dxgi1_6.h>
#include <mmsystem.h>
#include <psapi.h>
#include <algorithm>
#include <cmath>
#include <vector>

#ifdef STRESS_AGILITY
// Microsoft's own check of every call, from the folder beside it.
extern "C" __declspec(dllexport) extern const UINT D3D12SDKVersion = STRESS_AGILITY;
extern "C" __declspec(dllexport) extern const char* D3D12SDKPath = ".\\D3D12\\";
#endif

namespace
{
constexpr unsigned int kInFlight = 3, kPattern = 4096;

using PFN_Init = int (*)(const char*, int, const char*, const wchar_t*, ID3D12Device*, int, const void*);
using PFN_Give = int (*)(Block**);
using PFN_Create = int (*)(ID3D12GraphicsCommandList*, int, Block*, void**);
using PFN_Evaluate = int (*)(ID3D12GraphicsCommandList*, const void*, Block*, void*);
using PFN_Release = int (*)(void*);
using PFN_Shutdown = int (*)(ID3D12Device*);

PFN_Init g_init;
PFN_Give g_give;
PFN_Create g_create;
PFN_Evaluate g_evaluate;
PFN_Release g_release;
PFN_Shutdown g_shutdown;
void (*g_modelFrame)(unsigned long long, unsigned long long);
void (*g_modelRead)(int*, int*, int*, int*);

HWND g_window;
IDXGIFactory4* g_factory;
bool g_debug;
int g_bad = 0;

void Bad(const char* what, HRESULT result)
{
    ++g_bad;
    printf("BAD: %s 0x%08lX\n", what, (unsigned long) result);
    fflush(stdout);
}

#define OK(x) do { if (const HRESULT r_ = (x); FAILED(r_)) Bad(#x, r_); } while (0)

template <typename T> void LetGo(T*& p)
{
    if (p != nullptr)
        p->Release();

    p = nullptr;
}

DXGI_FORMAT DepthView(DXGI_FORMAT f)
{
    return f == DXGI_FORMAT_R32G8X24_TYPELESS ? DXGI_FORMAT_D32_FLOAT_S8X24_UINT
           : f == DXGI_FORMAT_R24G8_TYPELESS  ? DXGI_FORMAT_D24_UNORM_S8_UINT
           : f == DXGI_FORMAT_R16_TYPELESS    ? DXGI_FORMAT_D16_UNORM
           : f == DXGI_FORMAT_R32_TYPELESS    ? DXGI_FORMAT_D32_FLOAT
                                              : f;
}

struct View
{
    unsigned int width = 0, height = 0;
    ID3D12Resource *colour = nullptr, *depth = nullptr, *motion = nullptr, *output = nullptr;
    ID3D12DescriptorHeap *rtv = nullptr, *dsv = nullptr;
    void* feature = nullptr;
    Block* block = nullptr;
    bool fresh = true;
};

struct Game
{
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* alloc[kInFlight] {};
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    HANDLE done = nullptr;
    IDXGISwapChain3* chain = nullptr;
    ID3D12Resource *pattern = nullptr, *back = nullptr;
    unsigned long long frame = 0; // the one being recorded, from 1
    unsigned int width = 640, height = 360;
    float render = 1.0f;
    DXGI_FORMAT depthFormat = DXGI_FORMAT_D32_FLOAT, outputFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
    View views[2];
    bool two = false, split = false, still = false, reset = false, full = false;
    int x = 0;
};

Game g;

ID3D12Resource* Texture(DXGI_FORMAT format, unsigned int w, unsigned int h, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state,
                        const D3D12_CLEAR_VALUE* clear = nullptr)
{
    D3D12_HEAP_PROPERTIES heap {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d {};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w, d.Height = h, d.DepthOrArraySize = 1, d.MipLevels = 1, d.Format = format, d.SampleDesc.Count = 1, d.Flags = flags;
    ID3D12Resource* r = nullptr;
    OK(g.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, state, clear, IID_PPV_ARGS(&r)));
    return r;
}

void Move(ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
    D3D12_RESOURCE_BARRIER b {};
    b.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to };
    g.list->ResourceBarrier(1, &b);
}

void WaitFor(unsigned long long value)
{
    if (g.fence == nullptr || g.fence->GetCompletedValue() >= value)
        return;

    g.fence->SetEventOnCompletion(value, g.done);

    if (WaitForSingleObject(g.done, 60000) != WAIT_OBJECT_0)
        Bad("the GPU does not answer", E_FAIL);
}

void WaitAll()
{
    if (g.queue == nullptr)
        return;

    g.queue->Signal(g.fence, g.frame);
    WaitFor(g.frame);
    ++g.frame;
}

void Record()
{
    WaitFor(g.frame > kInFlight ? g.frame - kInFlight : 0);
    auto* alloc = g.alloc[g.frame % kInFlight];
    OK(alloc->Reset());
    OK(g.list->Reset(alloc, nullptr));

    if (const HMODULE model = GetModuleHandleA("nvngx.dll_dlssnr.dll"); g_modelFrame == nullptr && model != nullptr)
    {
        g_modelFrame = (decltype(g_modelFrame)) (void*) GetProcAddress(model, "stress_frame");
        g_modelRead = (decltype(g_modelRead)) (void*) GetProcAddress(model, "stress_model");
    }

    if (g_modelFrame != nullptr)
        g_modelFrame(g.frame, g.fence->GetCompletedValue());
}

void Submit()
{
    OK(g.list->Close());
    ID3D12CommandList* lists[] = { g.list };
    g.queue->ExecuteCommandLists(1, lists);
    g.queue->Signal(g.fence, g.frame++);
}

void DropFeature(View& v)
{
    if (v.feature != nullptr)
        g_release(v.feature);

    v.feature = nullptr;
}

void DropView(View& v)
{
    DropFeature(v);
    LetGo(v.colour), LetGo(v.depth), LetGo(v.motion), LetGo(v.output), LetGo(v.rtv), LetGo(v.dsv);
}

void MakeTextures(View& v, unsigned int w, unsigned int h)
{
    LetGo(v.colour), LetGo(v.depth), LetGo(v.motion), LetGo(v.output), LetGo(v.rtv), LetGo(v.dsv);
    v.width = w, v.height = h;
    const auto rw = std::max(8u, (unsigned int) (w * g.render)), rh = std::max(8u, (unsigned int) (h * g.render));
    constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    v.colour = Texture(DXGI_FORMAT_R16G16B16A16_FLOAT, rw, rh, D3D12_RESOURCE_FLAG_NONE, read);
    D3D12_CLEAR_VALUE far_ {};
    far_.Format = DepthView(g.depthFormat);
    v.depth = Texture(g.depthFormat, rw, rh, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, read, &far_);
    v.motion = Texture(DXGI_FORMAT_R16G16_FLOAT, rw, rh, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, read);
    v.output = Texture(g.outputFormat, w, h, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    D3D12_DESCRIPTOR_HEAP_DESC hd {};
    hd.NumDescriptors = 1, hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    OK(g.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&v.rtv)));
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    OK(g.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&v.dsv)));
    g.device->CreateRenderTargetView(v.motion, nullptr, v.rtv->GetCPUDescriptorHandleForHeapStart());
    D3D12_DEPTH_STENCIL_VIEW_DESC dv {};
    dv.Format = DepthView(g.depthFormat), dv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    g.device->CreateDepthStencilView(v.depth, &dv, v.dsv->GetCPUDescriptorHandleForHeapStart());
    v.fresh = true;
}

void MakeFeature(View& v)
{
    if (v.block == nullptr && g_give(&v.block) != 1)
        return Bad("no parameters", E_FAIL);

    v.block->SetUInt("Width", (unsigned int) v.colour->GetDesc().Width);
    v.block->SetUInt("Height", v.colour->GetDesc().Height);
    v.block->SetUInt("OutWidth", v.width);
    v.block->SetUInt("OutHeight", v.height);
    v.block->SetInt("PerfQualityValue", g.render >= 1.0f ? 5 : 1);
    v.block->SetInt("DLSS.Feature.Create.Flags", (g.outputFormat == DXGI_FORMAT_R8G8B8A8_UNORM ? 0 : 1) | 8); // linear HDR, reversed depth
    v.block->SetUInt("CreationNodeMask", 1);
    v.block->SetUInt("VisibilityNodeMask", 1);

    if (const int r = g_create(g.list, 1, v.block, &v.feature); r != 1 || v.feature == nullptr)
        Bad("DLSS could not be made", r);

    v.fresh = true;
}

void MakePattern()
{
    // A picture with edges, gradients and small detail, larger than any view: the view slides over it.
    constexpr unsigned int row = kPattern * 8;
    D3D12_HEAP_PROPERTIES heap {};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC d {};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, d.Width = (UINT64) row * kPattern / 2;
    d.Height = d.DepthOrArraySize = d.MipLevels = 1, d.SampleDesc.Count = 1, d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* up = nullptr;
    OK(g.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&up)));
    unsigned short* p = nullptr;

    if (up == nullptr || FAILED(up->Map(0, nullptr, (void**) &p)))
        return Bad("no pattern", E_FAIL);

    auto half = [](float v)
    {
        unsigned int b;
        memcpy(&b, &v, 4);
        return v < 6.2e-5f ? (unsigned short) 0 : (unsigned short) ((b >> 13) - 0x1C000);
    };

    for (unsigned int y = 0; y < kPattern / 2; ++y)
        for (unsigned int x = 0; x < kPattern; ++x, p += 4)
        {
            const float box = ((x / 48) ^ (y / 48)) & 1 ? 0.55f : 0.12f, fine = 0.05f * (float) ((x * 7 + y * 13) % 5);
            p[0] = half(box + fine), p[1] = half(box * (0.4f + 0.6f * (float) (x % 700) / 700.0f)), p[2] = half(0.3f * (float) (y % 400) / 400.0f + fine);
            p[3] = half(1.0f);
        }

    up->Unmap(0, nullptr);
    g.pattern = Texture(DXGI_FORMAT_R16G16B16A16_FLOAT, kPattern, kPattern / 2, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    Record();
    D3D12_TEXTURE_COPY_LOCATION from {}, to {};
    from.pResource = up, from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    from.PlacedFootprint.Footprint = { DXGI_FORMAT_R16G16B16A16_FLOAT, kPattern, kPattern / 2, 1, row };
    to.pResource = g.pattern, to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    g.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    Move(g.pattern, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Submit();
    WaitAll();
    up->Release();
}

IDXGISwapChain3* MakeChain(HWND window, unsigned int w, unsigned int h)
{
    DXGI_SWAP_CHAIN_DESC1 sd {};
    sd.Width = w, sd.Height = h, sd.Format = DXGI_FORMAT_R10G10B10A2_UNORM, sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, sd.BufferCount = 3, sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    IDXGISwapChain1* one = nullptr;
    IDXGISwapChain3* three = nullptr;
    OK(g_factory->CreateSwapChainForHwnd(g.queue, window, &sd, nullptr, nullptr, &one));

    if (one != nullptr)
        one->QueryInterface(IID_PPV_ARGS(&three)), one->Release();

    return three;
}

bool Start()
{
    g = Game { .width = g.width, .height = g.height, .render = g.render, .depthFormat = g.depthFormat, .outputFormat = g.outputFormat, .two = g.two, .still = g.still };
    IDXGIAdapter* warp = nullptr;

    if (getenv("STRESS_WARP") != nullptr)
        g_factory->EnumWarpAdapter(IID_PPV_ARGS(&warp));

    if (const HRESULT r = D3D12CreateDevice(warp, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&g.device)); FAILED(r))
        return printf("no device, 0x%08lX\n", (unsigned long) r), false;

    if (warp != nullptr)
        warp->Release();

    printf("device %p, 0x%08lX\n", (void*) g.device, (unsigned long) g.device->GetDeviceRemovedReason());

    D3D12_COMMAND_QUEUE_DESC qd {};
    OK(g.device->CreateCommandQueue(&qd, IID_PPV_ARGS(&g.queue)));

    for (auto*& a : g.alloc)
        OK(g.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)));

    OK(g.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g.alloc[0], nullptr, IID_PPV_ARGS(&g.list)));
    g.list->Close();
    OK(g.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.fence)));
    g.done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g.frame = 1;
    g.chain = MakeChain(g_window, g.width, g.height);
    MakePattern();

    if (const int r = g_init("a0f57b54-1daf-4934-90ae-c4035c19df04", 0, "1.0", L".", g.device, 0x15, nullptr); r != 1)
        Bad("NGX would not start", r);

    return g.chain != nullptr;
}

void Said()
{
    ID3D12InfoQueue* said = nullptr;

    if (!g_debug || g.device == nullptr || FAILED(g.device->QueryInterface(IID_PPV_ARGS(&said))))
        return;

    static int shown = 0;

    for (UINT64 i = 0; i < said->GetNumStoredMessages(); ++i)
    {
        SIZE_T size = 0;
        said->GetMessage(i, nullptr, &size);
        std::vector<char> room(size);
        auto* m = (D3D12_MESSAGE*) room.data();

        if (FAILED(said->GetMessage(i, m, &size)) || m->Severity > D3D12_MESSAGE_SEVERITY_ERROR)
            continue;

        ++g_bad;

        if (shown++ < 60)
            printf("DEBUG LAYER, frame %llu: [%d] %.700s\n", g.frame, (int) m->ID, m->pDescription);
    }

    said->ClearStoredMessages();
    said->Release();
}

// What is still there of a device that is being let go, by kind and name.
void Holders()
{
    ID3D12InfoQueue* said = nullptr;

    if (FAILED(g.device->QueryInterface(IID_PPV_ARGS(&said))))
        return;

    std::map<std::string, int> kinds;

    for (UINT64 i = 0; i < said->GetNumStoredMessages(); ++i)
    {
        SIZE_T size = 0;
        said->GetMessage(i, nullptr, &size);
        std::vector<char> room(size);
        auto* m = (D3D12_MESSAGE*) room.data();

        if (FAILED(said->GetMessage(i, m, &size)) || strstr(m->pDescription, "Live ") == nullptr)
            continue;

        std::string kind = m->pDescription;

        for (size_t at = kind.find("0x"); at != std::string::npos; at = kind.find("0x"))
            kind.erase(at, kind.find_first_of(" ,'", at) - at);

        if (kind.find("Refcount: 0") == std::string::npos || kind.find("IntRef: 0") == std::string::npos)
            ++kinds[kind.substr(0, 110)];
    }

    int shown = 0;

    for (const auto& [kind, n] : kinds)
        if (shown++ < 60)
            printf("  still there, %d times: %s\n", n, kind.c_str());

    said->ClearStoredMessages();
    said->Release();
}

void Stop(bool lost)
{
    if (!lost)
        WaitAll();

    for (View& v : g.views)
        DropView(v);

    if (const int r = g_shutdown(g.device); r != 1)
        Bad("NGX would not stop", r);

    if (g.full)
        g.chain->SetFullscreenState(FALSE, nullptr);

    Said();
    LetGo(g.back), LetGo(g.pattern), LetGo(g.chain), LetGo(g.list);

    for (auto*& a : g.alloc)
        LetGo(a);

    LetGo(g.fence), LetGo(g.queue);
    CloseHandle(g.done);

#ifdef _MSC_VER
    if (ID3D12DebugDevice* live = nullptr; lost && g_debug && SUCCEEDED(g.device->QueryInterface(IID_PPV_ARGS(&live))))
    {
        live->ReportLiveDeviceObjects((D3D12_RLDO_FLAGS) 2);
        live->Release();
        Holders();
    }
#endif

    if (g.device != nullptr)
    {
        const auto left = g.device->Release();
        printf("frame %llu: the device is let go, %lu references are left\n", g.frame, (unsigned long) left);
        g.device = nullptr;
    }
}

// ID3D12Device5::RemoveDevice, by its place in the table: some headers do not have that interface.
void Lose()
{
    constexpr GUID five { 0x8b4f173b, 0x2fea, 0x4b80, { 0x8f, 0x58, 0x43, 0x07, 0x19, 0x1a, 0xb9, 0x5d } };
    IUnknown* device = nullptr;

    if (FAILED(g.device->QueryInterface(five, (void**) &device)))
        return (void) puts("this DirectX 12 cannot lose its GPU on demand");

    (*(void(STDMETHODCALLTYPE***)(IUnknown*)) device)[58](device);
    device->Release();
    Sleep(4000); // WARP goes on for a while with what it was given, and falls over what is let go under it
}

void Resize(unsigned int w, unsigned int h)
{
    WaitAll();
    g.width = w, g.height = h;
    SetWindowPos(g_window, nullptr, 0, 0, (int) w, (int) h, SWP_NOMOVE | SWP_NOZORDER);
    OK(g.chain->ResizeBuffers(3, w, h, DXGI_FORMAT_UNKNOWN, 0));
}

// A game that sets its compute root signature once and goes on with it after the upscaler, as the RE Engine does (STRESS_GOES_ON). With
// any other left on the list its next pass writes nothing of what it should, or falls over in the driver.
struct GoesOn
{
    ID3D12RootSignature* root = nullptr;
    ID3D12PipelineState* pso = nullptr;
    ID3D12Resource *buffer = nullptr, *back = nullptr;
    unsigned long long asked[kInFlight] {};
    bool on = getenv("STRESS_GOES_ON") != nullptr;

    void Init()
    {
        const char shader[] = "RWByteAddressBuffer to : register(u0); cbuffer A : register(b0) { uint a; } cbuffer B : register(b1) { uint b; }"
                              "[numthreads(1,1,1)] void main() { to.Store(0, a + b); }";
        const auto compile = (decltype(&D3DCompile)) (void*) GetProcAddress(LoadLibraryA("d3dcompiler_47.dll"), "D3DCompile");
        ID3DBlob *code = nullptr, *sig = nullptr, *error = nullptr;

        if (compile == nullptr || FAILED(compile(shader, sizeof(shader) - 1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, &error)))
            return Bad("the game's own pass could not be compiled", E_FAIL);

        D3D12_ROOT_PARAMETER p[3] {};
        p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        p[1].ParameterType = p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p[1].Constants = { 0, 0, 1 }, p[2].Constants = { 1, 0, 1 };
        const D3D12_ROOT_SIGNATURE_DESC rd { 3, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
        OK(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1_0, &sig, &error));
        OK(g.device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&root)));
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd {};
        pd.pRootSignature = root, pd.CS = { code->GetBufferPointer(), code->GetBufferSize() };
        OK(g.device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso)));
        D3D12_HEAP_PROPERTIES heap {};
        D3D12_RESOURCE_DESC b {};
        b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, b.Width = 256, b.Height = b.DepthOrArraySize = b.MipLevels = 1;
        b.SampleDesc.Count = 1, b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        OK(g.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&back)));
        heap.Type = D3D12_HEAP_TYPE_DEFAULT, b.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        OK(g.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&buffer)));
        LetGo(code), LetGo(sig), LetGo(error);
    }

    void Before()
    {
        if (on && root == nullptr)
            Init();

        if (root != nullptr)
            g.list->SetComputeRootSignature(root);
    }

    void After()
    {
        if (root == nullptr)
            return;

        // What this one wrote when its turn came last: that frame is over.
        const auto slot = (unsigned int) (g.frame % kInFlight);
        unsigned int* p = nullptr;

        if (asked[slot] != 0 && SUCCEEDED(back->Map(0, nullptr, (void**) &p)))
        {
            if (p[slot] != (unsigned int) asked[slot] + 7000)
                Bad("the game's own root signature was not there any more after the upscaler", S_FALSE);

            back->Unmap(0, nullptr);
        }

        g.list->SetPipelineState(pso);
        g.list->SetComputeRootUnorderedAccessView(0, buffer->GetGPUVirtualAddress());
        g.list->SetComputeRoot32BitConstant(1, 7000, 0);
        g.list->SetComputeRoot32BitConstant(2, (unsigned int) g.frame, 0);
        Move(buffer, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        g.list->Dispatch(1, 1, 1);
        Move(buffer, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        g.list->CopyBufferRegion(back, slot * 4, buffer, 0, 4);
        Move(buffer, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        asked[slot] = g.frame;
    }
} g_goesOn;

void Draw(View& v, int shift)
{
    constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const auto cd = v.colour->GetDesc();
    const auto w = (unsigned int) cd.Width, h = cd.Height;
    D3D12_TEXTURE_COPY_LOCATION from {}, to {};
    from.pResource = g.pattern, from.Type = to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    to.pResource = v.colour;
    const auto x = (unsigned int) shift % (kPattern - std::min(w, kPattern - 1));
    const D3D12_BOX box { x, 0, 0, x + w, h, 1 };
    Move(v.colour, read, D3D12_RESOURCE_STATE_COPY_DEST);
    g.list->CopyTextureRegion(&to, 0, 0, 0, &from, &box);
    Move(v.colour, D3D12_RESOURCE_STATE_COPY_DEST, read);

    Move(v.motion, read, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const float moved[4] = { g.still ? 0.0f : 3.0f, 0, 0, 0 };
    g.list->ClearRenderTargetView(v.rtv->GetCPUDescriptorHandleForHeapStart(), moved, 0, nullptr);
    Move(v.motion, D3D12_RESOURCE_STATE_RENDER_TARGET, read);

    Move(v.depth, read, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    const auto dsv = v.dsv->GetCPUDescriptorHandleForHeapStart();
    g.list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 0.002f, 0, 0, nullptr);
    const D3D12_RECT near_ { (LONG) w / 3, (LONG) h / 4, (LONG) w / 2, (LONG) h };
    g.list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 0.05f, 0, 1, &near_);
    Move(v.depth, D3D12_RESOURCE_STATE_DEPTH_WRITE, read);

    v.block->SetD3D12("Color", v.colour);
    v.block->SetD3D12("Depth", v.depth);
    v.block->SetD3D12("MotionVectors", v.motion);
    v.block->SetD3D12("Output", v.output);
    v.block->SetFloat("Jitter.Offset.X", 0.0f);
    v.block->SetFloat("Jitter.Offset.Y", 0.0f);
    v.block->SetFloat("MV.Scale.X", 1.0f);
    v.block->SetFloat("MV.Scale.Y", 1.0f);
    v.block->SetFloat("Sharpness", 0.0f);
    v.block->SetFloat("FrameTimeDeltaInMsec", 16.6f);
    v.block->SetInt("Reset", v.fresh || g.reset ? 1 : 0);
    v.block->SetUInt("DLSS.Render.Subrect.Dimensions.Width", w);
    v.block->SetUInt("DLSS.Render.Subrect.Dimensions.Height", h);
    v.fresh = false;

    g_goesOn.Before();

    if (const int r = g_evaluate(g.list, v.feature, v.block, nullptr); r != 1)
        Bad("DLSS would not run", r);

    g_goesOn.After();
}

void Show(View& v)
{
    if (v.output->GetDesc().Format != DXGI_FORMAT_R10G10B10A2_UNORM)
    {
        // Another format than the screen's: the picture is looked at in the file, the screen shows a colour.
        ID3D12Resource* back = nullptr;
        OK(g.chain->GetBuffer(g.chain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&back)));

        if (back == nullptr)
            return;

        g.device->CreateRenderTargetView(back, nullptr, v.rtv->GetCPUDescriptorHandleForHeapStart());
        Move(back, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
        const float colour[4] = { 0.1f, 0.2f, 0.2f + 0.1f * (float) (g.frame % 8), 1.0f };
        g.list->ClearRenderTargetView(v.rtv->GetCPUDescriptorHandleForHeapStart(), colour, 0, nullptr);
        Move(back, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
        back->Release();
        g.device->CreateRenderTargetView(v.motion, nullptr, v.rtv->GetCPUDescriptorHandleForHeapStart());
    }
}

// The last picture, as it is in the memory.
void Keep(const char* path)
{
    const auto d = g.views[0].output->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT print {};
    UINT64 size = 0;
    g.device->GetCopyableFootprints(&d, 0, 1, 0, &print, nullptr, nullptr, &size);
    D3D12_HEAP_PROPERTIES heap {};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC b {};
    b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, b.Width = size, b.Height = b.DepthOrArraySize = b.MipLevels = 1;
    b.SampleDesc.Count = 1, b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* out = nullptr;
    OK(g.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&out)));

    if (out == nullptr)
        return;

    Record();
    D3D12_TEXTURE_COPY_LOCATION from {}, to {};
    from.pResource = g.views[0].output, from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    to.pResource = out, to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, to.PlacedFootprint = print;
    Move(g.views[0].output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    Move(g.views[0].output, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Submit();
    WaitAll();
    char* p = nullptr;

    if (SUCCEEDED(out->Map(0, nullptr, (void**) &p)))
    {
        if (FILE* f = fopen(path, "wb"); f != nullptr)
        {
            const unsigned int head[4] = { (unsigned int) d.Width, d.Height, (unsigned int) d.Format, print.Footprint.RowPitch };
            fwrite(head, sizeof(head), 1, f);
            fwrite(p, 1, (size_t) print.Footprint.RowPitch * d.Height, f);
            fclose(f);
        }

        out->Unmap(0, nullptr);
    }

    out->Release();
}

// first: the frame the long runs are measured from.
void Memory(const char* when, bool first = false, bool last = false)
{
    PROCESS_MEMORY_COUNTERS_EX m {};
    GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*) &m, sizeof(m));
    DWORD handles = 0;
    GetProcessHandleCount(GetCurrentProcess(), &handles);
    unsigned long long video = 0;
    IDXGIAdapter3* adapter = nullptr;

    if (SUCCEEDED(g_factory->EnumAdapterByLuid(g.device->GetAdapterLuid(), IID_PPV_ARGS(&adapter))) && adapter != nullptr)
    {
        DXGI_QUERY_VIDEO_MEMORY_INFO info {};
        adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info);
        video = info.CurrentUsage;
        adapter->Release();
    }

    int created = 0, released = 0, ran = 0, most = 0;

    if (g_modelRead != nullptr)
        g_modelRead(&created, &released, &ran, &most);

    static unsigned long long memory = 0, had = 0;
    static DWORD hadHandles = 0;
    memory = (unsigned long long) m.PrivateUsage >> 20;

    if (first)
        had = memory, hadHandles = handles;
    else if (last && had != 0 && (memory > had + 48 || handles > hadHandles + 64))
        Bad("it keeps more and more", S_FALSE);

    printf("%s, frame %llu: memory %llu MB, video %llu MB, handles %lu, models made %d, let go %d, at once %d, runs %d\n", when, g.frame,
           (unsigned long long) m.PrivateUsage >> 20, video >> 20, (unsigned long) handles, created, released, most, ran);
    fflush(stdout);
}

// Where it fell over: module and place in it, all the way up.
LONG WINAPI Fell(EXCEPTION_POINTERS* e)
{
    printf("CRASH 0x%08lX on frame %llu, thread %lu\n", e->ExceptionRecord->ExceptionCode, g.frame, GetCurrentThreadId());

    if (e->ExceptionRecord->NumberParameters >= 2)
        printf("  %s %p\n", e->ExceptionRecord->ExceptionInformation[0] == 0 ? "reading" : "writing", (void*) e->ExceptionRecord->ExceptionInformation[1]);

    CONTEXT c = *e->ContextRecord;

    for (int n = 0; n < 40 && c.Rip != 0; ++n)
    {
        HMODULE module = nullptr;
        char name[MAX_PATH] = "?";
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (const char*) c.Rip, &module);

        if (module != nullptr)
            GetModuleFileNameA(module, name, sizeof(name));

        const char* slash = strrchr(name, '\\');
        printf("  %s+0x%llX\n", slash != nullptr ? slash + 1 : name, (unsigned long long) c.Rip - (unsigned long long) module);
        DWORD64 base = 0, frame = 0;
        void* data = nullptr;

        if (auto* f = RtlLookupFunctionEntry(c.Rip, &base, nullptr); f != nullptr)
            RtlVirtualUnwind(0, base, c.Rip, f, &c, &data, &frame, nullptr);
        else
            c.Rip = *(DWORD64*) c.Rsp, c.Rsp += 8;
    }

    fflush(stdout);
    TerminateProcess(GetCurrentProcess(), 99);
    return EXCEPTION_EXECUTE_HANDLER;
}

// Two kept pictures: how far they are from each other, in hundredths of the light, on average.
int Alike(const char* one, const char* two)
{
    std::vector<unsigned char> a, b;

    for (auto [path, into] : { std::pair { one, &a }, std::pair { two, &b } })
        if (FILE* f = fopen(path, "rb"); f != nullptr)
        {
            unsigned char room[65536];

            for (size_t n; (n = fread(room, 1, sizeof(room), f)) > 0;)
                into->insert(into->end(), room, room + n);

            fclose(f);
        }

    if (a.size() < 16 || a.size() != b.size() || memcmp(a.data(), b.data(), 16) != 0)
        return puts("BAD: they are not of the same kind"), 1;

    auto real = [](unsigned short h)
    {
        const int e = h >> 10 & 31;
        const float v = e == 0 ? (float) (h & 1023) / 1024.0f / 16384.0f : std::ldexp(1.0f + (float) (h & 1023) / 1024.0f, e - 15);
        return e == 31 ? NAN : h & 0x8000 ? -v : v;
    };

    const auto* head = (const unsigned int*) a.data();
    double sum = 0.0;
    long long n = 0, broken = 0;

    for (unsigned int y = 0; y < head[1]; ++y)
        for (unsigned int x = 0; x < head[0] * 4; ++x)
        {
            const size_t at = 16 + (size_t) y * head[3] + x * 2;
            const float p = real((unsigned short) (a[at] | a[at + 1] << 8)), q = real((unsigned short) (b[at] | b[at + 1] << 8));

            if (!std::isfinite(p) || !std::isfinite(q))
                ++broken;
            else if (x % 4 != 3)
                sum += std::fabs(p - q), ++n;
        }

    const double mean = 100.0 * sum / (double) std::max(n, 1ll);
    printf("%.3f apart, %lld that are no number\n", mean, broken);
    return mean < 1.0 && broken == 0 ? 0 : 1;
}

struct Step
{
    int at;
    std::string what, value;
};

std::vector<Step> Read(const char* text)
{
    std::vector<Step> steps;

    for (std::string all = text; !all.empty();)
    {
        const auto comma = all.find(',');
        std::string one = all.substr(0, comma);
        all = comma == std::string::npos ? "" : all.substr(comma + 1);
        Step s { atoi(one.c_str()), "", "" };
        const auto a = one.find(':'), b = a == std::string::npos ? a : one.find(':', a + 1);

        if (a == std::string::npos)
            continue;

        s.what = one.substr(a + 1, b == std::string::npos ? b : b - a - 1);
        s.value = b == std::string::npos ? "" : one.substr(b + 1);
        steps.push_back(s);
    }

    return steps;
}
} // namespace

int main(int count, char** given)
{
    freopen("said.txt", "w", stdout); // a console is not always there
    setvbuf(stdout, nullptr, _IONBF, 0);

    if (count == 4 && strcmp(given[1], "alike") == 0)
        return Alike(given[2], given[3]);

    const int frames = count > 1 ? atoi(given[1]) : 120;
    const auto steps = Read(count > 2 ? given[2] : "");
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    SetUnhandledExceptionFilter(Fell);
    timeGetTime(); // winmm.dll, which is OptiScaler here
    DeleteFileA("faults.txt");

    if (getenv("STRESS_WIDTH") != nullptr)
        g.width = (unsigned int) atoi(getenv("STRESS_WIDTH")), g.height = g.width * 9 / 16;

    if (getenv("STRESS_RENDER") != nullptr)
        g.render = (float) atof(getenv("STRESS_RENDER"));

    if (ID3D12Debug* debug = nullptr; getenv("STRESS_DEBUG") != nullptr && SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))))
    {
        debug->EnableDebugLayer();
        g_debug = true;
        puts("the debug layer is on");

        // Slow, and it sees what every shader reads and writes.
        if (ID3D12Debug1* more = nullptr; getenv("STRESS_GPU") != nullptr && SUCCEEDED(debug->QueryInterface(IID_PPV_ARGS(&more))))
            more->SetEnableGPUBasedValidation(TRUE), more->Release(), puts("on the GPU as well");

        debug->Release();
    }

    const HMODULE ours = GetModuleHandleA("winmm.dll");
    g_init = (PFN_Init) (void*) GetProcAddress(ours, "NVSDK_NGX_D3D12_Init_ProjectID");
    g_give = (PFN_Give) (void*) GetProcAddress(ours, "NVSDK_NGX_D3D12_GetCapabilityParameters");
    g_create = (PFN_Create) (void*) GetProcAddress(ours, "NVSDK_NGX_D3D12_CreateFeature");
    g_evaluate = (PFN_Evaluate) (void*) GetProcAddress(ours, "NVSDK_NGX_D3D12_EvaluateFeature");
    g_release = (PFN_Release) (void*) GetProcAddress(ours, "NVSDK_NGX_D3D12_ReleaseFeature");
    g_shutdown = (PFN_Shutdown) (void*) GetProcAddress(ours, "NVSDK_NGX_D3D12_Shutdown1");

    if (g_init == nullptr || g_give == nullptr || g_create == nullptr || g_evaluate == nullptr || g_release == nullptr || g_shutdown == nullptr)
        return puts("BAD: winmm.dll is not OptiScaler"), 2;

    WNDCLASSA wc {};
    wc.lpfnWndProc = DefWindowProcA, wc.lpszClassName = "stress";
    RegisterClassA(&wc);
    g_window = CreateWindowA("stress", "stress", WS_POPUP | WS_VISIBLE, 0, 0, (int) g.width, (int) g.height, nullptr, nullptr, nullptr, nullptr);
    OK(CreateDXGIFactory2(0, IID_PPV_ARGS(&g_factory)));

    if (!Start())
        return 3;

    int drag = 0, resized = 0, again = 0, x = 0;
    const DWORD began = GetTickCount();

    for (int f = 0; f < frames; ++f)
    {
        bool textures = f == 0, feature = f == 0;

        for (const Step& s : steps)
        {
            if (s.at != f)
                continue;

            printf("frame %d: %s %s\n", f, s.what.c_str(), s.value.c_str());
            fflush(stdout);
            const int n = atoi(s.value.c_str());

            if (s.what == "size")
                Resize((unsigned int) n, (unsigned int) atoi(s.value.c_str() + s.value.find('x') + 1)), textures = feature = true;
            else if (s.what == "drag")
                drag = n;
            else if (s.what == "resized")
                resized = n;
            else if (s.what == "again")
                again = n;
            else if (s.what == "two")
                g.two = n != 0, textures = feature = true;
            else if (s.what == "split")
                g.two = g.split = n != 0, textures = feature = true;
            else if (s.what == "pause")
                Sleep((DWORD) n);
            else if (s.what == "still")
                g.still = n != 0;
            else if (s.what == "reset")
                g.reset = true;
            else if (s.what == "feature")
                feature = true;
            else if (s.what == "depth")
                g.depthFormat = (DXGI_FORMAT) n, textures = feature = true;
            else if (s.what == "output")
                g.outputFormat = (DXGI_FORMAT) n, textures = feature = true;
            else if (s.what == "full")
                {
                const HRESULT r = g.chain->SetFullscreenState(n != 0, nullptr);

                if (r == DXGI_ERROR_UNSUPPORTED || r == DXGI_ERROR_NOT_CURRENTLY_AVAILABLE)
                    puts("no full screen on this desktop");
                else if (FAILED(r))
                    Bad("SetFullscreenState", r);

                g.full = n != 0 && SUCCEEDED(r);
                Resize(g.width, g.height);
            }
            else if (s.what == "set")
            {
                std::string text = s.value;
                std::replace(text.begin(), text.end(), ';', '\n');

                if (FILE* file = fopen("dlssnr-set.txt", "w"); file != nullptr)
                    fprintf(file, "%s\n", text.c_str()), fclose(file);
            }
            else if (s.what == "ngx")
            {
                WaitAll();

                for (View& v : g.views)
                    DropFeature(v), v.block = nullptr;

                g_shutdown(g.device);

                if (g_init("a0f57b54-1daf-4934-90ae-c4035c19df04", 0, "1.0", L".", g.device, 0x15, nullptr) != 1)
                    Bad("NGX would not start again", E_FAIL);

                feature = true;
            }
            else if (s.what == "device" || s.what == "lost")
            {
                const bool lost = s.what == "lost";

                if (lost)
                    Lose();

                Stop(lost);

                if (!Start())
                {
                    // Windows gives no new device while anybody holds the lost one, and an upscaler or an overlay often does.
                    if (lost)
                        return puts("over: no new device after the loss, and nothing fell over"), 0;

                    return 4;
                }

                textures = feature = true;
            }
            else if (s.what == "chains")
            {
                HWND other = CreateWindowA("stress", "other", WS_POPUP, 0, 0, 200, 100, nullptr, nullptr, nullptr, nullptr);
                auto* chain = MakeChain(other, 200, 100);

                if (chain != nullptr)
                    chain->Present(0, 0), WaitAll(), chain->Release();

                DestroyWindow(other);
            }
        }

        if (again > 0 && f % again == 0)
            Resize(f / again % 2 != 0 ? 480 : 320, f / again % 2 != 0 ? 270 : 180), textures = feature = true;

        if (drag > 0 || resized > 0)
        {
            // As when the edge of a window is dragged.
            Resize(640 + (unsigned int) (f * 14 % 640), 360 + (unsigned int) (f * 14 % 640) * 9 / 16);
            textures = true, feature = drag > 0;
            drag = std::max(0, drag - 1), resized = std::max(0, resized - 1);
        }

        if (textures || feature)
        {
            WaitAll();
            Record();

            for (int i = 0; i < 2; ++i)
            {
                View& v = g.views[i];

                if (i == 1 && !g.two)
                {
                    DropView(v);
                    continue;
                }

                if (feature)
                    DropFeature(v);

                if (textures)
                    MakeTextures(v, i == 0 || g.split ? g.width : g.width / 2, i == 0 || g.split ? g.height : g.height / 2);

                if (feature)
                    MakeFeature(v);
            }

            Submit();
        }

        MSG m;

        while (PeekMessageA(&m, nullptr, 0, 0, PM_REMOVE))
            TranslateMessage(&m), DispatchMessageA(&m);

        x += g.still ? 0 : 3;
        Record();
        Draw(g.views[0], x);

        if (g.two)
            Draw(g.views[1], x + 300);

        g.reset = false;
        Show(g.views[0]);
        Submit();

        if (const HRESULT r = g.chain->Present(0, 0); FAILED(r))
        {
            Bad("Present", r);
            break;
        }

        if (const HRESULT r = g.device->GetDeviceRemovedReason(); r != S_OK)
        {
            Bad("the GPU is lost", r);
            break;
        }

        Said();

        if (f == 30 || (f > 0 && f % 500 == 0))
            Memory("now", f == 500);
    }

    printf("%.1f frames a second\n", frames * 1000.0 / std::max<DWORD>(GetTickCount() - began, 1));

    if (g.device->GetDeviceRemovedReason() == S_OK)
        Keep("last.raw");

    Memory("end", false, frames >= 3000);
    Stop(false);

    if (FILE* f = fopen("faults.txt", "r"); f != nullptr)
    {
        char line[512];

        for (int n = 0; fgets(line, sizeof(line), f) != nullptr; ++n, ++g_bad)
            if (n < 20)
                printf("FAULT: %s", line);

        fclose(f);
    }

    printf("over: %d wrong\n", g_bad);
    fflush(stdout);
    return g_bad == 0 ? 0 : 1;
}
