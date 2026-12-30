#include "pch.h"
#include "FGBench.h"
#include "FGJudge.h"

#include <Config.h>
#include <dwmapi.h>
#include <psapi.h>
#include <atomic>
#include <framegen/IFGFeature_Dx12.h>
#include <State.h>
#include <Util.h>
#include <dlssnr/DlssNr_SideReader.h>
#include <hooks/D3D12_Hooks.h>
#include <hudfix/Hudfix_Dx12.h>
#include <menu/Language.h>
#include <shaders/Shader_Dx12.h>

#include <dxgi1_4.h>
#include <imgui/imgui.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>

namespace
{
constexpr UINT kW = 480, kH = 270, kPitch = 512; // 512: the rows of a copy begin on 256 bytes
constexpr UINT kSlots = 10;
constexpr double kDelay = 5.0, kSeconds = 10.0;
constexpr size_t kMost = 900; // pictures of 130 KB: a little over 100 MB

const char kHlsl[] = R"(
cbuffer Params : register(b0) { uint srcWidth, srcHeight, thumbWidth, thumbHeight, kind; };
Texture2D<float4> Src : register(t0);
RWTexture2D<float> Thumb : register(u0);
[numthreads(8, 8, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= thumbWidth || id.y >= thumbHeight) return;
    uint2 a = id.xy * uint2(srcWidth, srcHeight) / uint2(thumbWidth, thumbHeight);
    uint2 b = max((id.xy + 1) * uint2(srcWidth, srcHeight) / uint2(thumbWidth, thumbHeight), a + 1);
    float sum = 0.0;
    for (uint y = a.y; y < b.y; ++y)
        for (uint x = a.x; x < b.x; ++x)
        {
            float l = dot(max(Src.Load(int3(x, y, 0)).rgb, 0.0), float3(0.2126, 0.7152, 0.0722));
            if (kind == 1) l = pow(l / (1.0 + 0.4 * l), 1.0 / 2.2); // light: scRGB
            sum += l;
        }
    sum /= float((b.x - a.x) * (b.y - a.y));
    Thumb[id.xy] = saturate(kind == 2 ? sum * 1.4 : sum); // 2: PQ, which hardly goes past 0.7
})";

double Clock()
{
    static const double frequency = []
    {
        LARGE_INTEGER f {};
        QueryPerformanceFrequency(&f);
        return (double) f.QuadPart;
    }();
    LARGE_INTEGER now {};
    QueryPerformanceCounter(&now);
    return (double) now.QuadPart / frequency;
}

double Clock(const LARGE_INTEGER& at)
{
    LARGE_INTEGER f {};
    QueryPerformanceFrequency(&f);
    return (double) at.QuadPart / (double) f.QuadPart;
}

std::atomic<bool> g_hudlessOff = false;

// ReShade, under any name, by what it exports.
bool ReShadeHere()
{
    HMODULE modules[1024] {};
    DWORD size = 0;

    if (!K32EnumProcessModules(GetCurrentProcess(), modules, sizeof(modules), &size))
        return false;

    for (size_t i = 0; i < std::min<size_t>(size / sizeof(HMODULE), 1024); ++i)
        if (GetProcAddress(modules[i], "ReShadeVersion") != nullptr || GetProcAddress(modules[i], "ReShadeRegisterAddon") != nullptr)
            return true;

    return false;
}

