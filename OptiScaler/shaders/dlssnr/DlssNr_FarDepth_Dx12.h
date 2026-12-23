#pragma once
// The depth the edit cache compares surfaces with, with the far scenery made one surface.
//
// A distant tree in fog is a lace of leaves with sky between them: nearly one colour, two very different depths, and
// with the camera's jitter each pixel changes side from frame to frame. The cache rightly refuses to carry an edit
// from one surface to another, so it refused there on almost every frame and filled the pixels one by one -- a
// pattern of dark squares, and a line along the horizon. That far away everything moves together on screen and
// carrying the edit across is harmless.
//
// Written reversed (larger is nearer) whatever the game's convention.
#include <d3d12.h>

class DlssNrFarDepth_Dx12
{
  public:
    ~DlssNrFarDepth_Dx12();

    bool Init(ID3D12Device* device);
    bool Ready() const { return _heap != nullptr; }

    // Makes the textures, or replaces them for another size; the old ones go to park.
    template <typename Park> bool Ensure(unsigned int width, unsigned int height, Park park)
    {
        if (_out != nullptr && width == _w && height == _h)
            return true;

        park(_out);
        park(_state);
        return Create(width, height);
    }

    // depth shader-readable; width and height the part of it in use. merge: what is further than 1 / merge times the
    // picture's typical distance is one surface. Returns the result, shader-readable.
    ID3D12Resource* Run(ID3D12GraphicsCommandList* list, ID3D12Resource* depth, unsigned int width,
                        unsigned int height, bool depthInverted, float merge, bool restart);

  private:
    struct Constants
    {
        unsigned int size[2];
        float depthInverted, merge;
        float restart;
        float pad[3];
    };
    static constexpr UINT kSlots = 24;
    static constexpr UINT kViews = 3; // 1 SRV + 2 UAV

    bool Create(unsigned int width, unsigned int height);

    ID3D12Device* _device = nullptr;
    ID3D12RootSignature* _root = nullptr;
    ID3D12PipelineState* _pso[2] {}; // measure, flatten
    ID3D12DescriptorHeap* _heap = nullptr;
    ID3D12Resource* _out = nullptr;
    ID3D12Resource* _state = nullptr;
    unsigned int _w = 0, _h = 0;
    bool _readable = false; // _out's state
    bool _fresh = true;     // nothing measured yet
    UINT _slot = 0;
};
