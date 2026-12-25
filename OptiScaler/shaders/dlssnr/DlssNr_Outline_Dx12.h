#pragma once
// "Clean outlines": the model draws a light rim around whatever stands close, and part of it falls on the scenery
// just behind. The edit cache rightly carries that edit with the scenery, so when the view turns the rim comes off
// the character and trails as an arc. This takes the rim out of the model's answer before anything keeps it: next
// to a large, much nearer object, the scenery's edit is brought to that of the same scenery a little further out.
// The object itself, thin branches and everything away from such an outline are left alone.
//
// That is a guess, and with 2 or 3 passes there is no need for one. The first pass leaves hardly any rim: each pass after it
// makes one, about twice as strong as the last. So the picture a later pass was shown says what its answer would be without:
// a grid learns what the pass does to this scenery further out, to its light, contrast, colour and fine detail. Beside such
// an outline the light above that is taken off and the detail of the last pass stays. In the last few pixels, where rim and
// scenery are one, the picture the pass was shown takes their place, given the same look.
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
        float carried;          // keep: 1 when the picture was made on the frame before and moved to this one
        float edgeWidth;        // keep, 1 each: how wide the last few pixels are, how far out light is taken off,
        float reach;            // and how much of the fine detail is given back
        float edgeDetail;
        float cell;             // filled in by Run
    };

    ~DlssNrOutline_Dx12();

    bool Init(ID3D12Device* device);
    bool Ready() const { return _heap != nullptr; }

    // edited: copy of the composed frame; original: the frame before DLSS 5; motion may be null. All shader-readable,
    // target in UNORDERED_ACCESS.
    // keep: after a pass that is not the first. edited: a copy of its answer, original: the picture it was shown, target:
    // its answer. Beside something near its rim is taken off.
    void Run(ID3D12GraphicsCommandList* list, ID3D12Resource* edited, ID3D12Resource* original,
             ID3D12Resource* depth, ID3D12Resource* motion, ID3D12Resource* target, Constants constants, bool keep = false);

  private:
    static constexpr UINT kSlots = 192;
    static constexpr UINT kInputs = 8;
    static constexpr UINT kOutputs = 3;
    static constexpr UINT kViews = kInputs + kOutputs;
    static constexpr UINT kGridWidth = 512;
    static constexpr UINT kGridHeight = 144;
    static constexpr int kStages = 4;

    void Stage(ID3D12GraphicsCommandList* list, int stage, ID3D12Resource* const (&in)[kInputs],
               ID3D12Resource* const (&out)[kOutputs], const Constants& constants, UINT groupsX, UINT groupsY);

    ID3D12Device* _device = nullptr;
    ID3D12RootSignature* _root = nullptr;
    ID3D12PipelineState* _pso[kStages] {}; // clean; the grid's cells, what they teach, keep
    ID3D12Resource* _grid[6] {};           // the cells, what was learned; UNORDERED_ACCESS between runs
    ID3D12DescriptorHeap* _heap = nullptr;
    UINT _slot = 0;
};
