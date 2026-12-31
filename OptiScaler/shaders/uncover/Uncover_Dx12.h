#pragma once
// What somebody has just uncovered: behind a sleeve that goes by, a piece of road is seen that was hidden a frame ago. The upscaler looks
// up what was there, finds the sleeve, and at times keeps it: copies of the sleeve on the road, one per frame (Silent Hill 2, DLSS preset
// K; NVIDIA's own guide has the same with a car). There is nothing to look up for such a spot. So its motion vector is made to point off
// the picture, where every upscaler knows that there is no past, and it begins anew from this frame.
//
// A spot is only told so once nothing nearer is right beside it: through hair and leaves the distance changes from frame to frame, and
// they need their past. Until then it is remembered, and carried along.
#include <d3d12.h>
#include <nvsdk_ngx_params.h>

class Uncover_Dx12
{
  public:
    ~Uncover_Dx12();

    // The motion vectors to give to the upscaler instead of the game's, or nullptr: then the game's are to be used. As large as they are,
    // shader-readable. render: the part of the picture that was drawn. mvLowRes: the vectors are as large as that, or as display.
    ID3D12Resource* Run(ID3D12Device* device, ID3D12GraphicsCommandList* list, NVSDK_NGX_Parameter* params, const UINT (&render)[2],
                        const UINT (&display)[2], bool mvLowRes, bool depthInverted);

    // Not asked for on this frame.
    void Rest() { _fresh = true; }

  private:
    struct Constants
    {
        UINT size[2], before[2];
        UINT depthBase[2], mvBase[2];
        UINT mvSize[2], mvAll[2];
        float mvToUv[2], away[2];
        float depthInverted, restart, pad[2];
    };
    static constexpr UINT kSlots = 24, kSrvs = 3, kUavs = 2, kViews = kSrvs + kUavs;

    bool Init(ID3D12Device* device);
    bool Create(UINT width, UINT height, UINT mvWidth, UINT mvHeight);
    void Forget();

    ID3D12Device* _device = nullptr;
    ID3D12RootSignature* _root = nullptr;
    ID3D12PipelineState* _pso[2] {}; // look, tell
    ID3D12DescriptorHeap* _heap = nullptr;
    ID3D12Resource* _seen[2] {}; // how near it was, and for how many frames more it is remembered that it was hidden
    ID3D12Resource* _motion = nullptr;
    UINT _w = 0, _h = 0, _mw = 0, _mh = 0, _before[2] {};
    int _now = 0;
    bool _failed = false, _fresh = true, _said = false;
    UINT _slot = 0;
};
