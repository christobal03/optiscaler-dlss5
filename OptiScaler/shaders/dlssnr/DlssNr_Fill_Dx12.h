#pragma once
// "Fill new scenery": between two model runs, what comes into view has no edit yet: a strip along the edge the view
// turns towards, and what was behind somebody. The edit cache gives it the light of its region, but only from the same
// surface at about the same distance. Along the edge, in front of trees or grass, there often is none, and the strip
// stays as the game drew it: a pale band, wider the longer the model waits.
//
// This takes the light and colour of the edit from the nearest scenery that has one -- the same surface first, then one
// like it, then anything that does not stand in front -- and gives it to those places until the model runs.
// The detail still waits for the model.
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
        bool all; // false: only what Clean turns found uncovered
    };

    ~DlssNrFill_Dx12();

    bool Init(ID3D12Device* device);
    bool Ready() const { return _heap != nullptr; }

    // low is a quarter of the size, out is the frame's. Everything but the map and the motion is in UNORDERED_ACCESS, and left so.
    void Run(ID3D12GraphicsCommandList* list, const Inputs& in, ID3D12Resource* low, ID3D12Resource* out,
             unsigned int width, unsigned int height);

  private:
    struct Constants
    {
        unsigned int target[2], quarter[2];
        float map[2];
        float hasMeta, hasMap;
        float motion[2], mvToPx[2];
        float all, pad[3];
    };
    static constexpr UINT kSlots = 48;
    static constexpr UINT kInputs = 8;
    static constexpr UINT kViews = kInputs + 1;

    void Dispatch(ID3D12GraphicsCommandList* list, int shader, const Constants& c, ID3D12Resource* const (&in)[kInputs],
                  ID3D12Resource* out, unsigned int width, unsigned int height);

    ID3D12Device* _device = nullptr;
    ID3D12RootSignature* _root = nullptr;
    ID3D12PipelineState* _pso[2] {}; // gather, lay
    ID3D12DescriptorHeap* _heap = nullptr;
    UINT _slot = 0;
};
