#include "pch.h"
#include "DlssNr_Film_Dx12.h"
#include <dlssnr/DlssNr_Clip.h>
#include <dlssnr/DlssNr_Look.h>
#include <dlssnr/DlssNr_GpuTrace.h>
#include "../Shader_Common.h"

#include <algorithm>
#include <condition_variable>
#include <cmath>
#include <format>
#include <memory>
#include <mutex>
#include <thread>

static const char* kFilmHlsl = R"(
cbuffer C : register(b0)
{
    uint2 Origin; uint2 Size; uint2 Full; uint2 DepthSize;
    uint2 MotionSize; float2 MvToUv;
    float Reversed; float3 Pad;
};
Texture2D<float4> A : register(t0);
Texture2D<float4> B : register(t1);
RWTexture2D<float4> Out : register(u0);

[numthreads(8, 8, 1)]
void Picture(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Size)) return;
    Out[id.xy] = float4(max(A.Load(int3(id.xy + Origin, 0)).rgb, 0.0), 1.0);
}

// The whole screen, small: to see where the area is.
[numthreads(8, 8, 1)]
void Whole(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Size)) return;
    float3 sum = 0.0;
    for (uint k = 0; k < 16; ++k)
    {
        float2 at = (float2(id.xy) + (float2(k & 3, k >> 2) + 0.5) * 0.25) / float2(Size);
        sum += max(A.Load(int3(min(uint2(at * float2(Full)), Full - 1), 0)).rgb, 0.0);
    }
    Out[id.xy] = float4(sum / 16.0, 1.0);
}

// Where it was last frame, less where it is, in parts of the screen; and how far, as a power of two.
[numthreads(8, 8, 1)]
void Place(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Size)) return;
    float2 uv = (float2(Origin) + (float2(id.xy) + 0.5) * 3.0) / float2(Full);
    float d = A.Load(int3(min(uint2(uv * float2(DepthSize)), DepthSize - 1), 0)).r;
    float2 m = B.Load(int3(min(uint2(uv * float2(MotionSize)), MotionSize - 1), 0)).xy * MvToUv;
    Out[id.xy] = float4(m, -log2(max(Reversed > 0.5 ? d : 1.0 - d, 1e-7)), 0.0);
}
)";

static DXGI_FORMAT FilmViewFormat(DXGI_FORMAT f)
{
    switch (f)
    {
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R16_TYPELESS: return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS: return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    default: return f;
    }
}

static void FilmBarrier(ID3D12GraphicsCommandList* list, ID3D12Resource* r, D3D12_RESOURCE_STATES from,
                        D3D12_RESOURCE_STATES to)
{
    if (from == to)
        return;

    D3D12_RESOURCE_BARRIER b {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to };
    list->ResourceBarrier(1, &b);
}

static constexpr auto kFilmRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
static constexpr auto kFilmRest = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

std::atomic<int> DlssNrFilm_Dx12::s_saving = 0;

static std::mutex s_lookMutex;
static std::vector<double> s_look, s_details;
static std::vector<DlssNrLook::Why> s_why;
static bool s_lookReady = false;

bool DlssNrFilm_Dx12::TakeLook(std::vector<double>& differs, std::vector<double>& details, std::vector<DlssNrLook::Why>* why)
{
    std::lock_guard<std::mutex> lock(s_lookMutex);

    if (!s_lookReady)
        return false;

    s_lookReady = false;
    differs = std::move(s_look);
    details = std::move(s_details);

    if (why != nullptr)
        *why = std::move(s_why);

    return true;
}

struct DlssNrFilm_Dx12::Reel
{
    static constexpr unsigned int kBuffers = 16;
    static constexpr unsigned int kBehind = 10; // frames after which the GPU is certainly done: there is no fence here

    ID3D12Resource* buffer[kBuffers] {};
    const uint8_t* mapped[kBuffers] {};
    size_t bytes = 0;
    size_t little = 0; // what comes first in the buffer, the small pictures: all that a small frame has
    std::vector<char> whole; // set before the frame is handed over
    std::vector<std::vector<uint8_t>> plain; // a frame each; empty when there was no memory for it

    std::mutex mutex;
    std::condition_variable changed;
    unsigned int handed = 0, copied = 0;
    bool over = false;

