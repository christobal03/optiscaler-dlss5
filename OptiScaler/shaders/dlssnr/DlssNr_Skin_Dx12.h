#pragma once
// What DLSS 5 does to faces and skin, apart from the rest of the picture: how strongly, with how much colour, and how soft the skin is.
//
// Where the skin is comes from the model itself (dlssnr/DlssNr_SkinRead.h). It knows it for every 16 x 16 pixels of its picture; here that is
// laid along the edges of the game's own picture, steadied, and goes with the motion on the frames between two runs of the model.
//
// The finding of the skin in the model, the steadying, the ramp and the softening follow janblade's OptiScaler-F5-DLSSNR-Multipass (GPL-3.0),
// with his numbers, which he tuned on games. How it is read and laid is our own.
#include <d3d12.h>
#include <chrono>
#include <filesystem>

#include <dlssnr/DlssNr_SkinRead.h>

class DlssNrSkin_Dx12
{
  public:
    ~DlssNrSkin_Dx12();

    bool Init(ID3D12Device* device);
    bool Ready() const { return _heap != nullptr; }

    // In the middle of the model's run, on its list: what it knows is made into one number a token. ours: the list is one of our own queue's, and
    // what is read there counts from Landed on.
    void Read(ID3D12GraphicsCommandList* list, const DlssNrSkinRead::Found& found, unsigned int modelWidth, unsigned int modelHeight, unsigned int frame,
              bool ours, bool madeOver = false);
    void Landed();

    // Whether there is something to go by on this frame.
    bool Known(unsigned int frame) const { return _has && frame - _got[_ready].frame <= kOld; }
    unsigned int Reads() const { return _reads; }

    template <typename Park> bool Ensure(unsigned int width, unsigned int height, Park park)
    {
        if (_late[1] != nullptr && width == _w && height == _h)
            return true;

        for (ID3D12Resource** r : { &_mask[0], &_mask[1], &_held[0], &_held[1], &_late[0], &_late[1] })
            park(*r);

        return Create(width, height);
    }

    struct Frame
    {
        ID3D12Resource* edited = nullptr; // a copy of target; it, game and motion shader-readable
        ID3D12Resource* game = nullptr;
        ID3D12Resource* motion = nullptr;
        ID3D12Resource* target = nullptr; // for writing
        unsigned int motionWidth = 0, motionHeight = 0; // the part in use
        float mvToUvX = 0.0f, mvToUvY = 0.0f;
        bool restart = false, show = false;
        float white = 1.0f; // of a linear picture; 0 where it is made for the screen already
        float dark = 0.002f;
        float strength = 1.0f, colour = 1.0f, soft = 0.0f;
        unsigned int frame = 0;
    };
    void Run(ID3D12GraphicsCommandList* list, const Frame& f);

    // For finding out how another build of the model keeps its numbers: they as they are, and the picture they are of, into a file, from the
    // next Read and Run. Every few seconds while it is asked for, and not more than kDumps.
    void Dump(const std::filesystem::path& folder, double now);
    static constexpr int kDumps = 24;

    // So many frames after the model's last run its skin is still gone by.
    static constexpr unsigned int kOld = 30;

  private:
    struct Constants
    {
        unsigned int size[2], tokens[2];
        float model[2];
        unsigned int motionSize[2];
        float mvToUv[2];
        float age, restart;
        float whiteInv, dark, strength, colour;
        float soft, radius, show, tokenSince;
        unsigned int less[2];
        float follow, pad;
    };
    struct Got
    {
        unsigned int cols = 0, rows = 0, modelWidth = 0, modelHeight = 0, frame = 0;
        unsigned int Tokens() const { return (cols * rows + 31) / 32 * 32; } // as they lie in the memory
    };
    static constexpr UINT kSlots = 24, kSets = 5;
    static constexpr UINT kSrvs = 5, kUavs = 2, kViews = (kSrvs + kUavs) * kSets;
    static constexpr unsigned int kTokens = 65536;

    bool Create(unsigned int width, unsigned int height);
    ID3D12Resource* DumpBuffer(D3D12_HEAP_TYPE type);

    // The model's numbers, a byte each, then 8 x 8 points of the picture for every token.
    static constexpr UINT64 kDumpBytes = (UINT64) kTokens * (256 + 64 * 4);
    ID3D12PipelineState* _dumpPso[2] {};
    ID3D12Resource* _dump = nullptr;
    ID3D12Resource* _dumpBack = nullptr;
    enum class Dumping { No, Numbers, Picture, OnItsWay } _dumping = Dumping::No;
    Got _dumpOf;
    unsigned int _dumpBytes = 1, _dumpNet = 0, _dumpFrame = 0;
    double _dumpAt = -100.0;
    int _dumped = 0;

    ID3D12Device* _device = nullptr;
    ID3D12RootSignature* _readRoot = nullptr;
    ID3D12RootSignature* _root = nullptr;
    ID3D12PipelineState* _readPso = nullptr;
    ID3D12PipelineState* _pso[5] {}; // token, lay, apply, hold, even
    ID3D12DescriptorHeap* _heap = nullptr;
    ID3D12Resource* _scores[2] {};
    ID3D12Resource* _token[2] {}; // the colour of each, and its number, steadied
    ID3D12Resource* _mask[2] {};
    // What the model did to the skin, a quarter of the size: as it has been of late, and how far it is from that on this frame, before and
    // after it is evened out.
    ID3D12Resource* _held[2] {};
    ID3D12Resource* _late[2] {};
    Got _got[2];
    unsigned int _tokenFrame = 0;
    std::chrono::steady_clock::time_point _ranAt {};
    int _ready = 0, _pending = -1;
    bool _has = false, _new = false;
    unsigned int _reads = 0;
    unsigned int _w = 0, _h = 0;
    int _now = 0, _tokenNow = 0;
    bool _fresh = true, _tokenFresh = true;
    unsigned int _tokenCols = 0, _tokenRows = 0;
    UINT _slot = 0;
};