// The screen's refresh, in seconds, and when one of them was.
bool Refresh(double& refresh, double& phase)
{
    using Timing = HRESULT(WINAPI*)(HWND, DWM_TIMING_INFO*);
    static const auto timing = []
    {
        const HMODULE dwm = LoadLibraryExW(L"dwmapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        return dwm == nullptr ? nullptr : (Timing) GetProcAddress(dwm, "DwmGetCompositionTimingInfo");
    }();
    DWM_TIMING_INFO info {};
    info.cbSize = sizeof(info);

    if (timing == nullptr || timing(nullptr, &info) != S_OK || info.qpcRefreshPeriod == 0 || info.qpcVBlank == 0)
        return false;

    LARGE_INTEGER a {}, b {};
    a.QuadPart = (LONGLONG) info.qpcRefreshPeriod, b.QuadPart = (LONGLONG) info.qpcVBlank;
    refresh = Clock(a), phase = Clock(b);
    return refresh > 0.002 && refresh < 0.1;
}

template <class T> void Drop(T*& p)
{
    if (p != nullptr)
        p->Release();

    p = nullptr;
}

// Small grey pictures of what a queue is about to present, brought to the memory of the computer. One per place they are taken.
class Taker
{
  public:
    // to: gets the picture later, when the GPU is done with it.
    bool Take(IDXGISwapChain* swapChain, ID3D12CommandQueue* queue, size_t to)
    {
        if (_failed || queue == nullptr)
            return false;

        const auto type = queue->GetDesc().Type;

        if (type != D3D12_COMMAND_LIST_TYPE_DIRECT && type != D3D12_COMMAND_LIST_TYPE_COMPUTE)
            return false;

        IDXGISwapChain3* sc = nullptr;

        if (swapChain->QueryInterface(IID_PPV_ARGS(&sc)) != S_OK || sc == nullptr)
            return false;

        ID3D12Resource* picture = nullptr;
        sc->GetBuffer(sc->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&picture));
        sc->Release();

        if (picture == nullptr)
            return false;

        const bool taken = TakeFrom(picture, queue, type, D3D12_RESOURCE_STATE_PRESENT, to);
        picture->Release();
        return taken;
    }

    // Any picture, in the state it is in.
    bool Take(ID3D12Resource* picture, D3D12_RESOURCE_STATES state, ID3D12CommandQueue* queue, size_t to)
    {
        return !_failed && picture != nullptr && queue != nullptr && queue->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT &&
               TakeFrom(picture, queue, D3D12_COMMAND_LIST_TYPE_DIRECT, state, to);
    }

    // Whatever has arrived. sink(to, rows)
    template <class F> void Bring(F&& sink)
    {
        for (UINT i = 0; i < kSlots; ++i)
        {
            Slot& s = _slots[_oldest];

            if (!s.waiting || _fence == nullptr || _fence->GetCompletedValue() < s.done)
                return;

            void* mapped = nullptr;
            const D3D12_RANGE all { 0, (SIZE_T) kPitch * kH }, none { 0, 0 };

            if (s.readback->Map(0, &all, &mapped) == S_OK && mapped != nullptr)
            {
                sink(s.to, (const uint8_t*) mapped);
                s.readback->Unmap(0, &none);
            }

            s.waiting = false;
            _oldest = (_oldest + 1) % kSlots;
        }
    }

    // Only once nothing of it is on the GPU any more.
    bool Free()
    {
        for (const Slot& s : _slots)
            if (s.waiting && _fence != nullptr && _fence->GetCompletedValue() < s.done)
                return false;

        for (Slot& s : _slots)
        {
            Drop(s.list), Drop(s.allocator), Drop(s.readback);
            s = {};
        }

        Drop(_small), Drop(_heap), Drop(_pso), Drop(_root), Drop(_fence), Drop(_device);
        _next = _oldest = 0, _value = 0, _failed = false;
        return true;
    }

  private:
    struct Slot
    {
        ID3D12CommandAllocator* allocator = nullptr;
        ID3D12GraphicsCommandList* list = nullptr;
        ID3D12Resource* readback = nullptr;
        UINT64 done = 0;
        size_t to = 0;
        bool waiting = false;
    };

    bool Init(ID3D12Device* device, D3D12_COMMAND_LIST_TYPE type)
    {
        _device = device, _device->AddRef();
        _type = type;

        D3D12_DESCRIPTOR_RANGE ranges[2] {};
        ranges[0] = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 };
        ranges[1] = { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1 };
        D3D12_ROOT_PARAMETER params[2] {};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[0].DescriptorTable = { 2, ranges };
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[1].Constants = { 0, 0, 5 };
        const D3D12_ROOT_SIGNATURE_DESC rs { 2, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
        ID3DBlob *blob = nullptr, *error = nullptr;

        if (D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error) == S_OK)
            device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&_root));

        Drop(blob), Drop(error);
        ID3DBlob* code = CompileShader(kHlsl, "CSMain", "cs_5_0");

        if (_root == nullptr || code == nullptr)
        {
            Drop(code);
            return false;
        }

        D3D12_COMPUTE_PIPELINE_STATE_DESC pd {};
        pd.pRootSignature = _root;
        pd.CS = { code->GetBufferPointer(), code->GetBufferSize() };
        device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&_pso));
        code->Release();

        const D3D12_DESCRIPTOR_HEAP_DESC hd { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSlots * 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
        device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&_heap));
        device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&_fence));

        const auto own = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT), back = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_READBACK);
        const auto little = CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R8_UNORM, kW, kH, 1, 1, 1, 0, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        const auto rows = CD3DX12_RESOURCE_DESC::Buffer((UINT64) kPitch * kH);
        device->CreateCommittedResource(&own, D3D12_HEAP_FLAG_NONE, &little, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&_small));

        if (_pso == nullptr || _heap == nullptr || _fence == nullptr || _small == nullptr)
            return false;

        for (Slot& s : _slots)
            if (device->CreateCommandAllocator(type, IID_PPV_ARGS(&s.allocator)) != S_OK ||
                device->CreateCommandList(0, type, s.allocator, nullptr, IID_PPV_ARGS(&s.list)) != S_OK || s.list->Close() != S_OK ||
                device->CreateCommittedResource(&back, D3D12_HEAP_FLAG_NONE, &rows, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&s.readback)) != S_OK)
                return false;

        return true;
    }

    static DXGI_FORMAT Readable(DXGI_FORMAT f)
    {
        switch (f)
        {
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM; // as it is stored, which is as the eye sees it
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        default: return f;
        }
    }

    bool TakeFrom(ID3D12Resource* picture, ID3D12CommandQueue* queue, D3D12_COMMAND_LIST_TYPE type, D3D12_RESOURCE_STATES state, size_t to)
    {
        ID3D12Device* device = nullptr;

        // The device of the queue, never of the picture: with ReShade in the game a picture answers with ReShade's own
        // device, whose lists crash the driver's queue.
        if (queue->GetDevice(IID_PPV_ARGS(&device)) != S_OK || device == nullptr)
            return false;

        if (_device == nullptr && !Init(device, type))
        {
            LOG_ERROR("FG bench: the pictures could not be set up, only the times are measured");
            _failed = true;
        }

        const bool ours = !_failed && device == _device && type == _type;
        device->Release();
        Slot& s = _slots[_next];

        // All of them still on the GPU: this frame goes without a picture, its times count.
        if (!ours || s.waiting || s.allocator->Reset() != S_OK || s.list->Reset(s.allocator, nullptr) != S_OK)
            return false;

        const auto desc = picture->GetDesc();
        const DXGI_FORMAT format = Readable(desc.Format);
        const UINT size = _device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        const CD3DX12_CPU_DESCRIPTOR_HANDLE cpu(_heap->GetCPUDescriptorHandleForHeapStart(), (INT) (_next * 2), size);
        const CD3DX12_GPU_DESCRIPTOR_HANDLE gpu(_heap->GetGPUDescriptorHandleForHeapStart(), (INT) (_next * 2), size);

        D3D12_SHADER_RESOURCE_VIEW_DESC in {};
        in.Format = format;
        in.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        in.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        in.Texture2D.MipLevels = 1;
        D3D12_UNORDERED_ACCESS_VIEW_DESC out {};
        out.Format = DXGI_FORMAT_R8_UNORM;
        out.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;

        {
            // Nobody else's bindings, and nothing for the hooks that follow the game's.
            ScopedSkipHeapCapture skipHeap;
            D3D12Hooks::SetRootSignatureTracking(false);
            const bool skipped = Hudfix_Dx12::GetSkipStatus();
            Hudfix_Dx12::SetSkipStatus(true);

            _device->CreateShaderResourceView(picture, &in, cpu);
            _device->CreateUnorderedAccessView(_small, nullptr, &out, CD3DX12_CPU_DESCRIPTOR_HANDLE(cpu, 1, size));

            const auto turn = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b)
            {
                if (a == b)
                    return;

                const auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(r, a, b);
                s.list->ResourceBarrier(1, &barrier);
            };
            const bool pq = State::Instance().hdrOutputActive && format == DXGI_FORMAT_R10G10B10A2_UNORM;
            const UINT c[5] = { (UINT) desc.Width, desc.Height, kW, kH, format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 1u : pq ? 2u : 0u };

            // One that can be read already stays as it is.
            const auto read = (state & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) != 0 ? state : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            turn(picture, state, read);
            s.list->SetDescriptorHeaps(1, &_heap);
            s.list->SetComputeRootSignature(_root);
            s.list->SetPipelineState(_pso);
            s.list->SetComputeRootDescriptorTable(0, gpu);
            s.list->SetComputeRoot32BitConstants(1, 5, c, 0);
            s.list->Dispatch((kW + 7) / 8, (kH + 7) / 8, 1);
            turn(picture, read, state);
            turn(_small, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);

            const D3D12_PLACED_SUBRESOURCE_FOOTPRINT rows { 0, { DXGI_FORMAT_R8_UNORM, kW, kH, 1, kPitch } };
            const CD3DX12_TEXTURE_COPY_LOCATION dst(s.readback, rows), src(_small, 0);
            s.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            turn(_small, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

            Hudfix_Dx12::SetSkipStatus(skipped);
            D3D12Hooks::SetRootSignatureTracking(true);
        }

        if (s.list->Close() != S_OK)
            return false;

        ID3D12CommandList* lists[] = { s.list };
        queue->ExecuteCommandLists(1, lists);
        queue->Signal(_fence, ++_value);
        s.done = _value, s.to = to, s.waiting = true;
        _next = (_next + 1) % kSlots;
        return true;
    }

    ID3D12Device* _device = nullptr;
    D3D12_COMMAND_LIST_TYPE _type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12RootSignature* _root = nullptr;
    ID3D12PipelineState* _pso = nullptr;
    ID3D12DescriptorHeap* _heap = nullptr;
    ID3D12Resource* _small = nullptr;
    ID3D12Fence* _fence = nullptr;
    Slot _slots[kSlots];
    UINT _next = 0, _oldest = 0;
    UINT64 _value = 0;
    bool _failed = false;
};