    ~Reel()
    {
        for (unsigned int i = 0; i < kBuffers; ++i)
        {
            if (buffer[i] == nullptr)
                continue;

            if (mapped[i] != nullptr)
            {
                const D3D12_RANGE none {};
                buffer[i]->Unmap(0, &none);
            }

            buffer[i]->Release();
        }
    }

    static void Run(std::shared_ptr<Reel> r)
    {
        for (;;)
        {
            unsigned int i;

            {
                std::unique_lock<std::mutex> lock(r->mutex);
                r->changed.wait(lock, [&] { return r->copied < r->handed || r->over; });

                if (r->copied >= r->handed)
                    return;

                i = r->copied;
            }

            try
            {
                const uint8_t* from = r->mapped[i % kBuffers];
                r->plain[i].assign(from, from + (r->whole[i] ? r->bytes : r->little));
            }
            catch (...)
            {
                r->plain[i] = {};
            }

            {
                std::lock_guard<std::mutex> lock(r->mutex);
                ++r->copied;
            }

            r->changed.notify_all();
        }
    }
};

void DlssNrFilm_Dx12::Hand(unsigned int upTo)
{
    if (_reel == nullptr || upTo <= _handed)
        return;

    _handed = upTo;

    {
        std::lock_guard<std::mutex> lock(_reel->mutex);
        _reel->handed = upTo;
    }

    _reel->changed.notify_all();
}

// The area in pixels: even, inside the screen, and worth filming.
static void FilmPixels(unsigned int width, unsigned int height, const DlssNrFilm_Dx12::Area& a, unsigned int (&origin)[2],
                       unsigned int (&size)[2])
{
    const float at[2] = { a.x, a.y }, part[2] = { a.width, a.height };
    const unsigned int full[2] = { width, height };

    for (int i = 0; i < 2; ++i)
    {
        size[i] = std::clamp((unsigned int) std::lround(part[i] * (float) full[i]), 64u, std::max(full[i], 64u)) & ~1u;
        origin[i] = (unsigned int) std::lround(std::clamp(at[i], 0.0f, 1.0f) * (float) full[i]) & ~1u;
        origin[i] = std::min(origin[i], full[i] - std::min(size[i], full[i]));
    }
}

unsigned long long DlssNrFilm_Dx12::FrameBytes(unsigned int width, unsigned int height, const Area& area)
{
    unsigned int origin[2], size[2];
    FilmPixels(width, height, area, origin, size);
    // Two pictures of four bytes, the places in nine times fewer texels of eight, the whole screen small. Rows are padded.
    const unsigned long long texels = (unsigned long long) (size[0] + 32) * size[1];
    return texels * 8 + texels * 8 / 9 + 640ull * 360 * 4;
}

unsigned long long DlssNrFilm_Dx12::SmallBytes(unsigned int width, unsigned int height)
{
    const unsigned int h = std::min(height, 360u);
    return ((unsigned long long) width * h / std::max(height, 1u) + 64) * h * 8;
}

DlssNrFilm_Dx12::~DlssNrFilm_Dx12()
{
    LetGo();
    IUnknown* all[] = { _root, _pso[0], _pso[1], _pso[2], _heap };

    for (IUnknown* u : all)
        if (u != nullptr)
            u->Release();
}

void DlssNrFilm_Dx12::LetGo()
{
    for (auto*& t : _tex)
    {
        if (t != nullptr)
            t->Release();

        t = nullptr;
    }

    if (_reel != nullptr)
    {
        {
            std::lock_guard<std::mutex> lock(_reel->mutex);
            _reel->over = true;
        }

        _reel->changed.notify_all();
        _reel.reset(); // let go by the last thread that needs it
    }

    _notes.clear();
    _has.clear();
}

