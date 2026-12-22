#pragma once
// "Calm moving details": softens DLSS 5's edit where something moves differently from the scenery around it
// (hair, foliage, a character against the background). It runs on every frame, whether the model ran or the
// edit was carried over, so the gap between the two -- the flicker at Speed above 1 -- gets smaller.
// Output only: the model and the edit cache never see it.
#include <d3d12.h>

class DlssNrCalm_Dx12
{
  public:
    struct Constants
    {
        float guide[2];       // rendered size inside the depth and motion textures
        float mvScale[2];     // game vectors to render pixels
        unsigned int target[2];
        float strength;       // 0..1
        float depthInverted;  // 0 or 1
        float show;           // 1 tints the affected areas
        float pad[3];
    };

    ~DlssNrCalm_Dx12();

    bool Init(ID3D12Device* device);
    bool Ready() const { return _heap != nullptr; }

    // edited: copy of the finished frame; original: the frame before DLSS 5. All inputs shader-readable,
    // target in UNORDERED_ACCESS.
    void Run(ID3D12GraphicsCommandList* list, ID3D12Resource* edited, ID3D12Resource* original,
             ID3D12Resource* depth, ID3D12Resource* motion, ID3D12Resource* target, Constants constants);

  private:
    static constexpr UINT kSlots = 48;
    static constexpr UINT kViews = 5; // 4 SRV + 1 UAV

    ID3D12Device* _device = nullptr;
    ID3D12RootSignature* _root = nullptr;
    ID3D12PipelineState* _pso = nullptr;
    ID3D12DescriptorHeap* _heap = nullptr;
    UINT _slot = 0;
};
