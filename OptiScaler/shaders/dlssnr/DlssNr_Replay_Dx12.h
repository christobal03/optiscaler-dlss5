#pragma once

// A moment of the game, played again: half a second of what the game hands over is kept in the computer's memory, and given to the
// pass once more with every setting Calibrate tries. People walk by, a lamp breathes, the exposure drifts: with this each setting is
// judged on the very same frames, and what moves in them is judged too.
//
// It puts nothing on the list but copies, so the game's state is left as it is. What is played goes over the game's own picture for
// that half second.
#include <d3d12.h>
#include <vector>

#include "DlssNr_Common.h"

class DlssNrReplay_Dx12
{
  public:
    // The first ones let the pass find its feet, the slowest Speed included; then as many as are looked at.
    static constexpr unsigned int kWarm = 8, kLooked = 9, kFrames = kWarm + kLooked;

    ~DlssNrReplay_Dx12();

    // From the next frame on. False: not enough memory for it.
    bool Record();
    bool Recording() const { return _mode == Mode::Recording; }
    bool Ready() const { return _mode == Mode::Ready || _mode == Mode::Playing; }
    bool Failed() const { return _mode == Mode::Failed; }
    bool Unreadable() const { return _unreadable; } // it failed for what the game hands over, not for want of room
    bool Playing() const { return _mode == Mode::Playing; }

    // Once through, from the next frame on.
    void Play();
    // Which frame of it is on; -1 none.
    int At() const { return _mode == Mode::Playing ? (int) _at - 1 : -1; }
    // The buffers go once the GPU is done with them.
    void LetGo();

    // Every frame, on the game's list, before anything else looks at it. Recording: keeps this one. Playing: puts what was kept in the
    // place of the picture, and hands back its own depth, motion and exposure.
    void Frame(ID3D12GraphicsCommandList* list, ID3D12Resource* picture, D3D12_RESOURCE_STATES pictureState, D3D12_RESOURCE_STATES guideState,
               ID3D12Resource*& depth, ID3D12Resource*& motion, DlssNrFrameInfo& info);

  private:
    enum class Mode
    {
        Off,
        Recording,
        Ready,
        Playing,
        Failed
    };

    enum
    {
        kPicture,
        kDepth,
        kMotion,
        kExposure,
        kParts
    };

    static constexpr unsigned int kRing = 3; // textures of each guide, in turn: the frame before may still be read

    struct Part
    {
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout {};
        D3D12_RESOURCE_DESC desc {}; // of the game's texture
        DXGI_FORMAT out = DXGI_FORMAT_UNKNOWN; // what it is copied out as
        bool there = false;
        bool as24 = false;
    };

    struct Kept
    {
        ID3D12Resource* buffer = nullptr;
        bool readable = false; // its state
        DlssNrFrameInfo info;
    };

    bool Shape(ID3D12Device* device, ID3D12Resource* const (&from)[kParts]);
    bool Fits(ID3D12Resource* const (&from)[kParts]) const;
    void Fail(const char* why);
    void Done();
    bool Widen();

    Mode _mode = Mode::Off;
    unsigned int _at = 0, _turn = 0;
    int _settle = 0; // frames until what was kept can be looked at
    unsigned long long _bytes = 0;
    Part _part[kParts];
    std::vector<Kept> _kept;
    ID3D12Resource* _guide[kParts][kRing] {};
    bool _unreadable = false;
    bool _after = false; // the first frame of the game's own after it
    std::vector<std::pair<ID3D12Resource*, int>> _old; // let go, and for how many frames yet they are kept
};
