#pragma once
// "Spread passes": with two model passes and Speed at 2 or more, each frame runs one pass at most, instead of both
// landing on the same long frame.
//
//   frame A (carried edit on screen)   first pass on A; what it changed is kept, not shown
//   frame B (the model's turn)         that change is carried to B along the motion, and the second pass runs on it
//
// The second pass sees the frame it is composed on, so the answer is no older than with both passes together.
#include <d3d12.h>

class DlssNrSpread_Dx12
{
  public:
    struct Guides
    {
        ID3D12Resource* depth;  // shader-readable
        ID3D12Resource* motion; // shader-readable, one frame's
        float guideWidth, guideHeight;
        float motionWidth, motionHeight;
        float mvToUvX, mvToUvY; // the game's vectors to parts of the screen
        bool depthInverted;
        ID3D12Resource* turn; // Clean turns' map (DlssNr_Turn_Dx12.h), shader-readable, or null
    };

    ~DlssNrSpread_Dx12();

    bool Init(ID3D12Device* device);
    bool Ready() const { return _heap != nullptr; }

    // motionWidth and motionHeight: the whole texture's, which stays while the part in use changes.
    // Makes the textures, or replaces those of another size or format. The old ones go to park, because the GPU may
    // still be using them.
    template <typename Park>
    bool Ensure(DXGI_FORMAT format, unsigned int width, unsigned int height, unsigned int motionWidth,
                unsigned int motionHeight, Park park)
    {
        if (_kept != nullptr && format == _format && width == _w && height == _h && motionWidth == _mw &&
            motionHeight == _mh)
            return true;

        Free(park);
        return Create(format, width, height, motionWidth, motionHeight);
    }

    template <typename Park> void Free(Park park)
    {
        for (ID3D12Resource** r : { &_kept, &_shown, &_chain[0], &_chain[1] })
            park(*r);

        _chained = false;
        _hasKept = false;
    }

    // Every frame: adds its motion to what the first pass has missed.
    void Chain(ID3D12GraphicsCommandList* list, const Guides& guides);
    // The first pass has just run: what it missed starts again from here.
    void Restart() { _chained = true, _empty = true; }
    // Frames were skipped: the history cannot be followed.
    void Break() { _chained = false; }
    // False after the textures were replaced: there is nothing to lay.
    bool HasKept() const { return _hasKept; }
    bool Chained() const { return _chained && !_empty; }
    // The motion since the first pass's last run, shader-readable between the two calls.
    ID3D12Resource* BeginMotion(ID3D12GraphicsCommandList* list);
    void EndMotion(ID3D12GraphicsCommandList* list);

    // answer and proxy shader-readable.
    void Keep(ID3D12GraphicsCommandList* list, ID3D12Resource* answer, ID3D12Resource* proxy, const Guides& guides);
    // Returns this frame with the kept change on it, shader-readable until EndLay.
    ID3D12Resource* Lay(ID3D12GraphicsCommandList* list, ID3D12Resource* proxy, const Guides& guides);
    void EndLay(ID3D12GraphicsCommandList* list);

  private:
    struct Constants
    {
        float guide[2], motion[2];
        float mvToUv[2];
        unsigned int target[2];
        float depthInverted, restart;
        float lastMotion[2];
        float hasTurn;
        float pad[3];
    };
    static constexpr UINT kSlots = 48;
    static constexpr UINT kInputs = 5;
    static constexpr UINT kViews = kInputs + 1;

    bool Create(DXGI_FORMAT format, unsigned int width, unsigned int height, unsigned int motionWidth,
                unsigned int motionHeight);
    void Run(ID3D12GraphicsCommandList* list, int shader, const Guides& guides, ID3D12Resource* a,
             ID3D12Resource* b, ID3D12Resource* out, unsigned int width, unsigned int height, bool restart);

    ID3D12Device* _device = nullptr;
    ID3D12RootSignature* _root = nullptr;
    ID3D12PipelineState* _pso[3] {}; // keep, lay, chain
    ID3D12DescriptorHeap* _heap = nullptr;
    ID3D12Resource* _kept = nullptr;     // what the first pass changed, and the nearness it was at
    ID3D12Resource* _shown = nullptr;    // the frame with that change carried to it
    ID3D12Resource* _chain[2] {};        // motion since the first pass's last run (ping-pong)
    DXGI_FORMAT _format = DXGI_FORMAT_UNKNOWN;
    unsigned int _w = 0, _h = 0, _mw = 0, _mh = 0;
    int _at = 0;
    bool _chained = false; // followed without a gap since the first pass last ran
    bool _empty = true;    // no frame added yet
    bool _hasKept = false;
    float _lastMotionW = 1.0f, _lastMotionH = 1.0f;
    UINT _slot = 0;
};