// A line of the table.
struct Row
{
    std::string name, when;
    double v[14] {}; // as in kColumns
};

enum Column { FpsDrawn, FpsShown, P95, P99, Even, Latency, Latency95, Wrong, Floor, Jumps, Detail, Dirt, Repeats, Gpu, Columns };
static_assert(Columns == 14);

enum class Phase { Off, Waiting, Running, Reckoning };

std::mutex g_mutex; // everything below
std::atomic<Phase> g_phase { Phase::Off };
double g_from = 0.0;
FGJudge::Input g_in;
std::vector<double> g_drawn;
std::vector<double> g_reckoned; // of the frames shown: the refresh they were due at with V-Sync, 0 without
double g_next = 0.0;
std::vector<UINT> g_ids; // of the frames shown: the count of Present the screen speaks of
Taker g_shownTaker, g_gameTaker;
double g_gameBegan = 0.0, g_shownBegan = 0.0, g_loadSum = 0.0, g_loadAt = 0.0;
int g_loads = 0;
bool g_own = false; // OptiScaler's own frame generation gave its frames
std::string g_name;
std::vector<Row> g_rows;
bool g_read = false;
std::string g_said;
std::atomic<bool> g_freeing = false;

std::filesystem::path File() { return Util::DllPath().remove_filename() / "dlssnr-framegen-compare.txt"; }

