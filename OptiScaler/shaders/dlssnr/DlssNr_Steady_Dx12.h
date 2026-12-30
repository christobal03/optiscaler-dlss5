#pragma once
// At Speed 1 the model sees every frame, and nothing of the edit cache is at work: what it changes its mind about from one frame to the
// next is on the screen as it is. On something bright behind leaves (The Last of Us, a sign) patches of it went dark and light again,
// thirteen percent from frame to frame, where the game's own picture did not move.
//
// So the broad part of what DLSS 5 adds, in cells of four pixels, is eased in time: as long as the game's own light there stays what it
// was, on the same surface, and the view hardly moves. The detail is not touched, it is not in there. Measured on recordings: the
// shimmer a third to a fifth of what it was, half on what stands still in general, 99 percent of the detail there; at speed no change.
#include <d3d12.h>

class DlssNrSteady_Dx12
{
  public:
    ~DlssNrSteady_Dx12();

    bool Init(ID3D12Device* device);
    bool Ready() const { return _heap != nullptr; }

    template <typename Park> bool Ensure(unsigned int width, unsigned int height, Park park)
    {
        if (_delta != nullptr && width == _w && height == _h)
            return true;

        for (int i = 0; i < 2; ++i)
            park(_light[i]), park(_far[i]);

        park(_delta);
        return Create(width, height);
    }

    struct Frame
    {
        ID3D12Resource* edited = nullptr; // a copy of target; it, game, depth and motion shader-readable
        ID3D12Resource* game = nullptr;
        ID3D12Resource* depth = nullptr;
        ID3D12Resource* motion = nullptr;
        ID3D12Resource* target = nullptr; // for writing
        unsigned int depthWidth = 0, depthHeight = 0, motionWidth = 0, motionHeight = 0; // the part in use
        float mvToUvX = 0.0f, mvToUvY = 0.0f;
        bool depthInverted = false, restart = false;
        float dark = 0.002f;    // what is far under it is not seen
        float seconds = 0.033f; // since the frame before
    };
    void Run(ID3D12GraphicsCommandList* list, const Frame& f);

  private:
    struct Constants
    {
        unsigned int size[2], cells[2];
        unsigned int depthSize[2], motionSize[2];
        float depthPart[2], motionPart[2];
        float mvToUv[2];
        float depthInverted, restart;
        float dark, keep, pad[2];
    };
    static constexpr UINT kSlots = 24;
    static constexpr UINT kSrvs = 6, kUavs = 3, kViews = (kSrvs + kUavs) * 2;

    bool Create(unsigned int width, unsigned int height);

    ID3D12Device* _device = nullptr;
    ID3D12RootSignature* _root = nullptr;
    ID3D12PipelineState* _pso[2] {}; // ease, lay
    ID3D12DescriptorHeap* _heap = nullptr;
    ID3D12Resource* _light[2] {}; // what was shown of it, and the game's light it was shown on
    ID3D12Resource* _far[2] {};
    ID3D12Resource* _delta = nullptr;
    unsigned int _w = 0, _h = 0;
    int _now = 0;
    bool _fresh = true;
    UINT _slot = 0;
};
