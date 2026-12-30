#include "pch.h"
#include "DlssNr_Replay_Dx12.h"

#include <algorithm>
#include <cstdint>

static constexpr auto kReplayRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
static constexpr int kReplayBehind = 12; // frames after which the GPU is certainly done: there is no fence here

// What a copy of it can be made into and read from. Unknown: this format is not played again.
static DXGI_FORMAT ReplayFormat(DXGI_FORMAT f, bool& known)
{
    known = true;

    switch (f)
    {
    // Depth with a stencil: the first plane is the depth, 32 bits of it.
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R16_UNORM: return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_R32G32_TYPELESS: return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R16G16_SNORM:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R16_SNORM:
    case DXGI_FORMAT_R32G32B32_FLOAT:
    case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_SNORM:
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_SNORM: return f;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    // 24 bits of depth, which cannot be laid into a texture without a stencil: made into 32 of them once they are kept.
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: return DXGI_FORMAT_R32_FLOAT;
    default: known = false; return f;
    }
}

static bool ReplayIs24(DXGI_FORMAT f)
{
    return f == DXGI_FORMAT_R24G8_TYPELESS || f == DXGI_FORMAT_D24_UNORM_S8_UINT || f == DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
}

static void ReplayBarrier(ID3D12GraphicsCommandList* list, ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
    if (from == to)
        return;

    D3D12_RESOURCE_BARRIER b {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to };
    list->ResourceBarrier(1, &b);
}

DlssNrReplay_Dx12::~DlssNrReplay_Dx12()
{
    // Not released: the GPU may be reading them, and the game is on its way out.
}

void DlssNrReplay_Dx12::Fail(const char* why)
{
    LOG_INFO("DLSS-NR replay: not used, {}", why);
    LetGo();
    _mode = Mode::Failed;
}

