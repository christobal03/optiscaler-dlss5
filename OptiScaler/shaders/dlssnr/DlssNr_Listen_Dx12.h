#pragma once

// Two or three passes, each on a frame of its own (DlssNr_Spread_Dx12.h): the ones before the last were only kept for the
// next. But each of them has seen the frame it ran on, and the edit carried between two answers has not: a torch that
// swings, somebody who turns round. So the light and colour of the carried edit are corrected by what that pass says.
//
// It is not the whole answer. What the passes after it add is learned by colour, each time the model has answered; and so is
// how right this would have been against what was shown, region by region: where it was wrong it is hardly listened to.

#include <d3d12.h>

class DlssNrListen_Dx12
{
  public:
    // Made and freed by the edit cache, in UNORDERED_ACCESS and left so.
    enum Texture
    {
        Change0, Change1, Heard0, Heard1, Shown0, Shown1, Judged0, Judged1, // a quarter of the size
        Trust0, Trust1,                                                     // an eighth
        Sums0, Sums1, Known,                                                // 256 x 16, R32G32B32A32_FLOAT
        Counts,                                                             // 256 x 64, R32_SINT
        kTextures
    };

    struct Inputs
    {
        // In UNORDERED_ACCESS: the edit (or the model's answer), how far each pixel is believed, distance and brightness, the
        // same per block of four.
        ID3D12Resource* edit;
        ID3D12Resource* meta;
        ID3D12Resource* guide;
        ID3D12Resource* levelGuide;
        ID3D12Resource* original; // the frame as the game drew it
        bool originalReadable;    // shader-readable already, not in UNORDERED_ACCESS
        // Shader-readable.
        ID3D12Resource* ahead;  // the frame as the passes so far would have it
        ID3D12Resource* motion;
        float motionWidth, motionHeight;
        float mvToUvX, mvToUvY;
        ID3D12Resource* exposure; // may be null
        float white, exposurePreMul;
        float pan = 0.0f; // 0 to 1: the whole view turns fast
        unsigned int width, height, quarterWidth, quarterHeight;
    };

    ~DlssNrListen_Dx12();

    bool Init(ID3D12Device* device);
    bool Ready() const { return _heap != nullptr; }

    // Between two answers. fresh: that pass ran on this very frame. out gets the edit with the correction.
    void Hear(ID3D12GraphicsCommandList* list, const Inputs& in, ID3D12Resource* const (&t)[kTextures], bool fresh,
              ID3D12Resource* out);
    // The model has answered, on the frame after the last Hear.
    void Answer(ID3D12GraphicsCommandList* list, const Inputs& in, ID3D12Resource* const (&t)[kTextures]);
    // The textures are new.
    void Forget() { _learned = false; }

  private:
    struct Constants
    {
        unsigned int target[2], quarter[2];
        float motion[2], mvToPx[2];
        unsigned int tiles[2];
        float fresh, learned, white, exposurePreMul, pan, pad;
    };
    enum Shader { Hear_, Lay_, Judge_, Weigh_, Count_, Settle_, Sum_, kShaders };
    static constexpr UINT kSlots = 128;
    static constexpr UINT kInputs = 13;
    static constexpr UINT kOutputs = 4;
    static constexpr UINT kViews = kInputs + kOutputs;

    Constants Fill(const Inputs& in, bool fresh) const;
    void Run(ID3D12GraphicsCommandList* list, Shader shader, const Constants& c, ID3D12Resource* const (&in)[kInputs],
             ID3D12Resource* const (&out)[kOutputs], unsigned int width, unsigned int height);

    ID3D12Device* _device = nullptr;
    ID3D12RootSignature* _root = nullptr;
    ID3D12PipelineState* _pso[kShaders] {};
    ID3D12DescriptorHeap* _heap = nullptr;
    UINT _slot = 0;
    unsigned int _at = 0;    // which of each pair holds the last frame's
    unsigned int _sumAt = 0; // and the last answer's
    bool _learned = false;
};