void Read()
{
    if (g_read)
        return;

    g_read = true;
    std::ifstream f(File());
    std::string line;

    while (std::getline(f, line))
    {
        std::stringstream s(line);
        Row r;
        std::string cell;

        if (line.empty() || line[0] == '#' || !std::getline(s, r.name, '\t') || !std::getline(s, r.when, '\t'))
            continue;

        int k = 0;

        while (k < Columns && std::getline(s, cell, '\t'))
            r.v[k++] = atof(cell.c_str());

        if (k == Columns)
            g_rows.push_back(r);
    }
}

void Write()
{
    std::ofstream f(File(), std::ios::trunc);
    f << "# name\twhen\tdrawn fps\tshown fps\tp95 ms\tp99 ms\teven %\tlatency ms\tlatency p95 ms\tghosting %\tthe same of drawn frames %\tunsteady %\tdetail %\tstill parts disturbed %\trepeats %\tgpu %"
         " (-1: could not be told)\n";

    for (const Row& r : g_rows)
    {
        f << r.name << '\t' << r.when;

        for (const double v : r.v)
            f << '\t' << std::format("{:.2f}", v);

        f << '\n';
    }
}

// What is at work now, as a name that means something in a table.
std::string NameNow()
{
    auto& state = State::Instance();
    auto* fg = state.currentFG;

    if (fg == nullptr || !fg->IsActive() || fg->IsPaused())
        return "";

    std::string name = std::string(fg->Name());

    if (state.activeFgOutput == FGOutput::FSRFG && !state.ffxFGVersionNames.empty())
    {
        const int at = std::clamp(Config::Instance()->FfxFGIndex.value_or_default(), 0, (int) state.ffxFGVersionNames.size() - 1);

        if (state.ffxFGVersionNames[(size_t) at] != nullptr)
            name = std::string("FSR FG ") + state.ffxFGVersionNames[(size_t) at];
    }

    if (state.activeFgInput == FGInput::Upscaler && Config::Instance()->FGHUDFix.value_or_default())
        name += " + HUDFix";

    return name;
}

void Put(std::vector<FGJudge::Shot>& where, size_t to, const uint8_t* rows)
{
    if (to >= where.size())
        return;

    auto& px = where[to].px;
    px.resize((size_t) kW * kH);

    for (UINT y = 0; y < kH; ++y)
        memcpy(&px[(size_t) y * kW], rows + (size_t) y * kPitch, kW);
}

void Bring()
{
    g_shownTaker.Bring([](size_t to, const uint8_t* rows) { Put(g_in.shown, to, rows); });
    g_gameTaker.Bring([](size_t to, const uint8_t* rows) { Put(g_in.game, to, rows); });
}

