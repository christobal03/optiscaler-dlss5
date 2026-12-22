#pragma once
// Screen-periphery compression for DLSS 5 (D3D12).
// Mapping curve taken from Optimizer FPS for DLSS5, Copyright (c) 2026 Yuri Grib (BeliyG3), MIT License.
#include <d3d12.h>

class DlssNrPeriphery_Dx12
{
  public:
    struct Setup
    {
        bool centreOnly;          // crop the centre instead of compressing the edges
        float centerX, centerY;   // compression: part of each axis kept 1:1
        float workX, workY;       // part of each axis the model is given
        float fade;               // centre only: blend width, as a part of the zone
        bool operator==(const Setup&) const = default;
    };

    ~DlssNrPeriphery_Dx12();

    static unsigned int Packed(unsigned int native, float work)
    {
        const auto v = (unsigned int) (native * work + 0.5f) & ~1u;
        return v < 2u ? 2u : (v > native ? native : v);
    }

    // Creates the pipeline and the packed surfaces. The caller must have released the previous object
    // (Retire) when any size or the colour format changes.
    bool Init(ID3D12Device* device, DXGI_FORMAT colourFormat, unsigned int width, unsigned int height,
              unsigned int guideWidth, unsigned int guideHeight, const Setup& setup);
    bool Matches(DXGI_FORMAT colourFormat, unsigned int width, unsigned int height, unsigned int guideWidth,
                 unsigned int guideHeight, const Setup& setup) const;

    // Inputs must be shader-readable. Leaves Colour/Depth/Motion shader-readable until Unpack.
    // mvScale converts the game's vectors to pixels of the (unpacked) model input.
    void Pack(ID3D12GraphicsCommandList* list, ID3D12Resource* colour, ID3D12Resource* depth,
              ID3D12Resource* motion, float mvScaleX, float mvScaleY);
    // target (UAV) = proxy + the model's edit, brought back to the unpacked positions.
    void Unpack(ID3D12GraphicsCommandList* list, ID3D12Resource* proxy, ID3D12Resource* target);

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
        unsigned int mode;
        float fade;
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
