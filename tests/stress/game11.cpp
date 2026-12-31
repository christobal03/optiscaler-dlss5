// The DirectX 11 game of tests/stress: OptiScaler takes its frames over to DirectX 12, where DLSS 5 works on them.
//
//   game11.exe <frames> [frame:what[:value],...]
//
//   size:WxH   another output size        feature  DLSS let go and made again
//   two:0|1    two views a frame          device   another device
//   split:0|1  two of the same size       pause:MS nothing for a while
//   chain      another swap chain, on the same window
#include "block.h"
#include <d3d11_1.h>
#include <dxgi1_4.h>
#include <mmsystem.h>
#include <algorithm>
#include <vector>

using PFN_Init = int (*)(const char*, int, const char*, const wchar_t*, ID3D11Device*, int, const void*);
using PFN_Give = int (*)(Block**);
using PFN_Create = int (*)(ID3D11DeviceContext*, int, Block*, void**);
using PFN_Evaluate = int (*)(ID3D11DeviceContext*, const void*, Block*, void*);
using PFN_Release = int (*)(void*);
using PFN_Shutdown = int (*)();

static PFN_Init g_init;
static PFN_Give g_give;
static PFN_Create g_create;
static PFN_Evaluate g_evaluate;
static PFN_Release g_release;
static PFN_Shutdown g_shutdown;
static int g_bad = 0;
static ID3D11Device* g_device;
static ID3D11DeviceContext* g_context;
static IDXGISwapChain* g_chain;
static HWND g_window;

static void Bad(const char* what, HRESULT r)
{
    if (++g_bad < 30)
        printf("BAD: %s 0x%08lX\n", what, (unsigned long) r);
}

#define OK(x) do { if (const HRESULT r_ = (x); FAILED(r_)) Bad(#x, r_); } while (0)

template <typename T> static void LetGo(T*& p)
{
    if (p != nullptr)
        p->Release();

    p = nullptr;
}

struct View
{
    unsigned int width = 0, height = 0;
    ID3D11Texture2D *colour = nullptr, *depth = nullptr, *motion = nullptr, *output = nullptr;
    ID3D11RenderTargetView *colourView = nullptr, *motionView = nullptr;
    ID3D11DepthStencilView* depthView = nullptr;
    void* feature = nullptr;
    Block* block = nullptr;

    void Drop()
    {
        if (feature != nullptr)
            g_release(feature);

        feature = nullptr;
        LetGo(colourView), LetGo(motionView), LetGo(depthView), LetGo(colour), LetGo(depth), LetGo(motion), LetGo(output);
    }

    static ID3D11Texture2D* Texture(DXGI_FORMAT f, unsigned int w, unsigned int h, UINT bind)
    {
        D3D11_TEXTURE2D_DESC d {};
        d.Width = w, d.Height = h, d.MipLevels = d.ArraySize = 1, d.Format = f, d.SampleDesc.Count = 1, d.BindFlags = bind;
        ID3D11Texture2D* t = nullptr;
        OK(g_device->CreateTexture2D(&d, nullptr, &t));
        return t;
    }