bool DlssNrFilm_Dx12::Init(ID3D12Device* device)
{
    if (_heap != nullptr)
        return _device == device;

    _device = device;

    D3D12_DESCRIPTOR_RANGE ranges[2] {};
    ranges[0] = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0 };
    ranges[1] = { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 2 };

    D3D12_ROOT_PARAMETER params[2] {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable = { 2, ranges };
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants = { 0, 0, sizeof(Constants) / 4 };

    D3D12_ROOT_SIGNATURE_DESC rs { 2, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
    ID3DBlob* blob = nullptr;
    ID3DBlob* error = nullptr;
    HRESULT hr = D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error);

    if (SUCCEEDED(hr))
        hr = device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&_root));

    if (blob != nullptr)
        blob->Release();

    if (error != nullptr)
        error->Release();

    if (FAILED(hr))
        return false;

    const char* entries[3] = { "Picture", "Whole", "Place" };

    for (int i = 0; i < 3; ++i)
    {
        ID3DBlob* cs = CompileShader(kFilmHlsl, entries[i], "cs_5_0");

        if (cs == nullptr)
            return false;

        D3D12_COMPUTE_PIPELINE_STATE_DESC pd {};
        pd.pRootSignature = _root;
        pd.CS = { cs->GetBufferPointer(), cs->GetBufferSize() };
        hr = device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&_pso[i]));
        cs->Release();

        if (FAILED(hr))
            return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC hd { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSlots * kViews,
                                    D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
    return SUCCEEDED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&_heap)));
}

bool DlssNrFilm_Dx12::Start(ID3D12Device* device, unsigned int width, unsigned int height, const Area& area,
                            unsigned int frames, const std::filesystem::path& path, const std::string& notes, bool asked)
{
    if (_on || Saving() || frames < 2 || !Init(device))
        return false;

    LetGo();
    _full[0] = width, _full[1] = height;
    FilmPixels(width, height, area, _origin, _size[kSeen]);

    for (int i = 0; i < 2; ++i)
    {
        _size[kGame][i] = _size[kSeen][i];
        _size[kPlace][i] = (_size[kSeen][i] + 2) / 3;
    }

    _size[kWhole][1] = std::min(height, 360u);
    _size[kWhole][0] = (unsigned int) std::lround((double) width * _size[kWhole][1] / height);

    _size[kSmall][0] = _size[kWhole][0], _size[kSmall][1] = _size[kWhole][1];

    static constexpr DXGI_FORMAT kFormats[kParts] = { DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                                      DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R11G11B10_FLOAT };
    UINT64 at = 0, little = 0;

    // The small ones first.
    for (int p : { kWhole, kSmall, kPlace, kSeen, kGame })
    {
        if (p == kSmall && !asked)
            continue;

        if (p == kPlace)
            little = at;

        D3D12_HEAP_PROPERTIES heap {};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d {};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = _size[p][0];
        d.Height = _size[p][1];
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.Format = kFormats[p];
        d.SampleDesc.Count = 1;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, kFilmRest, nullptr,
                                                   IID_PPV_ARGS(&_tex[p]))))
        {
            LetGo();
            return false;
        }

        UINT64 bytes = 0;
        device->GetCopyableFootprints(&d, 0, 1, at, &_layout[p], nullptr, nullptr, &bytes);
        at = (_layout[p].Offset + bytes + 511) & ~511ull;
    }

    _reel = std::make_shared<Reel>();
    _reel->bytes = (size_t) at;
    _reel->little = (size_t) little;
    _reel->whole.assign(frames, 1);

    for (unsigned int i = 0; i < Reel::kBuffers; ++i)
    {
        D3D12_HEAP_PROPERTIES heap {};
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC d {};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = at;
        d.Height = 1;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        void* mapped = nullptr;

        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST,
                                                   nullptr, IID_PPV_ARGS(&_reel->buffer[i]))) ||
            FAILED(_reel->buffer[i]->Map(0, nullptr, &mapped)) || mapped == nullptr)
        {
            LetGo();
            return false;
        }

        _reel->mapped[i] = (const uint8_t*) mapped;
    }

    _reel->plain.resize(frames);
    _notes.assign(frames, {});
    _has.assign(frames, 0);
    _handed = 0;
    std::thread(Reel::Run, _reel).detach();
    _path = path;
    _text = notes;
    _taken = 0;
    _last = frames;
    _wait = 12; // asking for memory holds the game up: let it catch its breath
    _over = 0;
    _open = false;
    _asked = asked;
    _want = 0;
    _full1 = true;
    _steps.clear();
    _on = true;
    LOG_INFO("DLSS-NR film: up to {} frames of {}x{} at {},{}", _last, _size[kSeen][0], _size[kSeen][1], _origin[0],
             _origin[1]);
    return true;
}

