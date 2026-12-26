#pragma once
// "Clean turns": keeps the edit cache from smearing a surface that turns, above all a character's face.
//
// Between two model runs the cache carries the edit along the motion. When a head turns, part of the cheek was turned
// away a frame ago: there is no edit for it, and what the motion points at is the strip next to it, stretched. Its
// distance is the same as the rest of the face, so the cache's depth test lets it through, and the smoothing over
// time then holds on to it for many frames: streaks along the turn.
//
// The scenery beside something close is the other case: the model draws a rim there, and it is carried away with the
// scenery when the view turns.
//
// Measure finds those places from the depth and the motion, once a frame. Fade takes the wrong detail out of the cache's
// textures; Spread passes reads the same map.
#include <d3d12.h>

class DlssNrTurn_Dx12
{
  public:
    struct Guides
    {
        ID3D12Resource* depth;  // the game's own, shader-readable
        ID3D12Resource* motion; // shader-readable, one frame's
        float guideWidth, guideHeight;
        float motionWidth, motionHeight;
        float mvToUvX, mvToUvY;
        bool depthInverted;
        float detect; // Outline detection: 0 as it was, to 1 the smallest steps in distance
    };

    ~DlssNrTurn_Dx12();

    bool Init(ID3D12Device* device);
    bool Ready() const { return _heap != nullptr; }

    // width and height: the whole depth texture's. The old textures go to park.
    template <typename Park> bool Ensure(unsigned int width, unsigned int height, Park park)
    {
        if (_map[0] != nullptr && _map[1] != nullptr && _tiles != nullptr && _reach != nullptr && width == _w && height == _h)
            return true;

        park(_map[0]);
        park(_map[1]);
        park(_tiles);
        park(_reach);
        return Create(width, height);
    }

    // restart: nothing gathered so far counts (the model ran last frame, a cut, skipped frames).
    void Measure(ID3D12GraphicsCommandList* list, const Guides& guides, bool restart);
    // This frame's map, shader-readable. Its valid part is guideWidth x guideHeight.
    ID3D12Resource* Map() const { return _map[_at]; }
    float MapWidth() const { return _guideW; }
    float MapHeight() const { return _guideH; }
    // Whether the map tells what something has just moved away from (its w).
    bool Uncovers() const { return _detect > 0.0f; }

    // Every texture is width x height, in UNORDERED_ACCESS, and left so. target and meta may be null. outGuide is
    // R32_FLOAT. meta: the cache's age and belief; what was just uncovered gets an age below zero and no belief.
    void Fade(ID3D12GraphicsCommandList* list, ID3D12Resource* edit, ID3D12Resource* target, ID3D12Resource* guide,
              ID3D12Resource* outEdit, ID3D12Resource* outGuide, ID3D12Resource* meta, unsigned int width,
              unsigned int height, bool refresh, float tolerance);

  private:
    struct Constants
    {
        float guide[2], motion[2];
        float mvToUv[2], lastGuide[2];
        unsigned int target[2];
        float depthInverted, restart;
        float refresh, hasTarget, tolerance, detect;
    };
    static constexpr UINT kSlots = 96;
    static constexpr UINT kInputs = 4;
    static constexpr UINT kOutputs = 3;
    static constexpr UINT kViews = kInputs + kOutputs;

    bool Create(unsigned int width, unsigned int height);
    void Run(ID3D12GraphicsCommandList* list, int shader, const Constants& c, ID3D12Resource* const (&in)[kInputs],
             ID3D12Resource* const (&out)[kOutputs]);

    ID3D12Device* _device = nullptr;
    ID3D12RootSignature* _root = nullptr;
    ID3D12PipelineState* _pso[4] {}; // measure, fade, tiles, reach
    ID3D12DescriptorHeap* _heap = nullptr;
    ID3D12Resource* _map[2] {}; // this frame's (shader-readable) and last frame's (at rest)
    ID3D12Resource* _tiles = nullptr; // the span of the motions, sixteen texels a side
    ID3D12Resource* _reach = nullptr; // where everything around moves together, eight a side
    unsigned int _w = 0, _h = 0;
    int _at = 0;
    bool _readable = false; // _map[_at] is
    float _guideW = 1.0f, _guideH = 1.0f;
    float _detect = 0.0f;
    UINT _slot = 0;
};
