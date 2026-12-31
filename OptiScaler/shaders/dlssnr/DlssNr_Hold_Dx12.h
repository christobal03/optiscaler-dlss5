#pragma once
// What DLSS 5 makes of a face depends on what is behind it: in Silent Hill 2 the same face, in the same light of the game, went from pale to
// red and half a stop darker as the view turned from fog to a pile of wood. It is no fault of one frame, the model does mean it each time;
// but a person does not change colour because the camera goes round them.
//
// So the broad part of what is added, some sixty pixels wide and on one surface, goes with that surface and changes over seconds: what was
// there first stays. The game's own light is not touched, and where that changes the hold is let go. The detail is not in there. What has just
// come into view takes over from what is next to it on the same surface.
//
// Measured on a film of the game, with these shaders: red over green of that face 1.76 to 2.07 where it was 1.78 to 2.41 (the game: 1.66 to
// 1.77), its light -0.61 to -0.48 stops where it was -0.78 to -0.28; and all of the
// picture up to a quarter steadier along the motion, in Silent Hill 2 and Resident Evil Requiem.
#include <d3d12.h>

class DlssNrHold_Dx12
{
  public:
    ~DlssNrHold_Dx12();

    bool Init(ID3D12Device* device);
    bool Ready() const { return _heap != nullptr; }

    template <typename Park> bool Ensure(unsigned int width, unsigned int height, Park park)
    {
        if (_delta != nullptr && width == _w && height == _h)
            return true;

        for (int i = 0; i < 2; ++i)
            park(_held[i]), park(_far[i]), park(_broad[i]);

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
        float mvToUv[2];
        float depthInverted, restart;
        float dark, follow;
        int along[2];
    };
    static constexpr UINT kSlots = 24, kSets = 5;
    static constexpr UINT kSrvs = 5, kUavs = 3, kViews = (kSrvs + kUavs) * kSets;

    bool Create(unsigned int width, unsigned int height);

    ID3D12Device* _device = nullptr;
    ID3D12RootSignature* _root = nullptr;
    ID3D12PipelineState* _pso[4] {}; // gather, blur, hold, lay
    ID3D12DescriptorHeap* _heap = nullptr;
    ID3D12Resource* _held[2] {}; // what is shown of it, and the game's light it goes with
    ID3D12Resource* _far[2] {};
    ID3D12Resource* _broad[2] {};
    ID3D12Resource* _delta = nullptr;
    unsigned int _w = 0, _h = 0;
    int _now = 0;
    bool _fresh = true;
    UINT _slot = 0;
};
