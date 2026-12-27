#pragma once
// "Fill new scenery": between two model runs, what comes into view has no edit yet: a strip along the edge the view
// turns towards, and what was behind somebody. The edit cache gives it the light of its region, but only from the same
// surface at about the same distance. Along the edge, in front of trees or grass, there often is none, and the strip
// stays as the game drew it: a pale band, wider the longer the model waits.
//
// This takes the light and colour of the edit from the nearest scenery that has one -- the same surface first, then one
// like it, then anything that does not stand in front -- and gives it to those places until the model runs.
//
// The detail waits for the model -- or for a pass that ran ahead (DlssNr_Spread_Dx12.h). On such a frame that pass has
// seen all of it, what is new included, and its answer is only kept for the next one. Here it also goes on those places,
// at the level the rest of the picture has, so that the smooth halo around somebody lasts a frame less.
#include <d3d12.h>

class DlssNrFill_Dx12
{
  public:
    struct Inputs
    {
        // Frame-sized: the carried edit, its distance and brightness, how far each pixel is believed (may be null).
        ID3D12Resource* edit;
        ID3D12Resource* guide;
        ID3D12Resource* meta;
        // A quarter of the size: the edit's mean and how much of each block has one, and the same for the guide.
        ID3D12Resource* level;
        ID3D12Resource* levelGuide;
        // Clean turns' map, shader-readable already. May be null.
        ID3D12Resource* map;
        float mapWidth, mapHeight; // its valid part
        // The game's motion vectors, shader-readable already.
        ID3D12Resource* motion;
        float motionWidth, motionHeight;
        float mvToUvX, mvToUvY;
        // This frame as the pass that ran ahead would have it, shader-readable. Null on the other frames.
        ID3D12Resource* ahead;
        ID3D12Resource* original; // and as the game drew it, in UNORDERED_ACCESS. On every frame
        ID3D12Resource* known;    // Hues::known, or null
        // The white point, as the edit cache reads it. exposure may be null.
        ID3D12Resource* exposure;
        float white, exposurePreMul;
        bool all; // false: only what Clean turns found uncovered
    };

    // What the model does to each colour, wherever it is, from its latest answers. For what comes out from behind something
    // and is of another colour than all around it: a hand would be given what the grass beside it has. All in
    // UNORDERED_ACCESS and left so; zeros at first.
    static constexpr unsigned int kHueWidth = 256, kHueHeight = 16;

    struct Hues
    {
        ID3D12Resource* counts; // R32_SINT, seven times as high: this answer's
        ID3D12Resource* before; // R32G32B32A32_FLOAT, twice as high: the sums so far
        ID3D12Resource* after;  // and with this answer
        ID3D12Resource* known;  // R16G16B16A16_FLOAT: the edit, and how far it is believed
    };

    ~DlssNrFill_Dx12();

    bool Init(ID3D12Device* device);
    bool Ready() const { return _heap != nullptr; }

    // low is a quarter of the size, out is the frame's; fresh[2], a quarter as well, is only used with ahead. Everything
    // is in UNORDERED_ACCESS, and left so, but what is said to be readable.
    // surface and even, as large as low: which surface each of its blocks is for, and low once those agree.
    void Run(ID3D12GraphicsCommandList* list, const Inputs& in, ID3D12Resource* low, ID3D12Resource* surface, ID3D12Resource* even,
             ID3D12Resource* const (&fresh)[2], ID3D12Resource* out, unsigned int width, unsigned int height);

    // The model has answered: answer is its edit, original the picture it is about, shader-readable.
    void Learn(ID3D12GraphicsCommandList* list, ID3D12Resource* answer, ID3D12Resource* original,
               ID3D12Resource* exposure, float white, float exposurePreMul, const Hues& hues, unsigned int width,
               unsigned int height);

  private:
    struct Constants
    {
        unsigned int target[2], quarter[2];
        float map[2];
        float hasMeta, hasMap;
        float motion[2], mvToPx[2];
        float all, hasAhead, white, exposurePreMul; // the last one 0: no exposure
    };
    static constexpr UINT kSlots = 96;
    static constexpr UINT kInputs = 15;
    static constexpr UINT kOutputs = 4;
    static constexpr int kShaders = 7;
    static constexpr UINT kViews = kInputs + kOutputs;

    void Dispatch(ID3D12GraphicsCommandList* list, int shader, const Constants& c, ID3D12Resource* const (&in)[kInputs],
                  ID3D12Resource* out, ID3D12Resource* out1, unsigned int width, unsigned int height,
                  ID3D12Resource* counts = nullptr, ID3D12Resource* surface = nullptr);

    ID3D12Device* _device = nullptr;
    ID3D12RootSignature* _root = nullptr;
    ID3D12PipelineState* _pso[kShaders] {}; // gather, lay, fresh, count, settle, sum, even
    ID3D12DescriptorHeap* _heap = nullptr;
    UINT _slot = 0;
};
