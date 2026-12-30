#pragma once
// Films a part of the screen for a few seconds, at its full size and at the speed of the game: the picture DLSS 5 leaves, the
// one it was given on the same frame, and where everything is. What a reference cannot show, since that one runs the model
// on every frame.
//
// Nothing here changes what is drawn. Each frame is copied to memory and packed into a .nrclip afterwards, on other threads.
//
// The GPU writes to a few buffers in turn, and a thread empties them into plain memory: a game may leave little room.
#include <d3d12.h>

#include <atomic>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>
#include <dlssnr/DlssNr_Look.h>

class DlssNrFilm_Dx12
{
  public:
    struct Area
    {
        float x = 0.25f, y = 0.0f, width = 0.5f, height = 1.0f; // parts of the screen
    };

    struct Note
    {
        int kind = 0; // what DLSS 5 did on it (g_frameKind)
        float speed = 1.0f, ms = 0.0f, white = 1.0f;
        int step = 0; // Ask
    };

    struct Places
    {
        ID3D12Resource* depth = nullptr; // both shader-readable
        ID3D12Resource* motion = nullptr;
        unsigned int depthSize[2] {}, motionSize[2] {};
        float mvToUv[2] {};
        bool depthReversed = true;
    };

    static constexpr unsigned long long kMemory = 1'500'000'000;

    ~DlssNrFilm_Dx12();

    // Bytes a frame of such an area takes, so that the menu can say how long a film can be.
    static unsigned long long FrameBytes(unsigned int width, unsigned int height, const Area& area);

    // False: no memory for it, or one is on already. frames: at most. path: empty, and it is only looked at (TakeLook), not kept.
    bool Start(ID3D12Device* device, unsigned int width, unsigned int height, const Area& area, unsigned int frames,
               const std::filesystem::path& path, const std::string& notes, bool asked = false);
    // Started with asked: nothing is taken but what is asked for here, one whole frame and then small ones, both pictures of
    // each. step goes with them. What the steps were is said at the end, with Steps.
    void Ask(unsigned int little, int step) { _want = little + 1, _fullNext = true, _step = step; }
    bool Asked() const { return _on && _want > 0 && _taken < _last; }
    // best: the steps the others are compared with.
    // same: each step was given the same frames.
    void Steps(const std::string& json, const std::vector<int>& best, bool same = false) { _steps = json, _best = best, _same = same; }
    // Once, when a film with Ask is saved: how far each step was from the best ones (DlssNr_Look.h).
    static bool TakeLook(std::vector<double>& differs, std::vector<double>& details, std::vector<DlssNrLook::Why>* why = nullptr);
    static unsigned long long SmallBytes(unsigned int width, unsigned int height);
    // No more frames: what there is gets saved.
    void Stop() { _last = _taken; }

    bool Filming() const { return _on; }
    unsigned int Taken() const { return _taken; }
    unsigned int Most() const { return _last; }
    static bool Saving() { return s_saving > 0; }

    // In the order of the frame. picture is in state, and left so.
    void Before(ID3D12GraphicsCommandList* list, ID3D12Resource* picture, D3D12_RESOURCE_STATES state);
    void Place(ID3D12GraphicsCommandList* list, const Places& places);
    void After(ID3D12GraphicsCommandList* list, ID3D12Resource* picture, D3D12_RESOURCE_STATES state, const Note& note);

  private:
    enum
    {
        kSeen,
        kGame,
        kPlace,
        kWhole,
        kSmall, // the whole screen as well, as the game drew it: with Ask only
        kParts
    };

    struct Constants
    {
        unsigned int origin[2], size[2], full[2], depthSize[2], motionSize[2];
        float mvToUv[2];
        float reversed, pad[3];
    };

    static constexpr UINT kSlots = 32;
    static constexpr UINT kViews = 3; // 2 SRV + 1 UAV
    static std::atomic<int> s_saving;

    bool Init(ID3D12Device* device);
    void Take(ID3D12GraphicsCommandList* list, int part, ID3D12Resource* a, ID3D12Resource* b, Constants c);
    void Save();
    void LetGo();

    ID3D12Device* _device = nullptr;
    ID3D12RootSignature* _root = nullptr;
    ID3D12PipelineState* _pso[3] {}; // picture, whole, place
    ID3D12DescriptorHeap* _heap = nullptr;
    UINT _slot = 0;

    struct Reel; // the buffers, and what was copied out of them
    std::shared_ptr<Reel> _reel;
    void Hand(unsigned int upTo); // frames the GPU is done with, for the thread

    ID3D12Resource* _tex[kParts] {};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT _layout[kParts] {};
    std::vector<Note> _notes;
    std::vector<unsigned char> _has; // a bit for each part
    unsigned int _full[2] {}, _origin[2] {}, _size[kParts][2] {};
    bool _on = false, _open = false;
    unsigned int _taken = 0, _last = 0, _wait = 0, _over = 0, _handed = 0;
    std::filesystem::path _path;
    std::string _text, _steps;
    std::vector<int> _best;
    bool _same = false;
    bool _asked = false, _fullNext = false, _full1 = true; // _full1: this frame is a whole one
    unsigned int _want = 0;
    int _step = 0;
};