void Finish()
{
    g_phase = Phase::Reckoning;
    g_freeing = true;
    MessageBeep(MB_ICONASTERISK);

    auto in = std::make_shared<FGJudge::Input>(std::move(g_in));
    g_in = {};
    g_ids.clear();
    in->w = kW, in->h = kH;

    // The screen's own word first, else the refresh each was due at.
    const auto known = [&](const auto& times, const auto& of) { return (size_t) std::count_if(times.begin(), times.end(), of) > in->shown.size() * 9 / 10; };
    const bool said = known(in->shown, [](const FGJudge::Shot& s) { return s.screen > 0.0; });
    const bool reckoned = !said && known(g_reckoned, [](double t) { return t > 0.0; });

    if (reckoned)
        for (size_t i = 0; i < in->shown.size() && i < g_reckoned.size(); ++i)
            in->shown[i].screen = g_reckoned[i];

    g_reckoned.clear();
    g_next = 0.0;
    const double span = in->shown.empty() ? 0.0 : in->shown.back().at - in->shown.front().at;
    const double drawn = g_drawn.size() > 10 && g_drawn.back() > g_drawn.front() ? (double) (g_drawn.size() - 1) / (g_drawn.back() - g_drawn.front()) : 0.0;
    const double shown = span > 0.0 ? (double) (in->shown.size() - 1) / span : 0.0;
    const double load = g_loads > 0 ? g_loadSum / g_loads : -1.0;
    std::string name = g_name;

    // Nobody's frames of ours: is there more on the screen than was drawn?
    if (!g_own)
    {
        in->made = drawn > 0.0 && shown > 1.4 * drawn;
        name = in->made ? "The game's own" : "None";
        in->game.clear();

        if (in->made)
            for (const double t : g_drawn)
            {
                FGJudge::Shot s;
                s.at = s.given = t;
                in->game.push_back(s);
            }
    }

    g_drawn.clear();

    std::thread(
        [in, name, drawn, shown, load, reckoned]
        {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            FGJudge::Result r;

            try
            {
                r = FGJudge::Run(*in);
            }
            catch (...)
            {
                LOG_ERROR("FG bench: out of memory");
            }

            std::lock_guard<std::mutex> lock(g_mutex);
            g_phase = Phase::Off;

            if (r.shownFps <= 0.0)
            {
                g_said = "Nothing measured: play with the menu closed until the second sound.";
                return;
            }

            const double fps = drawn > 0.0 ? drawn : r.drawnFps;
            Row row;
            row.name = name;

            if (in->made && fps > 0.0)
                row.name += std::format(" x{:.0f}", std::max(1.0, std::round(r.shownFps / fps)));

            SYSTEMTIME t {};
            GetLocalTime(&t);
            row.when = std::format("{:02}/{:02} {:02}:{:02}", t.wDay, t.wMonth, t.wHour, t.wMinute);
            const auto part = [](double v) { return v < 0.0 ? -1.0 : v * 100.0; };
            // The game's own frames are not to be found again in one another: the view turned further than is looked for, and what is
            // said of the made-up ones is not to be believed either.
            const bool fast = r.floor > 0.2;

            if (fast)
                LOG_INFO("FG bench: too fast, {:.1f}% of the drawn ones; ghosting {:.1f}%, unsteady {:.1f}%, detail {:.0f}% left out", r.floor * 100.0, r.wrong * 100.0,
                         r.jumps * 100.0, r.detail * 100.0), r.wrong = r.jumps = r.detail = r.dirt = -1.0;

            const double v[Columns] = { fps, r.shownFps, r.p95, r.p99, r.even * 100.0, r.latency, r.latency95, part(r.wrong), part(r.floor), part(r.jumps), part(r.detail), part(r.dirt), r.same * 100.0, load };
            std::copy(std::begin(v), std::end(v), row.v);
            Read();
            g_rows.push_back(row);
            Write();
            g_said = fast ? "The view turned too fast for the picture to be judged: measure again, half as fast."
                     : r.judged > 0 && r.wrong < 0.0 ? "The picture hardly moved: measure again while turning the view." : "";
            LOG_INFO("FG bench: {}: drawn {:.1f}, shown {:.1f}, p95 {:.1f}, p99 {:.1f}, even {:.0f}%, latency {:.1f} / {:.1f}, wrong {:.1f}% ({:.1f}% of drawn ones), unsteady {:.1f}%, detail {:.0f}%, still parts {:.2f}%, repeats {:.0f}%, GPU {:.0f}%; {} judged, {:.0f}% moving, timed on the screen: {}, reckoned from its refreshes: {}",
                     row.name, fps, r.shownFps, r.p95, r.p99, r.even * 100.0, r.latency, r.latency95, r.wrong * 100.0, r.floor * 100.0, r.jumps * 100.0, r.detail * 100.0, r.dirt * 100.0, r.same * 100.0, load, r.judged,
                     r.moving * 100.0, r.onScreen && !reckoned, reckoned);
        })
        .detach();
}