void DlssNrFilm_Dx12::Take(ID3D12GraphicsCommandList* list, int part, ID3D12Resource* a, ID3D12Resource* b, Constants c)
{
    const UINT step = _device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const UINT base = (_slot++ % kSlots) * kViews;
    auto cpu = _heap->GetCPUDescriptorHandleForHeapStart();
    auto gpu = _heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (SIZE_T) base * step;
    gpu.ptr += (UINT64) base * step;

    for (ID3D12Resource* r : { a, b != nullptr ? b : a })
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC v {};
        v.Format = FilmViewFormat(r->GetDesc().Format);
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2D.MipLevels = 1;
        _device->CreateShaderResourceView(r, &v, cpu);
        cpu.ptr += step;
    }

    _device->CreateUnorderedAccessView(_tex[part], nullptr, nullptr, cpu);

    for (int i = 0; i < 2; ++i)
    {
        c.origin[i] = _origin[i];
        c.size[i] = _size[part][i];
        c.full[i] = _full[i];
    }

    DlssNr::GpuTrace::Mark(list, L"film");
    list->SetDescriptorHeaps(1, &_heap);
    list->SetComputeRootSignature(_root);
    list->SetComputeRootDescriptorTable(0, gpu);
    list->SetComputeRoot32BitConstants(1, sizeof(Constants) / 4, &c, 0);
    list->SetPipelineState(_pso[part == kWhole || part == kSmall ? 1 : part == kPlace ? 2 : 0]);
    list->Dispatch((c.size[0] + 7) / 8, (c.size[1] + 7) / 8, 1);

    D3D12_TEXTURE_COPY_LOCATION from {}, to {};
    from.pResource = _tex[part];
    from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    to.pResource = _reel->buffer[_taken % Reel::kBuffers];
    to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    to.PlacedFootprint = _layout[part];
    FilmBarrier(list, _tex[part], kFilmRest, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    FilmBarrier(list, _tex[part], D3D12_RESOURCE_STATE_COPY_SOURCE, kFilmRest);
    _has[_taken] |= 1 << part;
}

void DlssNrFilm_Dx12::Before(ID3D12GraphicsCommandList* list, ID3D12Resource* picture, D3D12_RESOURCE_STATES state)
{
    if (!_on)
        return;

    _open = false;

    if (_taken >= _last)
    {
        // Mapped once the GPU is certainly past the last copy: this path has no fence.
        if (++_over > Reel::kBehind)
            Save();

        return;
    }

    if (_wait > 0)
    {
        --_wait;
        return;
    }

    if (_asked && _want == 0)
        return;

    const D3D12_RESOURCE_DESC d = picture->GetDesc();

    // Another size: the area is no longer where it was.
    if (d.Width != _full[0] || d.Height != _full[1])
    {
        Stop();
        return;
    }

    // What the GPU is done with goes to plain memory, and the buffer this frame takes has to be empty by now.
    if (_taken >= Reel::kBehind)
        Hand(_taken - Reel::kBehind + 1);

    if (_taken >= Reel::kBuffers)
    {
        std::unique_lock<std::mutex> lock(_reel->mutex);

        if (!_reel->changed.wait_for(lock, std::chrono::milliseconds(50),
                                     [&] { return _reel->copied + Reel::kBuffers > _taken; }))
            return; // this one is left out
    }

    _full1 = !_asked || _fullNext;
    FilmBarrier(list, picture, state, kFilmRead);

    if (_full1)
        Take(list, kGame, picture, nullptr, {});

    if (_asked)
        Take(list, kSmall, picture, nullptr, {});

    FilmBarrier(list, picture, kFilmRead, state);
    _open = true;
}

void DlssNrFilm_Dx12::Place(ID3D12GraphicsCommandList* list, const Places& p)
{
    if (!_open || !_full1 || (_has[_taken] & (1 << kPlace)) != 0 || p.depth == nullptr || p.motion == nullptr)
        return;

    Constants c {};

    for (int i = 0; i < 2; ++i)
    {
        c.depthSize[i] = std::max(p.depthSize[i], 1u);
        c.motionSize[i] = std::max(p.motionSize[i], 1u);
        c.mvToUv[i] = p.mvToUv[i];
    }

    c.reversed = p.depthReversed ? 1.0f : 0.0f;
    Take(list, kPlace, p.depth, p.motion, c);
}

