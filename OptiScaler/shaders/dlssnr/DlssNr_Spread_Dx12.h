#pragma once
// "Spread passes": with two model passes and Speed at 2 or more, or three and Speed at 3 or more, each frame runs one
// pass at most, instead of all of them landing on the same long frame.
//
//   frame A (carried edit on screen)   first pass on A; what it changed is kept, not shown
//   frame B (three passes only)        that change is carried to B along the motion, the second pass runs on it, and
//                                      what the two have changed is kept
//   frame C (the model's turn)         that is carried to C, and the last pass runs on it
//
// The last pass sees the frame it is composed on, so the answer is no older than with the passes together.
//
// At a higher Speed the frames with a pass are kept apart, with light ones between them (two passes at Speed 4: light,
// pass, light, pass), so that the GPU catches up after each. What is kept is then followed over several frames.
#include <d3d12.h>
#include <dlssnr/DlssNr_Made.h>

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
    // tracks: how many passes run ahead (1 or 2), each with its own count of the motion since it last ran.
    // Makes the textures, or replaces those of another size or format. The old ones go to park, because the GPU may
    // still be using them.
    template <typename Park>
    bool Ensure(DXGI_FORMAT format, unsigned int width, unsigned int height, unsigned int motionWidth,
                unsigned int motionHeight, unsigned int tracks, Park park)
    {
        if (_kept != nullptr && format == _format && width == _w && height == _h && motionWidth == _mw &&
            motionHeight == _mh && tracks == _count)
            return true;

        // Another size of the picture alone: where things went since does not change with it.
        if (_kept != nullptr && motionWidth == _mw && motionHeight == _mh && tracks == _count)
        {
            for (ID3D12Resource** r : { &_kept, &_shown, &_seen[0], &_seen[1], &_soft[0], &_soft[1], &_lit })
                park(*r);

            return CreatePictures(format, width, height);
        }

        Free(park);
        return Create(format, width, height, motionWidth, motionHeight, tracks);
    }

    // What it makes of a size, for whoever makes it ahead (DlssNr_Made.h).
    static std::vector<DlssNr::Ahead::Want> Pictures(DXGI_FORMAT format, unsigned int width, unsigned int height);

    template <typename Park> void Free(Park park)
    {
        for (ID3D12Resource** r : { &_kept, &_shown, &_seen[0], &_seen[1], &_soft[0], &_soft[1], &_lit })
            park(*r);

        for (Track& t : _track)
        {
            park(t.sum[0]);
            park(t.sum[1]);
            t.chained = false;
        }

        _hasKept = false;
    }

    // Every frame: adds its motion to what the passes that run ahead have missed.
    void Chain(ID3D12GraphicsCommandList* list, const Guides& guides);
    // That pass has just run: what it missed starts again from here.
    void Restart(int track) { _track[track].chained = true, _track[track].empty = true; }
    // Frames were skipped: the history cannot be followed.
    void Break(int track) { _track[track].chained = false; }
    // False after the textures were replaced: there is nothing to lay.
    bool HasKept() const { return _hasKept; }
    bool Chained(int track) const { return _track[track].chained && !_track[track].empty; }
    // What that pass changed is kept, and every frame since has been followed.
    bool Holds(int track) const { return _hasKept && _track[track].chained; }
    // The motion since that pass's last run, shader-readable between the two calls.
    ID3D12Resource* BeginMotion(ID3D12GraphicsCommandList* list, int track);
    void EndMotion(ID3D12GraphicsCommandList* list, int track);

    // answer and proxy shader-readable.
    void Keep(ID3D12GraphicsCommandList* list, ID3D12Resource* answer, ID3D12Resource* proxy, const Guides& guides);
    // Returns this frame with the kept change on it, shader-readable until EndLay.
    ID3D12Resource* Lay(ID3D12GraphicsCommandList* list, ID3D12Resource* proxy, const Guides& guides);
    void EndLay(ID3D12GraphicsCommandList* list);
    // The last frame laid, again: until EndLay.
    ID3D12Resource* BeginLaid(ID3D12GraphicsCommandList* list);

  private:
    struct Constants
    {
        float guide[2], motion[2];
        float mvToUv[2];
        unsigned int target[2];
        float depthInverted, restart;
        float lastMotion[2];
        float hasTurn, tile;
        float grid[2];
    };
    static constexpr UINT kSlots = 128;
    static constexpr UINT kInputs = 8;
    static constexpr UINT kOutputs = 2;
    static constexpr UINT kViews = kInputs + kOutputs;

    bool Create(DXGI_FORMAT format, unsigned int width, unsigned int height, unsigned int motionWidth,
                unsigned int motionHeight, unsigned int tracks);
    bool CreatePictures(DXGI_FORMAT format, unsigned int width, unsigned int height);
    void Run(ID3D12GraphicsCommandList* list, int shader, const Guides& guides, ID3D12Resource* a,
             ID3D12Resource* b, ID3D12Resource* out, unsigned int width, unsigned int height, bool restart,
             float lastWidth = 1.0f, float lastHeight = 1.0f, ID3D12Resource* const* tiles = nullptr,
             ID3D12Resource* out1 = nullptr, bool perTile = false, ID3D12Resource* lit = nullptr);

    ID3D12Device* _device = nullptr;
    ID3D12RootSignature* _root = nullptr;
    ID3D12PipelineState* _pso[5] {}; // keep, lay, chain, seen, soften
    ID3D12DescriptorHeap* _heap = nullptr;
    ID3D12Resource* _kept = nullptr;     // what the passes ahead have changed, and the nearness it was at
    ID3D12Resource* _lit = nullptr;      // and the light it was made for: a shadow or an arm may have moved since
    ID3D12Resource* _shown = nullptr;    // the frame with that change carried to it
    ID3D12Resource* _seen[2] {};         // per tile: the change there, and what has none
    ID3D12Resource* _soft[2] {};         // per tile: what goes on over it
    unsigned int _tile = 8, _gridW = 0, _gridH = 0;
    DXGI_FORMAT _format = DXGI_FORMAT_UNKNOWN;
    unsigned int _w = 0, _h = 0, _mw = 0, _mh = 0;

    // The motion since one pass last ran.
    struct Track
    {
        ID3D12Resource* sum[2] {}; // ping-pong
        int at = 0;
        bool chained = false; // followed without a gap since the pass last ran
        bool empty = true;    // no frame added yet
        float lastW = 1.0f, lastH = 1.0f;
    };
    Track _track[2];
    unsigned int _count = 0; // in use
    bool _hasKept = false;
    UINT _slot = 0;
};
