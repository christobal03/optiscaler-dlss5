#pragma once
// Looks at 64 x 64 spots of the finished picture and of the frame before DLSS 5, and counts those whose colour is another one altogether
// (dlssnr/DlssNr_Watch.h). A few hundredths of a millisecond, on one frame in six.
#include <d3d12.h>
#include <dlssnr/DlssNr_Watch.h>

class Watch_Dx12
{
  public:
    ~Watch_Dx12();

    // before: at rest as unordered access, after: in afterState. True: counted on this frame.
    bool Look(ID3D12Device* device, ID3D12GraphicsCommandList* list, ID3D12Resource* before, ID3D12Resource* after, D3D12_RESOURCE_STATES afterState);

    // Once per frame. True: a count is back; frames: since the last one.
    bool Read(DlssNrWatch::Reading& reading, int& frames);

  private:
    static constexpr UINT kSlots = 3, kEvery = 6, kLate = 5; // the graphics card is never that far behind
    bool Init(ID3D12Device* device);

    ID3D12Device* _device = nullptr;
    ID3D12RootSignature* _root = nullptr;
    ID3D12PipelineState* _pso = nullptr;
    ID3D12DescriptorHeap* _heap = nullptr;
    ID3D12Resource* _count = nullptr;
    ID3D12Resource* _back[kSlots] {};
    unsigned long long _frame = 0, _asked[kSlots] {}, _read = 0;
    bool _failed = false;
    UINT _slot = 0;
};
