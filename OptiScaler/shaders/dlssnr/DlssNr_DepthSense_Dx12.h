#pragma once
// Which way the game's depth runs, looked at instead of believed.
//
// A depth buffer keeps 1 / distance, so nearly all of a scene ends up beside one end of it: beside 0 when it is reversed,
// beside 1 when it is not. What the game declares can be wrong when DLSS was added by a mod, and then nothing that
// compares surfaces tells a person from the ground behind.
//
// A buffer that keeps the distance itself crowds beside one end too. Across a flat surface 1 / distance changes evenly
// from pixel to pixel and the distance does not, which tells the two apart; without that proof nothing is concluded.
#include <d3d12.h>

#include <cstdint>

namespace DlssNrDepth
{

struct Reading
{
    uint32_t valid = 0;  // of 1024 places, those that are neither exactly 0 nor exactly 1
    uint32_t low = 0;    // of them, below 0.5
    uint32_t even = 0;   // flat surfaces where 1 / distance changes evenly
    uint32_t uneven = 0; // and where the distance itself does
};

// Adds readings up until they say the same thing long enough.
class Judge
{
  public:
    enum class Verdict
    {
        Unknown,
        Normal,
        Reversed
    };

    Verdict Add(const Reading& r)
    {
        if (_verdict != Verdict::Unknown || r.valid < 256)
            return _verdict;

        const int side = r.low * 100 >= r.valid * 97 ? 1 : r.low * 100 <= r.valid * 3 ? -1 : 0;

        if (side == 0 || (_side != 0 && side != _side))
        {
            *this = {};
            return _verdict;
        }

        _side = side;
        ++_readings;
        _even += r.even;
        _uneven += r.uneven;

        if (_readings >= 8 && _even >= 60 && _even >= 3 * _uneven)
            _verdict = side > 0 ? Verdict::Reversed : Verdict::Normal;

        return _verdict;
    }

  private:
    Verdict _verdict = Verdict::Unknown;
    int _side = 0;
    uint32_t _readings = 0, _even = 0, _uneven = 0;
};

} // namespace DlssNrDepth

class DlssNrDepthSense_Dx12
{
  public:
    ~DlssNrDepthSense_Dx12();

    bool Init(ID3D12Device* device);
    bool Ready() const { return _heap != nullptr; }

    // depth shader-readable; width and height the part of it in use. Reads what an earlier call wrote into out, and
    // returns whether there was something.
    bool Run(ID3D12GraphicsCommandList* list, ID3D12Resource* depth, unsigned int width, unsigned int height,
             DlssNrDepth::Reading& out);

  private:
    static constexpr UINT kSlots = 4;

    ID3D12Device* _device = nullptr;
    ID3D12RootSignature* _root = nullptr;
    ID3D12PipelineState* _pso = nullptr;
    ID3D12DescriptorHeap* _heap = nullptr;
    ID3D12Resource* _counts = nullptr;
    ID3D12Resource* _back = nullptr;
    unsigned int _runs = 0;
};
