#pragma once

#include <d3d12.h>

#include <vector>

// The effects hand textures from one step to the next, each step on its own: readable for this one, writable again after it,
// readable for the one after that. Told to the card one at a time, every such change may make it wait until it is idle, and many
// of them take back the one before. Between two pieces of work only the outcome counts: here they are gathered, those that
// cancel are dropped, and the rest goes to the card at once, right before the next piece of work.
namespace DlssNrEffects
{
class BarrierQueue
{
  public:
    // Gathers only while somebody holds it (Together) for that very list; otherwise it is told at once, as before.
    void Add(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
    {
        if (resource == nullptr || from == to)
            return;

        D3D12_RESOURCE_BARRIER b {};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = { resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to };

        if (_holds == 0 || list != _list)
        {
            list->ResourceBarrier(1, &b);
            return;
        }

        // Backwards: a texture has at most one change waiting.
        for (size_t i = _waiting.size(); i-- > 0;)
        {
            D3D12_RESOURCE_BARRIER& w = _waiting[i];

            if (w.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION || w.Transition.pResource != resource)
                continue;

            // Not the change it was thought to be: both are told, in their order.
            if (w.Transition.StateAfter != from)
                break;

            const D3D12_RESOURCE_STATES first = w.Transition.StateBefore;

            // Nothing was written to it in between: a wait asked for since has nothing to wait for.
            for (size_t j = _waiting.size(); j-- > i + 1;)
                if (_waiting[j].Type == D3D12_RESOURCE_BARRIER_TYPE_UAV && _waiting[j].UAV.pResource == resource)
                    _waiting.erase(_waiting.begin() + (ptrdiff_t) j);

            if (first != to)
            {
                _waiting[i].Transition.StateAfter = to;
                return;
            }

            // There and back. What was written before still has to be there for whoever writes or reads next.
            _waiting.erase(_waiting.begin() + (ptrdiff_t) i);

            if (first == D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
                Wait(list, resource);

            return;
        }

        _waiting.push_back(b);
    }

    // Whoever uses the texture next waits for what was written to it. None: any texture.
    void Wait(ID3D12GraphicsCommandList* list, ID3D12Resource* resource)
    {
        D3D12_RESOURCE_BARRIER b {};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        b.UAV.pResource = resource;

        if (_holds == 0 || list != _list)
        {
            list->ResourceBarrier(1, &b);
            return;
        }

        for (const D3D12_RESOURCE_BARRIER& w : _waiting)
            if (w.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV && w.UAV.pResource == resource)
                return;

        _waiting.push_back(b);
    }

    // Before every dispatch and copy of the effects.
    void Flush(ID3D12GraphicsCommandList* list)
    {
        if (_waiting.empty() || list != _list)
            return;

        list->ResourceBarrier((UINT) _waiting.size(), _waiting.data());
        _waiting.clear();
    }

    bool Hold(ID3D12GraphicsCommandList* list)
    {
        if (_holds != 0 && list != _list)
            return false;

        _list = list;
        ++_holds;
        return true;
    }

    void LetGo()
    {
        if (--_holds != 0)
            return;

        Flush(_list);
        _list = nullptr;
    }

  private:
    ID3D12GraphicsCommandList* _list = nullptr;
    int _holds = 0;
    std::vector<D3D12_RESOURCE_BARRIER> _waiting;
};

inline thread_local BarrierQueue barriers;

// While it lives, the changes asked for on this list are gathered. Every texture is in the state it was asked to be in after.
struct Together
{
    explicit Together(ID3D12GraphicsCommandList* list) : _held(barriers.Hold(list)) {}
    ~Together()
    {
        if (_held)
            barriers.LetGo();
    }
    Together(const Together&) = delete;
    Together& operator=(const Together&) = delete;

  private:
    bool _held;
};
} // namespace DlssNrEffects
