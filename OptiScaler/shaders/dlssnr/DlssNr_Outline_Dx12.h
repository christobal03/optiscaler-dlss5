#pragma once
// "Clean outlines": the model draws a light rim around whatever stands close, and part of it falls on the scenery
// just behind. The edit cache rightly carries that edit with the scenery, so when the view turns the rim comes off
// the character and trails as an arc. This takes the rim out of the model's answer before anything keeps it: next
// to a large, much nearer object, the scenery's edit is brought to that of the same scenery a little further out.
// The object itself, thin branches and everything away from such an outline are left alone.
//
// That is a guess, and there is no need for one: the game's own picture has no rim. So how much light the model adds there
// beyond what it gives the same scenery further out is the rim. A grid learns what it gives, from scenery that looks alike,
// and the rim found is averaged along the outline. Off it comes, and the detail stays. In the last pixels, where the model
// has smeared rim and scenery into one, the game's picture takes their place, made to look like the rest. This runs after
// every pass, so that none of them is shown the rim of the one before. The guess is only left where the model runs apart.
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
        float given;            // filled in by Run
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
    // keep: after a pass of the model. edited: a copy of its answer, original: the game's picture as the model is shown it,
    // target: its answer. Beside something near its rim is taken off. given: what this pass was given, if not original.
    void Run(ID3D12GraphicsCommandList* list, ID3D12Resource* edited, ID3D12Resource* original,
             ID3D12Resource* depth, ID3D12Resource* motion, ID3D12Resource* target, Constants constants, bool keep = false,
             ID3D12Resource* given = nullptr);

  private:
    static constexpr UINT kSlots = 240;
    static constexpr UINT kInputs = 12;
    static constexpr UINT kOutputs = 4;
    static constexpr UINT kViews = kInputs + kOutputs;
    static constexpr UINT kGridWidth = 512;
    static constexpr UINT kGridHeight = 144;
    static constexpr int kStages = 6;
    static constexpr int kGrids = 10;

    void Stage(ID3D12GraphicsCommandList* list, int stage, ID3D12Resource* const (&in)[kInputs],
               ID3D12Resource* const (&out)[kOutputs], const Constants& constants, UINT groupsX, UINT groupsY);

    ID3D12Device* _device = nullptr;
    ID3D12RootSignature* _root = nullptr;
    ID3D12PipelineState* _pso[kStages] {}; // clean; the grid's cells, what they teach, the rim, keep, open
    ID3D12Resource* _grid[kGrids] {};      // UNORDERED_ACCESS between runs
    ID3D12DescriptorHeap* _heap = nullptr;
    UINT _slot = 0;
};