// Under g_mutex. True: this frame is to be kept.
bool Going(double now)
{
    if (g_phase == Phase::Waiting && now - g_from >= kDelay)
    {
        g_phase = Phase::Running;
        g_from = now;
        g_in = {}, g_ids.clear(), g_reckoned.clear(), g_next = 0.0, g_drawn.clear();
        g_loadSum = 0.0, g_loads = 0, g_loadAt = 0.0, g_own = false;
        g_name.clear();
        MessageBeep(MB_OK);
    }

    return g_phase == Phase::Running;
}
} // namespace

void FGBench::GameFrame(IDXGISwapChain* swapChain, ID3D12CommandQueue* queue)
{
    if (g_phase != Phase::Running || swapChain == nullptr)
        return;

    std::lock_guard<std::mutex> lock(g_mutex);
    const std::string name = NameNow();

    if (g_phase != Phase::Running || name.empty() || g_in.game.size() >= kMost)
        return;

    g_own = true;
    g_name = name;
    FGJudge::Shot s;
    s.given = Clock();
    s.at = g_gameBegan > 0.0 ? g_gameBegan : s.given;
    g_in.game.push_back(s);
    g_gameTaker.Take(swapChain, queue, g_in.game.size() - 1);
}

bool FGBench::HudlessOff() { return g_hudlessOff && Config::Instance()->FGDisableHudless.value_or_default(); }

void FGBench::WatchHudless(IDXGISwapChain* swapChain, ID3D12CommandQueue* queue, IFGFeature_Dx12* fg)
{
    // The thread of the game's Present only.
    static Taker taker;
    static std::vector<uint8_t> little[2];
    static double last = 0.0;
    static int looks = 0, all = 0, few = 0;
    static bool over = false;
    constexpr int kInARow = 6, kLooks = 240;

    if (over)
    {
        taker.Free();
        return;
    }

    auto* config = Config::Instance();

    // The player's own choice stands.
    if (config->FGDisableHudless.has_value())
        return;

    if (swapChain == nullptr || queue == nullptr || fg == nullptr || config->FGDisableHudless.value_or_default() || !fg->IsGenerating())
        return;

    static const bool reshade = ReShadeHere();

    if (!reshade)
    {
        over = true;
        return;
    }

    taker.Bring(
        [](size_t to, const uint8_t* rows)
        {
            little[to].resize((size_t) kW * kH);

            for (UINT y = 0; y < kH; ++y)
                memcpy(&little[to][(size_t) y * kW], rows + (size_t) y * kPitch, kW);
        });

    if (!little[0].empty() && !little[1].empty())
    {
        size_t apart = 0, lit = 0;

        for (size_t i = 0; i < little[0].size(); ++i)
        {
            const int a = little[0][i], b = little[1][i];

            // Black stays black whatever is done to the colours.
            if (std::max(a, b) < 10)
                continue;

            ++lit;
            apart += std::abs(a - b) >= 3;
        }

        little[0].clear(), little[1].clear();

        // A dark screen says nothing.
        if (lit > (size_t) kW * kH / 5)
        {
            all = apart > lit * 7 / 10 ? all + 1 : 0;
            few = apart < lit * 3 / 10 ? few + 1 : few;
            ++looks;
        }

        // Only the interface differed for a while: a menu that darkens the whole screen comes later, and is not the case.
        if (few >= 4)
            over = true;
        else if (all >= kInARow)
        {
            LOG_WARN("The whole screen differs from the picture without the interface (ReShade?): it is no longer given to the frame generation");
            config->FGDisableHudless.set_volatile_value(true);
            g_hudlessOff = true;
            over = true;
        }
        else if (looks >= kLooks)
            over = true;

        return;
    }

    const double now = Clock();

    if (now - last < 0.5)
        return;

    ID3D12Resource* picture = nullptr;
    D3D12_RESOURCE_STATES state {};
    bool taken = false;

    if (auto hudless = fg->GetResource(FG_ResourceType::HudlessColor))
    {
        picture = hudless->GetResource(), state = hudless->state;
        taken = taker.Take(picture, state, queue, 0);
    }

    if (taken)
    {
        last = now;
        taker.Take(swapChain, queue, 1);
    }
}

void FGBench::GameFrameDone()
{
    if (g_phase == Phase::Running || g_phase == Phase::Waiting)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_gameBegan = Clock();
    }
}

void FGBench::Drawn()
{
    if (g_phase != Phase::Running)
        return;

    std::lock_guard<std::mutex> lock(g_mutex);
    const double now = Clock();

    // Some games run the upscaler twice for one frame.
    if (g_drawn.empty() || now - g_drawn.back() > 0.002)
        g_drawn.push_back(now);
}

