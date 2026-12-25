#pragma once
// "Clean outlines": the model draws a light rim around whatever stands close, and part of it falls on the scenery
// just behind. The edit cache rightly carries that edit with the scenery, so when the view turns the rim comes off
// the character and trails as an arc. This takes the rim out of the model's answer before anything keeps it: next
// to a large, much nearer object, the scenery's edit is brought to that of the same scenery a little further out.
// The object itself, thin branches and everything away from such an outline are left alone.
//
// With several passes each one takes the rim it is shown for part of the picture and adds its own, about twice as strong
// as before. So it is taken out of the answer of every pass, before the next one sees it.
#include <d3d12.h>

class DlssNrOutline_Dx12
{
  public:
    struct Constants
    {
        float guide[2];         // rendered size inside the depth texture
        unsigned int target[2]; // filled in by Run
        float strength;         // 0..1
        float depthInverted;    // 0 or 1
        float show;             // 1 tints the affected areas
        float detect;           // 0: only what is far in front; to 1: smaller and smaller steps, legs and feet
        float motion[2];        // rendered size inside the motion texture
        float mvToPx[2];        // the game's motion vectors to pixels of the target
        float curve = 1.0f;     // the power that makes light of the picture: 1 when it is light already
    };

    ~DlssNrOutline_Dx12();

    bool Init(ID3D12Device* device);
    bool Ready() const { return _heap != nullptr; }

    // edited: copy of the composed frame; original: the frame before DLSS 5; motion may be null. All shader-readable,
    // target in UNORDERED_ACCESS.
    void Run(ID3D12GraphicsCommandList* list, ID3D12Resource* edited, ID3D12Resource* original,
             ID3D12Resource* depth, ID3D12Resource* motion, ID3D12Resource* target, Constants constants);

  private:
    static constexpr UINT kSlots = 128;
    static constexpr UINT kInputs = 4;
    static constexpr UINT kViews = kInputs + 1;

    ID3D12Device* _device = nullptr;
    ID3D12RootSignature* _root = nullptr;
    ID3D12PipelineState* _pso = nullptr;
    ID3D12DescriptorHeap* _heap = nullptr;
    UINT _slot = 0;
};