    void Make(unsigned int w, unsigned int h)
    {
        Drop();
        width = w, height = h;
        colour = Texture(DXGI_FORMAT_R16G16B16A16_FLOAT, w, h, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
        depth = Texture(DXGI_FORMAT_R32_TYPELESS, w, h, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE);
        motion = Texture(DXGI_FORMAT_R16G16_FLOAT, w, h, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
        output = Texture(DXGI_FORMAT_R16G16B16A16_FLOAT, w, h, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE);
        OK(g_device->CreateRenderTargetView(colour, nullptr, &colourView));
        OK(g_device->CreateRenderTargetView(motion, nullptr, &motionView));
        D3D11_DEPTH_STENCIL_VIEW_DESC dv {};
        dv.Format = DXGI_FORMAT_D32_FLOAT, dv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        OK(g_device->CreateDepthStencilView(depth, &dv, &depthView));

        if (block == nullptr)
            g_give(&block);

        block->SetUInt("Width", w), block->SetUInt("Height", h), block->SetUInt("OutWidth", w), block->SetUInt("OutHeight", h);
        block->SetInt("PerfQualityValue", 5);
        block->SetInt("DLSS.Feature.Create.Flags", 1 | 8);

        if (const int r = g_create(g_context, 1, block, &feature); r != 1)
            Bad("DLSS could not be made", r);
    }

    void Draw(int frame)
    {
        const float sky[4] = { 0.2f, 0.3f, 0.5f + 0.1f * (float) (frame % 3), 1 }, still[4] = {};
        g_context->ClearRenderTargetView(colourView, sky);
        g_context->ClearRenderTargetView(motionView, still);
        g_context->ClearDepthStencilView(depthView, D3D11_CLEAR_DEPTH, 0.01f, 0);
        block->SetD3D11("Color", colour), block->SetD3D11("Depth", depth), block->SetD3D11("MotionVectors", motion), block->SetD3D11("Output", output);
        block->SetFloat("Jitter.Offset.X", 0), block->SetFloat("Jitter.Offset.Y", 0), block->SetFloat("MV.Scale.X", 1), block->SetFloat("MV.Scale.Y", 1);
        block->SetInt("Reset", 0);
        block->SetUInt("DLSS.Render.Subrect.Dimensions.Width", width), block->SetUInt("DLSS.Render.Subrect.Dimensions.Height", height);

        if (const int r = g_evaluate(g_context, feature, block, nullptr); r != 1)
            Bad("DLSS would not run", r);
    }
};

static bool Start(unsigned int w, unsigned int h)
{
    IDXGIFactory4* factory = nullptr;
    IDXGIAdapter* warp = nullptr;
    OK(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));

    if (getenv("STRESS_WARP") != nullptr)
        factory->EnumWarpAdapter(IID_PPV_ARGS(&warp));

    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_1;

    if (const HRESULT r = D3D11CreateDevice(warp, warp != nullptr ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &level, 1,
                                            D3D11_SDK_VERSION, &g_device, nullptr, &g_context); FAILED(r))
        return Bad("no device", r), false;

    DXGI_SWAP_CHAIN_DESC sd {};
    sd.BufferCount = 2, sd.BufferDesc.Width = w, sd.BufferDesc.Height = h, sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, sd.OutputWindow = g_window, sd.SampleDesc.Count = 1, sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    OK(factory->CreateSwapChain(g_device, &sd, &g_chain));
    factory->Release();

    if (warp != nullptr)
        warp->Release();

    if (const int r = g_init("a0f57b54-1daf-4934-90ae-c4035c19df04", 0, "1.0", L".", g_device, 0x15, nullptr); r != 1)
        Bad("NGX would not start", r);

    return g_chain != nullptr;
}

int main(int count, char** given)
{
    freopen("said.txt", "w", stdout);
    setvbuf(stdout, nullptr, _IONBF, 0);
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    timeGetTime();
    DeleteFileA("faults.txt");
    const int frames = count > 1 ? atoi(given[1]) : 120;
    std::string script = count > 2 ? "," + std::string(given[2]) + "," : ",";
    const HMODULE ours = GetModuleHandleA("winmm.dll");
    g_init = (PFN_Init) (void*) GetProcAddress(ours, "NVSDK_NGX_D3D11_Init_ProjectID");
    g_give = (PFN_Give) (void*) GetProcAddress(ours, "NVSDK_NGX_D3D11_GetCapabilityParameters");
    g_create = (PFN_Create) (void*) GetProcAddress(ours, "NVSDK_NGX_D3D11_CreateFeature");
    g_evaluate = (PFN_Evaluate) (void*) GetProcAddress(ours, "NVSDK_NGX_D3D11_EvaluateFeature");
    g_release = (PFN_Release) (void*) GetProcAddress(ours, "NVSDK_NGX_D3D11_ReleaseFeature");
    g_shutdown = (PFN_Shutdown) (void*) GetProcAddress(ours, "NVSDK_NGX_D3D11_Shutdown");

    if (g_init == nullptr || g_create == nullptr || g_evaluate == nullptr)
        return puts("BAD: winmm.dll is not OptiScaler"), 2;

    unsigned int w = 640, h = 360;
    WNDCLASSA wc {};
    wc.lpfnWndProc = DefWindowProcA, wc.lpszClassName = "stress11";
    RegisterClassA(&wc);
    g_window = CreateWindowA("stress11", "stress11", WS_POPUP | WS_VISIBLE, 0, 0, (int) w, (int) h, nullptr, nullptr, nullptr, nullptr);

    if (!Start(w, h))
        return 3;

    View views[2];
    bool two = false, split = false;
    views[0].Make(w, h);

    for (int f = 0; f < frames; ++f)
    {
        const std::string key = "," + std::to_string(f) + ":";

        for (size_t at = script.find(key); at != std::string::npos; at = script.find(key, at + 1))
        {
            std::string what = script.substr(at + key.size());
            what = what.substr(0, what.find(','));
            const auto colon = what.find(':');
            const std::string value = colon == std::string::npos ? "" : what.substr(colon + 1);
            what = what.substr(0, colon);
            printf("frame %d: %s %s\n", f, what.c_str(), value.c_str());

            if (what == "pause")
                Sleep((DWORD) atoi(value.c_str()));
            else if (what == "set")
            {
                std::string text = value;
                std::replace(text.begin(), text.end(), ';', '\n');

                if (FILE* file = fopen("dlssnr-set.txt", "w"); file != nullptr)
                    fprintf(file, "%s\n", text.c_str()), fclose(file);
            }
            else if (what == "chain")
            {
                IDXGIDevice* own = nullptr;
                IDXGIAdapter* on = nullptr;
                IDXGIFactory* factory = nullptr;
                DXGI_SWAP_CHAIN_DESC sd {};
                OK(g_chain->GetDesc(&sd));
                const auto left = g_chain->Release();
                g_chain = nullptr;
                g_context->ClearState(), g_context->Flush();
                printf("%lu references left to the swap chain\n", (unsigned long) left);
                OK(g_device->QueryInterface(IID_PPV_ARGS(&own)));
                OK(own->GetAdapter(&on));
                OK(on->GetParent(IID_PPV_ARGS(&factory)));
                OK(factory->CreateSwapChain(g_device, &sd, &g_chain));
                LetGo(factory), LetGo(on), LetGo(own);

                if (g_chain == nullptr)
                    return 5;
            }
            else
            {
                if (what == "size")
                    w = (unsigned int) atoi(value.c_str()), h = (unsigned int) atoi(value.c_str() + value.find('x') + 1);

                if (what == "two" || what == "split")
                    two = atoi(value.c_str()) != 0, split = two && what == "split";

                if (what == "device")
                {
                    for (View& v : views)
                        v.Drop(), v.block = nullptr;

                    g_shutdown();

                    // What DirectX 11 keeps for later goes now, or the window is still taken.
                    LetGo(g_chain);
                    g_context->ClearState(), g_context->Flush();
                    LetGo(g_context);
                    printf("%lu references left\n", (unsigned long) g_device->Release());
                    g_device = nullptr;

                    if (!Start(w, h))
                        return 4;
                }
                else if (what == "size")
                    OK(g_chain->ResizeBuffers(2, w, h, DXGI_FORMAT_UNKNOWN, 0));

                views[0].Make(w, h);
                views[1].Drop();

                if (two)
                    views[1].Make(split ? w : w / 2, split ? h : h / 2);
            }
        }

        MSG m;

        while (PeekMessageA(&m, nullptr, 0, 0, PM_REMOVE))
            TranslateMessage(&m), DispatchMessageA(&m);

        for (int v = 0; v < (two ? 2 : 1); ++v)
            views[v].Draw(f);

        if (const HRESULT r = g_chain->Present(0, 0); FAILED(r))
        {
            Bad("Present", r);
            break;
        }
    }

    if (const HMODULE model = GetModuleHandleA("nvngx.dll_dlssnr.dll"); model != nullptr)
        if (auto read = (void (*)(int*, int*, int*, int*)) (void*) GetProcAddress(model, "stress_model"); read != nullptr)
        {
            int created = 0, released = 0, ran = 0, most = 0;
            read(&created, &released, &ran, &most);
            printf("end: models made %d, let go %d, at once %d, runs %d\n", created, released, most, ran);
        }

    for (View& v : views)
        v.Drop();

    g_shutdown();

    if (FILE* f = fopen("faults.txt", "r"); f != nullptr)
    {
        char line[512];

        for (int n = 0; fgets(line, sizeof(line), f) != nullptr; ++n, ++g_bad)
            if (n < 20)
                printf("FAULT: %s", line);

        fclose(f);
    }

    printf("over: %d wrong\n", g_bad);
    return g_bad == 0 ? 0 : 1;
}