void FGBench::Shown(IDXGISwapChain* swapChain, ID3D12CommandQueue* queue)
{
    if (g_phase == Phase::Off && !g_freeing)
        return;

    std::lock_guard<std::mutex> lock(g_mutex);
    const double now = Clock();

    if (g_phase == Phase::Off || g_phase == Phase::Reckoning)
    {
        // What it needed on the GPU goes as soon as the GPU is done with it.
        if (g_freeing)
        {
            const bool a = g_shownTaker.Free(), b = g_gameTaker.Free();
            g_freeing = !(a && b);
        }

        return;
    }

    if (!Going(now))
        return;

    Bring();

    if (now - g_from >= kSeconds || g_in.shown.size() >= kMost)
    {
        Finish();
        return;
    }

    FGJudge::Shot s;
    s.at = now;
    s.given = g_shownBegan; // without frame generation: when the game began this one
    g_in.shown.push_back(s);
    g_ids.push_back(0);
    g_shownTaker.Take(swapChain, queue, g_in.shown.size() - 1);

    if (now - g_loadAt > 0.5)
    {
        g_loadAt = now;

        if (const double load = DlssNr::SideReader::Get().load; load >= 0.0)
            g_loadSum += load, ++g_loads;
    }
}

void FGBench::ShownDone(IDXGISwapChain* swapChain, UINT syncInterval)
{
    if (g_phase != Phase::Running && g_phase != Phase::Waiting)
        return;

    DXGI_FRAME_STATISTICS stats {};
    UINT last = 0;
    const bool id = swapChain->GetLastPresentCount(&last) == S_OK;
    const bool said = swapChain->GetFrameStatistics(&stats) == S_OK && stats.SyncQPCTime.QuadPart != 0;
    std::lock_guard<std::mutex> lock(g_mutex);
    g_shownBegan = Clock();

    if (g_phase != Phase::Running || g_ids.empty())
        return;

    if (id)
        g_ids.back() = last;

    // With V-Sync a frame waits for the screen's next refresh, one frame each. Reckoned from there, for the case where the
    // screen does not say when it showed them: XeFG hands over two at once, which are still shown one after the other.
    if (double refresh = 0.0, phase = 0.0; syncInterval > 0 && Refresh(refresh, phase))
    {
        const double at = g_in.shown.back().at;
        const double next = phase + (std::floor((at - phase) / refresh) + 1.0) * refresh;
        g_next = std::max(next, g_next + refresh * syncInterval);

        // Not further behind than the frames that can wait in line, whatever was missed.
        if (g_next > next + refresh * 4.0)
            g_next = next;

        g_reckoned.push_back(g_next);
    }
    else
        g_reckoned.push_back(0.0);

    // The last frame the screen has shown so far, and when.
    if (said)
        for (size_t k = g_ids.size(); k-- > 0 && k + 12 > g_ids.size();)
            if (g_ids[k] == stats.PresentCount && g_ids[k] != 0)
            {
                if (g_in.shown[k].screen <= 0.0)
                    g_in.shown[k].screen = std::max(Clock(stats.SyncQPCTime), g_in.shown[k].at);

                break;
            }
}

// Only before it begins: anything written over the game would be in the pictures.
int FGBench::Countdown()
{
    if (g_phase != Phase::Waiting)
        return -1;

    std::lock_guard<std::mutex> lock(g_mutex);
    return std::max(0, (int) std::ceil(kDelay - (Clock() - g_from)));
}

