#pragma once
// Screen-periphery compression for DLSS 5 (D3D12).
// Mapping curve taken from Optimizer FPS for DLSS5, Copyright (c) 2026 Yuri Grib (BeliyG3), MIT License.
#include <d3d12.h>
#include <dlssnr/DlssNr_Sizes.h>

class DlssNrPeriphery_Dx12
{
  public:
    // All values are parts of one screen axis.
    // Full quality in the middle, easing off towards the edges, everywhere covered. They used to keep 60 to 80% of the
    // screen whole and squeeze the rest into a narrow band (a third of the detail at its rim, then none): the same cost, and
    // the step showed as soon as the view moved.
    struct Preset
    {
        const char* name;
        float full, coverage, edge;
    };

    static constexpr Preset kPresets[3] = { { "Quality", 0.5f, 1.0f, 0.8f }, { "Balanced", 0.3f, 1.0f, 0.64f }, { "Performance", 0.2f, 1.0f, 0.47f } };

    struct Setup
    {
        float zoneX, zoneY;     // area DLSS 5 covers; outside it the frame stays as the game drew it
        float centerX, centerY; // part of that area kept 1:1
        float workX, workY;     // size the area is given to the model at (1 = not compressed)
        float fade;             // blend width, as a part of the area
        float match;            // 0..1, how much of the model's colour shift is carried outside
    };

    struct Axis
    {
        float zone, center, work;
    };

    // full: screen part at full quality. coverage: screen part DLSS 5 covers. edge: 0..1, edge quality.
    static Axis Resolve(float full, float coverage, float edge)
    {
        const auto limit = [](float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); };
        Axis a {};
        a.zone = limit(coverage, 0.6f, 1.0f);
        a.center = limit(full / a.zone, 0.1f, 0.95f);
        const float smallest = a.center + 0.25f * (1.0f - a.center);
        a.work = smallest + limit(edge, 0.0f, 1.0f) * (1.0f - smallest);
        return a;
    }

    ~DlssNrPeriphery_Dx12();

    static unsigned int Packed(unsigned int native, float work)
    {
        const auto v = (unsigned int) (native * work + 0.5f) & ~1u;
        return v < 2u ? 2u : (v > native ? native : v);
    }

    // What the model is given of a picture of w x h: packed, and then the size right beside it that costs the least.
    static DlssNrSizes::Size PackedSize(unsigned int w, unsigned int h, const Setup& setup)
    {
        return DlssNrSizes::Fit({ Packed(w, setup.zoneX * setup.workX), Packed(h, setup.zoneY * setup.workY) }, { w, h });
    }

    // Creates the pipeline and the packed surfaces. The caller must have released the previous object
    // (Retire) when any size or the colour format changes.
    bool Init(ID3D12Device* device, DXGI_FORMAT colourFormat, unsigned int width, unsigned int height,
              unsigned int guideWidth, unsigned int guideHeight, const Setup& setup);
    bool Matches(DXGI_FORMAT colourFormat, unsigned int width, unsigned int height, unsigned int guideWidth,
                 unsigned int guideHeight, const Setup& setup) const;

    // Fade and colour match only affect Unpack, so they change without rebuilding the model.
    void SetBlend(float fade, float match) { _setup.fade = fade, _setup.match = match; }

    // Inputs must be shader-readable. Leaves Colour/Depth/Motion shader-readable until Unpack.
    // mvScale converts the game's vectors to pixels of the (unpacked) model input.
    void Pack(ID3D12GraphicsCommandList* list, ID3D12Resource* colour, ID3D12Resource* depth,
              ID3D12Resource* motion, float mvScaleX, float mvScaleY);
    // Another picture of the same size as colour, compressed into target (UAV), which has the packed size.
    void PackColour(ID3D12GraphicsCommandList* list, ID3D12Resource* colour, ID3D12Resource* target);
    // target (UAV) = proxy + the model's edit, brought back to the unpacked positions.
    void Unpack(ID3D12GraphicsCommandList* list, ID3D12Resource* proxy, ID3D12Resource* target);
    // Instead of Unpack, when nothing came of what was packed.
    void Abandon(ID3D12GraphicsCommandList* list);

    ID3D12Resource* Colour() const { return _colour; }
    ID3D12Resource* Depth() const { return _depth; }
    ID3D12Resource* Motion() const { return _motion; }
    ID3D12Resource* Output() const { return _output; }
    unsigned int PackedWidth() const { return _pw; }
    unsigned int PackedHeight() const { return _ph; }
    unsigned int PackedGuideWidth() const { return _pgw; }
    unsigned int PackedGuideHeight() const { return _pgh; }

  private:
    struct Constants
    {
        float native[2], packed[2];
        float center[2], work[2];
        float mvScale[2];
        unsigned int target[2];
        float zone[2];
        float fade, match;
    };
    static constexpr UINT kSlots = 48;
    static constexpr UINT kViews = 4; // 3 SRV + 1 UAV

    void Run(ID3D12GraphicsCommandList* list, ID3D12PipelineState* pso, Constants c, ID3D12Resource* a,
             ID3D12Resource* b, ID3D12Resource* d, ID3D12Resource* out);
    Constants Base() const;

    ID3D12Device* _device = nullptr;
    ID3D12RootSignature* _root = nullptr;
    ID3D12PipelineState* _pso[4] {}; // colour, depth, motion, unpack
    ID3D12DescriptorHeap* _heap = nullptr;
    ID3D12Resource *_colour = nullptr, *_depth = nullptr, *_motion = nullptr, *_output = nullptr;
    DXGI_FORMAT _format = DXGI_FORMAT_UNKNOWN;
    unsigned int _w = 0, _h = 0, _gw = 0, _gh = 0, _pw = 0, _ph = 0, _pgw = 0, _pgh = 0;
    Setup _setup {};
    UINT _slot = 0;
};
