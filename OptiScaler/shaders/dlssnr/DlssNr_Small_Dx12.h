#pragma once
// Our own corrections on less than the whole picture. They are done on every pixel of every frame, DLSS 5 working on it or not, and where
// DLSS 5 itself works at less there is nothing finer in what they correct. So all of it is done on a smaller copy of the
// frame, and what that changed is laid on the whole one: by what is as light as each pixel around it, for no edge to run over.
// The game's own picture is never made smaller. A Plague Tale on an RTX 3070, at seven tenths: 12.9 ms a frame became 9.7.
#include <d3d12.h>

class DlssNrSmall_Dx12
{
  public:
    static constexpr float kPart = 0.7f;

    // Of each side of the picture, for the size that is set. Not that size itself: DLSS 5 is loaded again where this one changes.
    static constexpr float PartFor(float set) { return set < kPart + 0.005f ? kPart : set < 0.855f ? 0.85f : 1.0f; }

    ~DlssNrSmall_Dx12();

    bool Init(ID3D12Device* device);
    bool Ready() const { return _heap != nullptr; }

    // whole: readable. small_ and before: for writing, the same picture twice.
    void Shrink(ID3D12GraphicsCommandList* list, ID3D12Resource* whole, ID3D12Resource* small_, ID3D12Resource* before);
    // whole, small_, before: readable. target, as large as whole: for writing. dark: what is far under it is not seen.
    void Lay(ID3D12GraphicsCommandList* list, ID3D12Resource* whole, ID3D12Resource* small_, ID3D12Resource* before, ID3D12Resource* target, float dark);

  private:
    struct Constants
    {
        unsigned int size[2], less[2];
        float dark, pad[3];
    };
    static constexpr UINT kSlots = 24;
    static constexpr UINT kSrvs = 3, kUavs = 2, kViews = kSrvs + kUavs;

    void Run(ID3D12GraphicsCommandList* list, int which, ID3D12Resource* const (&in)[kSrvs], ID3D12Resource* const (&out)[kUavs], const Constants& c, unsigned int w,
             unsigned int h);

    ID3D12Device* _device = nullptr;
    ID3D12RootSignature* _root = nullptr;
    ID3D12PipelineState* _pso[2] {};
    ID3D12DescriptorHeap* _heap = nullptr;
    UINT _slot = 0;
};