void FGBench::Draw()
{
    if (State::Instance().swapchainApi != API::DX12)
    {
        ImGui::TextWrapped("For Direct3D 12 games only.");
        return;
    }

    std::lock_guard<std::mutex> lock(g_mutex);
    Read();
    ImGui::TextWrapped("Measures the frame generation at work and keeps the result, to compare several. In the same place each time, with the same movement: close the menu, turn the view left and right"
                       " until the second sound. Once without any as well, to know where it starts from.");

    const Phase phase = g_phase;

    if (phase == Phase::Off)
    {
        if (ImGui::Button("Measure this frame generation"))
        {
            g_said.clear();
            g_from = Clock();
            g_phase = Phase::Waiting;
        }
    }
    else if (phase == Phase::Reckoning)
        ImGui::TextDisabled("Looking at the pictures: a few seconds more.");
    else if (ImGui::Button("Stop##fgbench"))
    {
        g_phase = Phase::Off;
        g_in = {}, g_ids.clear(), g_reckoned.clear(), g_next = 0.0, g_freeing = true;
    }
    else
    {
        ImGui::SameLine();
        ImGui::TextUnformatted("Close the menu.");
    }

    if (!g_said.empty())
        ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "%s", Lang::T(g_said.c_str()));

    if (g_rows.empty())
        return;

    struct Line
    {
        const char* name;
        const char* format;
        Column column;
        int better; // 1: more, -1: less, 0: says nothing by itself
        const char* tip;
    };
    static const Line lines[] = {
        { "FPS drawn by the game", "%.1f", FpsDrawn, 1, "What the game draws itself while the frame generation runs: every one takes some of it. How the game answers depends on this one, not on the FPS on screen." },
        { "FPS on screen", "%.1f", FpsShown, 0, "The made-up frames included." },
        { "Frame time, 95%", "%.1f ms", P95, -1, "From one frame on the screen to the next: 95 of 100 come at least this fast. Close to the average: smooth." },
        { "Frame time, 99%", "%.1f ms", P99, -1, "The same for 99 of 100: the hitches." },
        { "Evenness", "%.0f%%", Even, 1, "How many of the frames come within a fifth of the average." },
        { "Latency", "%.0f ms", Latency, -1, "From the start of a frame in the game to that frame on the screen. The mouse or the controller, and the screen's own delay, come on top and are the same for all.\nNot measured with the game's own frame generation." },
        { "Latency, 95%", "%.0f ms", Latency95, -1, "95 of 100 frames take no longer than this." },
        { "Ghosting and warping", "%.1f%%", Wrong, -1, "Of what moves in the made-up frames, how much is in neither of the drawn frames around them: doubled edges, bent walls, smears.\nNever 0: scenery coming into view and grain count as well." },
        { "Unsteady", "%.1f%%", Jumps, -1, "How much of the picture loses its light or its detail in every made-up frame and gets it back in the next: seen as a flicker, or as edges that tremble." },
        { "Detail in motion", "%.0f%%", Detail, 1, "How much fine detail the made-up frames have where something moves, next to the drawn ones. Low: blurred while moving." },
        { "Interface and still parts", "%.2f%%", Dirt, -1, "How much of what stands still changes in the made-up frames all the same: text, map, crosshair." },
        { "Repeated frames", "%.0f%%", Repeats, -1, "Frames that show nothing new while the picture moves. They count for the FPS and not for the eye." },
        { "GPU load", "%.0f%%", Gpu, 0, "Near 100% the frames no longer come evenly." },
    };

    int gone = -1;
    // The last ones measured, as many as there is room for.
    const int most = std::clamp((int) (ImGui::GetContentRegionAvail().x / (ImGui::GetFontSize() * 7.0f)) - 1, 1, 5);
    const int first = std::max(0, (int) g_rows.size() - most), count = (int) g_rows.size() - first;

    if (ImGui::BeginTable("fgbench", count + 1, ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchSame))
    {
        ImGui::TableNextRow();
        ImGui::TableNextColumn();

        for (int c = 0; c < count; ++c)
        {
            const Row& r = g_rows[(size_t) (first + c)];
            ImGui::TableNextColumn();
            // "x2" behind it stays as it is.
            constexpr std::string_view kOwn = "The game's own";
            const std::string title = r.name.starts_with(kOwn) ? Lang::T(kOwn.data()) + r.name.substr(kOwn.size()) : r.name;
            ImGui::TextWrapped("%s", title.c_str());
            ImGui::TextDisabled("%s", r.when.c_str());
            ImGui::PushID(c);

            if (ImGui::SmallButton("Remove"))
                gone = first + c;

            ImGui::PopID();
        }

        for (const Line& l : lines)
        {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextWrapped("%s", Lang::T(l.name));

            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("%s", Lang::T(l.tip));

            double best = l.better > 0 ? -1e9 : 1e9;
            int told = 0;

            for (int c = 0; c < count; ++c)
                if (const double v = g_rows[(size_t) (first + c)].v[l.column]; v >= 0.0)
                    best = l.better > 0 ? std::max(best, v) : std::min(best, v), ++told;

            for (int c = 0; c < count; ++c)
            {
                const double v = g_rows[(size_t) (first + c)].v[l.column];
                ImGui::TableNextColumn();

                if (v < 0.0)
                    ImGui::TextDisabled("-");
                else if (l.better != 0 && told > 1 && std::fabs(v - best) <= 0.03 * std::max(std::fabs(best), 1.0)) // as good as the best
                    ImGui::TextColored(ImVec4(0.4f, 0.85f, 0.4f, 1.0f), l.format, v);
                else
                    ImGui::Text(l.format, v);
            }
        }

        ImGui::EndTable();
    }

    ImGui::TextDisabled("Green: the best of each line, and what is as good.");

    if (gone >= 0)
    {
        g_rows.erase(g_rows.begin() + gone);
        Write();
    }
}