void DlssNrFilm_Dx12::After(ID3D12GraphicsCommandList* list, ID3D12Resource* picture, D3D12_RESOURCE_STATES state,
                            const Note& note)
{
    if (!_open)
        return;

    FilmBarrier(list, picture, state, kFilmRead);

    if (_full1)
        Take(list, kSeen, picture, nullptr, {});

    Take(list, kWhole, picture, nullptr, {});
    FilmBarrier(list, picture, kFilmRead, state);
    _notes[_taken] = note;
    _notes[_taken].step = _step;
    _reel->whole[_taken] = _full1 ? 1 : 0;
    _open = false;
    _fullNext = false;

    if (_want > 0)
        --_want;

    ++_taken;
}

// On threads of their own: packing takes several times as long as filming did. Written in order, by one of them.
void DlssNrFilm_Dx12::Save()
{
    struct Job
    {
        std::shared_ptr<Reel> reel;
        std::vector<unsigned char> has;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout[kParts];
        unsigned int size[kParts][2];
        std::filesystem::path path;
        std::string text, manifest;

        std::vector<DlssNrLook::Frame> look; // the small pictures of a film with Ask, smaller still
        DlssNrLook::Size lookSize;
        std::vector<int> best;
        bool same = false;

        std::vector<std::vector<uint8_t>> done[kParts];
        std::vector<char> ready;
        std::atomic<unsigned int> next = 0;
        std::atomic<unsigned int> written = 0;
        std::atomic<bool> failed = false;
        std::mutex mutex;
        std::condition_variable changed;
    };

    auto job = std::make_shared<Job>();
    const unsigned int count = _taken;

    std::string kinds, speeds, times, whites, steps;

    for (unsigned int i = 0; i < count; ++i)
    {
        const char* sep = i == 0 ? "" : ", ";
        kinds += std::format("{}{}", sep, _notes[i].kind);
        speeds += std::format("{}{:.2f}", sep, _notes[i].speed);
        times += std::format("{}{:.2f}", sep, _notes[i].ms);
        whites += std::format("{}{:.6f}", sep, _notes[i].white);
        steps += std::format("{}{}", sep, _notes[i].step);
    }

    job->manifest = std::format("{{\"film\": true, \"frames\": {}, \"width\": {}, \"height\": {}, \"area\": [{}, {}, {}, {}], "
                                "\"kinds\": [{}], \"speeds\": [{}], \"ms\": [{}], \"white_points\": [{}]{}}}\n",
                                count, _full[0], _full[1], _origin[0], _origin[1], _size[kSeen][0], _size[kSeen][1], kinds,
                                speeds, times, whites,
                                _asked ? std::format(", \"step\": [{}], \"steps\": [{}]", steps, _steps) : std::string());
    job->text = _text;
    job->path = _path;
    std::copy(std::begin(_layout), std::end(_layout), job->layout);
    std::copy(&_size[0][0], &_size[0][0] + kParts * 2, &job->size[0][0]);
    job->has = _has;
    job->has.resize(count);
    Hand(count);
    job->reel = _reel;
    job->ready.assign(count, 0);

    if (_asked)
    {
        job->look.resize(count);
        job->best = _best;
        job->same = _same;
        job->lookSize = { (int) _size[kSmall][0] / 2, (int) _size[kSmall][1] / 2 };

        for (unsigned int i = 0; i < count; ++i)
            job->look[i].step = _notes[i].step;
    }

    for (auto& d : job->done)
        d.resize(count);

    LetGo();
    _on = false;

    if (count == 0)
        return;

    ++s_saving;
    using Kind = DlssNr::ClipWriter::Kind;
    static constexpr const char* kNames[kParts] = { "seen", "game", "place", "whole", "small" };
    static constexpr Kind kKinds[kParts] = { Kind::R11G11B10, Kind::R11G11B10, Kind::Four16, Kind::R11G11B10, Kind::R11G11B10 };

    auto pack = [job, count]()
    {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);

        for (;;)
        {
            const unsigned int i = job->next++;

            if (i >= count)
                return;

            // Not too far ahead of the disk.
            {
                std::unique_lock<std::mutex> lock(job->mutex);
                job->changed.wait(lock, [&] { return job->failed || i < job->written + 24; });
            }

            {
                std::unique_lock<std::mutex> lock(job->reel->mutex);
                job->reel->changed.wait(lock, [&] { return job->reel->copied > i; });
            }

            std::vector<uint8_t> frame = std::move(job->reel->plain[i]);

            try
            {
                if (!frame.empty() && !job->look.empty() && ((job->has[i] >> kSmall) & 1) != 0 && ((job->has[i] >> kWhole) & 1) != 0)
                {
                    DlssNrLook::Size size;
                    auto light = [&](int p)
                    { return DlssNrLook::Light(frame.data() + job->layout[p].Offset, job->layout[p].Footprint.RowPitch, (int) job->size[p][0], (int) job->size[p][1], size); };
                    job->look[i].game = light(kSmall);
                    job->look[i].seen = light(kWhole);

                    if (((job->has[i] >> kSeen) & 1) != 0 && ((job->has[i] >> kGame) & 1) != 0)
                        job->look[i].detail = DlssNrLook::Detail(frame.data() + job->layout[kSeen].Offset, job->layout[kSeen].Footprint.RowPitch,
                                                                 frame.data() + job->layout[kGame].Offset, job->layout[kGame].Footprint.RowPitch,
                                                                 (int) job->size[kSeen][0], (int) job->size[kSeen][1]);
                }

                if (!job->failed && !frame.empty() && !job->path.empty())
                {
                    for (int p = 0; p < kParts; ++p)
                        if ((job->has[i] >> p) & 1)
                            job->done[p][i] = DlssNr::ClipWriter::Packed(
                                kKinds[p], job->size[p][0], job->size[p][1],
                                frame.data() + job->layout[p].Offset, job->layout[p].Footprint.RowPitch);
                }
            }
            catch (...)
            {
                job->failed = true;
            }

            std::lock_guard<std::mutex> lock(job->mutex);
            job->ready[i] = 1;
            job->changed.notify_all();
        }
    };

    const unsigned int threads = std::clamp(std::thread::hardware_concurrency() / 3, 1u, 4u);

    for (unsigned int t = 0; t < threads; ++t)
        std::thread(pack).detach();

    std::thread(
        [job, count]()
        {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);

            auto look = [&job]()
            {
                if (job->look.empty())
                    return;

                int steps = 0;

                for (const auto& f : job->look)
                    steps = std::max(steps, f.step + 1);

                auto details = DlssNrLook::Details(job->look, steps, job->best);
                std::vector<DlssNrLook::Why> why;
                std::vector<double> differs;

                if (!job->same || job->best.empty() || !DlssNrLook::Same(job->look, job->lookSize, steps, job->best.front(), differs, why))
                    differs = DlssNrLook::Differs(job->look, job->lookSize, steps, job->best, &why);

                std::lock_guard<std::mutex> lock(s_lookMutex);
                s_look = std::move(differs), s_details = std::move(details), s_why = std::move(why);
                s_lookReady = true;
            };

            try
            {
                // Only to be looked at.
                if (job->path.empty())
                {
                    for (unsigned int i = 0; i < count; ++i)
                    {
                        std::unique_lock<std::mutex> lock(job->mutex);
                        job->changed.wait(lock, [&] { return job->ready[i] != 0; });
                        ++job->written;
                        job->changed.notify_all();
                    }

                    look();
                    --s_saving;
                    return;
                }

                std::error_code error;
                std::filesystem::create_directories(job->path.parent_path(), error);
                DlssNr::ClipWriter clip(job->path);
                clip.Text("manifest", job->manifest);
                clip.Text("settings", job->text);

                for (unsigned int i = 0; i < count; ++i)
                {
                    {
                        std::unique_lock<std::mutex> lock(job->mutex);
                        job->changed.wait(lock, [&] { return job->ready[i] != 0; });
                    }

                    for (int p = 0; p < kParts; ++p)
                    {
                        if (!job->done[p][i].empty())
                            clip.Append(kNames[p], i, kKinds[p], job->size[p][0], job->size[p][1], job->done[p][i]);

                        job->done[p][i] = {};
                    }

                    {
                        std::lock_guard<std::mutex> lock(job->mutex);
                        ++job->written;
                    }

                    job->changed.notify_all();

                    if (!clip.Good())
                        job->failed = true;
                }

                look();

                if (job->failed || !clip.Finish())
                    LOG_ERROR("DLSS-NR film: could not write {}", job->path.string());
            }
            catch (...)
            {
                std::lock_guard<std::mutex> lock(job->mutex);
                job->failed = true;
                job->changed.notify_all();
            }

            --s_saving;
        })
        .detach();
}
