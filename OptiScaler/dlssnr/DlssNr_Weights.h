#pragma once

// One set of weights for every pass. Each model NVIDIA's file makes takes its own copy of them in the video memory, 109 MB (141 for the large
// network), and with three passes there are three, besides those that are there while another size is made ready. They are the same to the
// last bit whatever the size and the style (compared, over what each one uploads), and nothing ever writes to them but that upload.
//
// So the first one's buffer is given to those that come after: while a model is made, on the thread that makes it, the buffer of that very
// size is not created again. It uploads the same into it once more, which changes nothing. Each model holds and lets go of it as of its own.

#include <d3d12.h>

#include <atomic>
#include <mutex>

namespace DlssNr::Weights
{
struct State
{
    std::mutex mutex;
    ID3D12Resource* buffer = nullptr; // ours is one reference of it
    ID3D12Device* device = nullptr;
    UINT64 size = 0;
    int preset = -1;
    unsigned int given = 0;
};

inline State& The()
{
    static State* state = new State();
    return *state;
}

// Of the thread that makes one.
struct Making
{
    bool on = false, shared = false;
    int preset = 0;
    ID3D12Resource* first = nullptr; // the first large buffer: the weights, if an upload of the same size follows
    UINT64 size = 0;
};

inline thread_local Making t_making;

struct Scope
{
    Scope(bool wanted, int preset) { t_making = { wanted, false, preset }; }
    ~Scope() { t_making = {}; }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
};

// The same one can come under several interfaces.
inline bool SameDevice(ID3D12Device* a, ID3D12Device* b)
{
    if (a == b || a == nullptr || b == nullptr)
        return a == b;

    IUnknown *ua = nullptr, *ub = nullptr;
    a->QueryInterface(__uuidof(IUnknown), (void**) &ua);
    b->QueryInterface(__uuidof(IUnknown), (void**) &ub);
    const bool same = ua != nullptr && ua == ub;

    if (ua != nullptr)
        ua->Release();

    if (ub != nullptr)
        ub->Release();

    return same;
}

inline constexpr UINT64 kLeast = 32ull << 20;

inline bool Large(const D3D12_RESOURCE_DESC* d) { return d != nullptr && d->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && d->Width >= kLeast; }

// Before a resource is created: true, it is there already.
inline bool Give(ID3D12Device* device, const D3D12_HEAP_PROPERTIES* heap, const D3D12_RESOURCE_DESC* d, D3D12_RESOURCE_STATES state, REFIID id, void** out)
{
    auto& t = t_making;

    if (!t.on || t.size != 0 || heap == nullptr || heap->Type != D3D12_HEAP_TYPE_DEFAULT || !Large(d) || state != D3D12_RESOURCE_STATE_COMMON || out == nullptr)
        return false;

    auto& s = The();
    std::lock_guard<std::mutex> lock(s.mutex);

    LOG_INFO("DLSS-NR weights: a model asks for {} MB; there: {} MB, preset {} and {}, the same device: {}", d->Width >> 20, s.size >> 20, t.preset, s.preset,
             SameDevice(s.device, device));

    if (s.buffer == nullptr || !SameDevice(s.device, device) || s.size != d->Width || s.preset != t.preset || s.buffer->GetDesc().Flags != d->Flags || FAILED(s.buffer->QueryInterface(id, out)))
        return false;

    t.size = d->Width, t.shared = true;
    ++s.given;
    return true;
}

// After one was.
inline void Made(ID3D12Device* device, const D3D12_HEAP_PROPERTIES* heap, const D3D12_RESOURCE_DESC* d, ID3D12Resource* made)
{
    auto& t = t_making;

    if (!t.on || t.shared || heap == nullptr || made == nullptr || !Large(d))
        return;

    if (heap->Type == D3D12_HEAP_TYPE_DEFAULT && t.size == 0)
        t.first = made, t.size = d->Width;
    else if (heap->Type == D3D12_HEAP_TYPE_UPLOAD && t.first != nullptr && d->Width == t.size)
    {
        auto& s = The();
        std::lock_guard<std::mutex> lock(s.mutex);

        if (s.buffer != nullptr)
            s.buffer->Release();

        s.buffer = t.first, s.device = device, s.size = t.size, s.preset = t.preset;
        s.buffer->AddRef();
        t.first = nullptr;
        LOG_INFO("DLSS-NR weights: {} MB, for the models to come as well", s.size >> 20);
    }
}

// No model has it any more: neither do we. always: there are none left, or the device goes.
inline void LetGo(bool always)
{
    auto& s = The();
    std::lock_guard<std::mutex> lock(s.mutex);

    if (s.buffer == nullptr)
        return;

    s.buffer->AddRef();

    if (const ULONG others = s.buffer->Release() - 1; !always && others > 0)
        return;

    s.buffer->Release();
    s.buffer = nullptr, s.device = nullptr, s.size = 0;
}

inline bool Shared() { return t_making.shared; }
} // namespace DlssNr::Weights