bool DlssNrReplay_Dx12::Record()
{
    LetGo();
    _at = 0;
    _unreadable = false;
    MEMORYSTATUSEX memory { sizeof(memory) };

    // Some 30 to 50 MB a frame at 2560 x 1440.
    if (!GlobalMemoryStatusEx(&memory) || memory.ullAvailPhys < 3'000'000'000ull)
    {
        Fail("too little of the computer's memory is free");
        return false;
    }

    _mode = Mode::Recording;
    return true;
}

void DlssNrReplay_Dx12::Play()
{
    if (_mode == Mode::Ready || _mode == Mode::Playing)
        _mode = Mode::Playing, _at = 0;
}

void DlssNrReplay_Dx12::LetGo()
{
    for (Kept& k : _kept)
        if (k.buffer != nullptr)
            _old.emplace_back(k.buffer, kReplayBehind);

    _kept.clear();

    for (auto& ring : _guide)
        for (ID3D12Resource*& r : ring)
        {
            if (r != nullptr)
                _old.emplace_back(r, kReplayBehind);

            r = nullptr;
        }

    if (_mode == Mode::Playing)
        _after = true;

    _mode = Mode::Off;
    _bytes = 0;
}

// What it looks like, and room for it.
bool DlssNrReplay_Dx12::Shape(ID3D12Device* device, ID3D12Resource* const (&from)[kParts])
{
    unsigned long long at = 0;
    static constexpr const char* kNames[kParts] = { "picture", "depth", "motion", "exposure" };
    // The exposure alone can do without: the game's own is there while the rest is played.
    auto without = [&](int p)
    {
        LOG_INFO("DLSS-NR replay: the {} is of a kind that cannot be kept: format {}, dimension {}, samples {}, {} x {}", kNames[p], (int) _part[p].desc.Format,
                 (int) _part[p].desc.Dimension, _part[p].desc.SampleDesc.Count, _part[p].desc.Width, _part[p].desc.Height);
        return p == kExposure;
    };

    for (int p = 0; p < kParts; ++p)
    {
        Part& part = _part[p];
        part = {};

        if (from[p] == nullptr)
        {
            if (p == kExposure)
                continue;

            return false;
        }

        part.desc = from[p]->GetDesc();

        if (part.desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || part.desc.SampleDesc.Count != 1)
        {
            if (without(p))
                continue;

            return false;
        }

        bool known = false;
        const DXGI_FORMAT readable = ReplayFormat(part.desc.Format, known);

        // The picture goes back to where it came from: whatever it is, it is the same there.
        if (p != kPicture && !known)
        {
            if (without(p))
                continue;

            return false;
        }

        UINT64 bytes = 0;
        device->GetCopyableFootprints(&part.desc, 0, 1, 0, &part.layout, nullptr, nullptr, &bytes);

        if (bytes == 0 || bytes == UINT64_MAX)
        {
            if (without(p))
                continue;

            return false;
        }

        // 24 bits go out as the 32 they are laid in, and are made into a number later.
        part.as24 = p != kPicture && ReplayIs24(part.desc.Format);
        part.out = part.as24 ? part.layout.Footprint.Format : p == kPicture ? part.layout.Footprint.Format : readable;

        if (p != kPicture)
            part.layout.Footprint.Format = readable;

        part.layout.Offset = at;
        at += (bytes + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1) & ~(unsigned long long) (D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1);
        part.there = true;
    }

    _bytes = at;
    // Never more than a gigabyte and a half in all.
    return _bytes > 0 && _bytes * kFrames <= 1'500'000'000ull;
}

bool DlssNrReplay_Dx12::Fits(ID3D12Resource* const (&from)[kParts]) const
{
    for (int p = 0; p < kParts; ++p)
    {
        // Another exposure texture on another frame says nothing: its own is played.
        if (p == kExposure)
            continue;

        if (from[p] == nullptr)
            return false;

        const auto d = from[p]->GetDesc();

        if (d.Width != _part[p].desc.Width || d.Height != _part[p].desc.Height || d.Format != _part[p].desc.Format)
            return false;
    }

    return true;
}

void DlssNrReplay_Dx12::Done()
{
    _mode = Mode::Ready;
    LOG_INFO("DLSS-NR replay: {} frames kept, {:.0f} MB, formats {} {} {} {}", _kept.size(), (double) (_bytes * _kept.size()) / 1e6, (int) _part[kPicture].desc.Format,
             (int) _part[kDepth].desc.Format, (int) _part[kMotion].desc.Format, _part[kExposure].there ? (int) _part[kExposure].desc.Format : 0);
}

// 24 bits, the low ones of 32, into the number they stand for, in their place.
bool DlssNrReplay_Dx12::Widen()
{
    for (Kept& kept : _kept)
    {
        void* mapped = nullptr;

        if (FAILED(kept.buffer->Map(0, nullptr, &mapped)) || mapped == nullptr)
            return false;

        for (const Part& part : _part)
        {
            if (!part.there || !part.as24)
                continue;

            for (UINT y = 0; y < part.layout.Footprint.Height; ++y)
            {
                uint8_t* row = (uint8_t*) mapped + part.layout.Offset + (size_t) y * part.layout.Footprint.RowPitch;
                uint32_t* whole = (uint32_t*) row;
                float* number = (float*) row;

                for (UINT x = 0; x < part.layout.Footprint.Width; ++x)
                {
                    const uint32_t v = whole[x] & 0xFFFFFFu;
                    number[x] = (float) ((double) v / 16777215.0);
                }
            }
        }

        kept.buffer->Unmap(0, nullptr);
    }

    return true;
}

void DlssNrReplay_Dx12::Frame(ID3D12GraphicsCommandList* list, ID3D12Resource* picture, D3D12_RESOURCE_STATES pictureState,
                              D3D12_RESOURCE_STATES guideState, ID3D12Resource*& depth, ID3D12Resource*& motion, DlssNrFrameInfo& info)
{
    for (size_t i = _old.size(); i-- > 0;)
        if (--_old[i].second <= 0)
        {
            _old[i].first->Release();
            _old.erase(_old.begin() + (ptrdiff_t) i);
        }

    // Back to the game: nothing of what was played may be carried into it.
    if (_after && _mode != Mode::Playing)
    {
        _after = false;
        info.Reset = true;
    }

    if ((_mode != Mode::Recording && _mode != Mode::Playing) || list == nullptr)
        return;

    ID3D12Resource* const from[kParts] = { picture, depth, motion, (ID3D12Resource*) info.ExposureTexture };
    ID3D12Device* device = nullptr;

    if (picture == nullptr || FAILED(picture->GetDevice(IID_PPV_ARGS(&device))) || device == nullptr)
        return;

    auto over = [&]() { device->Release(); };

    if (_mode == Mode::Recording)
    {
        if (_kept.size() >= kFrames)
        {
            // The GPU is done with all of them.
            if (--_settle <= 0)
            {
                if (Widen())
                    Done();
                else
                    Fail("what was kept cannot be read");
            }

            return over();
        }

        if (_kept.empty())
        {
            if (!Shape(device, from))
            {
                Fail("this game's pictures cannot be kept");
                _unreadable = true;
                return over();
            }
        }
        else if (!Fits(from))
        {
            Fail("the game changed its resolution");
            return over();
        }

        // In the computer's memory, where the GPU can both write and read it.
        D3D12_HEAP_PROPERTIES heap {};
        heap.Type = D3D12_HEAP_TYPE_CUSTOM;
        heap.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
        heap.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
        D3D12_RESOURCE_DESC desc {};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = _bytes;
        desc.Height = 1, desc.DepthOrArraySize = 1, desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        Kept kept;

        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&kept.buffer))))
        {
            Fail("there is no memory for it");
            return over();
        }

        for (int p = 0; p < kParts; ++p)
        {
            if (!_part[p].there || from[p] == nullptr)
                continue;

            // The exposure may be another texture on another frame, but not one of another shape.
            if (p == kExposure)
                if (const auto d = from[p]->GetDesc(); d.Width != _part[p].desc.Width || d.Height != _part[p].desc.Height || d.Format != _part[p].desc.Format)
                    continue;

            const auto state = p == kPicture ? pictureState : p == kExposure ? kReplayRead : guideState;
            D3D12_TEXTURE_COPY_LOCATION to {}, of {};
            to.pResource = kept.buffer;
            to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            to.PlacedFootprint = _part[p].layout;
            to.PlacedFootprint.Footprint.Format = _part[p].out;
            of.pResource = from[p];
            of.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            ReplayBarrier(list, from[p], state, D3D12_RESOURCE_STATE_COPY_SOURCE);
            list->CopyTextureRegion(&to, 0, 0, 0, &of, nullptr);
            ReplayBarrier(list, from[p], D3D12_RESOURCE_STATE_COPY_SOURCE, state);
        }

        kept.info = info;
        _kept.push_back(kept);

        if (_kept.size() >= kFrames)
        {
            _settle = kReplayBehind;

            if (!_part[kDepth].as24 && !_part[kMotion].as24 && !_part[kExposure].as24)
                Done();
        }

        return over();
    }

    if (_at >= _kept.size() || !Fits(from))
    {
        const bool whole = _at >= _kept.size();
        _mode = Mode::Ready;
        _after = false;
        info.Reset = true;

        if (!whole)
            Fail("the game changed its resolution");

        return over();
    }

    Kept& kept = _kept[_at];
    _turn = (_turn + 1) % kRing;

    if (!kept.readable)
    {
        ReplayBarrier(list, kept.buffer, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
        kept.readable = true;
    }

    for (int p = 0; p < kParts; ++p)
    {
        if (!_part[p].there)
            continue;

        ID3D12Resource* target = picture;

        if (p != kPicture)
        {
            ID3D12Resource*& own = _guide[p][_turn];

            if (own == nullptr)
            {
                D3D12_HEAP_PROPERTIES heap {};
                heap.Type = D3D12_HEAP_TYPE_DEFAULT;
                D3D12_RESOURCE_DESC desc = _part[p].desc;
                desc.Format = _part[p].layout.Footprint.Format;
                desc.Flags = D3D12_RESOURCE_FLAG_NONE;
                desc.MipLevels = 1, desc.DepthOrArraySize = 1;
                desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
                desc.Alignment = 0;

                if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, kReplayRead, nullptr, IID_PPV_ARGS(&own))))
                {
                    own = nullptr;
                    Fail("there is no video memory for it");
                    info.Reset = true;
                    return over();
                }
            }

            target = own;
        }

        const auto state = p == kPicture ? pictureState : kReplayRead;
        D3D12_TEXTURE_COPY_LOCATION to {}, of {};
        to.pResource = target;
        to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        of.pResource = kept.buffer;
        of.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        of.PlacedFootprint = _part[p].layout;
        ReplayBarrier(list, target, state, D3D12_RESOURCE_STATE_COPY_DEST);
        list->CopyTextureRegion(&to, 0, 0, 0, &of, nullptr);
        ReplayBarrier(list, target, D3D12_RESOURCE_STATE_COPY_DEST, state);
    }

    depth = _guide[kDepth][_turn], motion = _guide[kMotion][_turn];
    auto* const exposure = info.ExposureTexture; // the game's, of this frame
    info = kept.info;

    if (!_part[kExposure].there)
        info.ExposureTexture = exposure;
    else
        info.ExposureTexture = kept.info.ExposureTexture != nullptr && _part[kExposure].there ? _guide[kExposure][_turn] : nullptr;

    // Each time from the same beginning.
    if (_at == 0)
        info.Reset = true;

    ++_at;
    _after = true;
    over();
}
