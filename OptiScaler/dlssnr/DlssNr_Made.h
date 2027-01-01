#pragma once

// What takes time and can be done beside the game: pictures made before they are needed, and what is no longer needed let go. A picture of
// 2560x1440 is some milliseconds to make or to free, and a few of them on the game's own thread are a frame that comes late.

#include <d3d12.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace DlssNr
{
// One thread, for all of it, in the order it was asked. Never ended: the game's own end takes it along.
class Beside
{
  public:
    static Beside& The()
    {
        static Beside* const the = new Beside;
        return *the;
    }

    void Do(std::function<void()> work)
    {
        {
            std::lock_guard<std::mutex> lock(_mutex);
            _work.push_back(std::move(work));

            if (!_running)
            {
                try
                {
                    std::thread([this] { Run(); }).detach();
                    _running = true;
                }
                catch (...)
                {
                }
            }

            if (_running)
            {
                _wake.notify_one();
                return;
            }
        }

        // No thread to be had: here and now, then.
        Finish();
    }

    // Until all that was asked is done. Not from that thread.
    void Finish()
    {
        std::unique_lock<std::mutex> lock(_mutex);

        if (_running)
        {
            _done.wait(lock, [this] { return _work.empty() && !_busy; });
            return;
        }

        while (!_work.empty())
        {
            auto work = std::move(_work.front());
            _work.pop_front();
            lock.unlock();
            work();
            work = nullptr;
            lock.lock();
        }
    }

  private:
    void Run()
    {
        std::unique_lock<std::mutex> lock(_mutex);

        for (;;)
        {
            _wake.wait(lock, [this] { return !_work.empty(); });
            auto work = std::move(_work.front());
            _work.pop_front();
            _busy = true;
            lock.unlock();
            work();
            work = nullptr; // what it holds goes here too
            lock.lock();
            _busy = false;

            if (_work.empty())
                _done.notify_all();
        }
    }

    std::mutex _mutex;
    std::condition_variable _wake, _done;
    std::deque<std::function<void()>> _work;
    bool _running = false, _busy = false;
};

// The last of them lets go of it there.
inline void LetGoBeside(IUnknown* what)
{
    if (what != nullptr)
        Beside::The().Do([what] { what->Release(); });
}

// Pictures made ahead. Whoever makes one asks here first (Take); what is not there is made on the spot, as ever.
class Ahead
{
  public:
    struct Want
    {
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        unsigned int w = 0, h = 0;
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        bool operator==(const Want&) const = default;
    };

    static Ahead& The()
    {
        static Ahead* const the = new Ahead;
        return *the;
    }

    // True once all of them are there. To be asked again on the next frames meanwhile; something else than before, and what was made for that goes.
    bool Ready(ID3D12Device* device, const std::vector<Want>& wants)
    {
        std::lock_guard<std::recursive_mutex> lock(_mutex);
        _idle = 0;

        if (device == _device && wants == _wants)
            return _toMake == 0;

        Clear();
        _device = device, _wants = wants, _toMake = (int) wants.size();
        const unsigned int round = _round;

        for (const Want& w : wants)
        {
            device->AddRef();
            Beside::The().Do(
                [this, device, w, round]
                {
                    ID3D12Resource* made = Make(device, w);
                    std::lock_guard<std::recursive_mutex> lock(_mutex);

                    if (round == _round)
                    {
                        // One that could not be made is made on the spot, and fails there.
                        if (made != nullptr)
                            _made.push_back({ w, made }), made = nullptr;

                        --_toMake;
                    }

                    if (made != nullptr)
                        made->Release();

                    device->Release();
                });
        }

        return wants.empty();
    }

    ID3D12Resource* Take(ID3D12Device* device, const D3D12_RESOURCE_DESC& d, D3D12_RESOURCE_STATES state)
    {
        std::lock_guard<std::recursive_mutex> lock(_mutex);

        if (device != _device || _made.empty() || d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.DepthOrArraySize != 1 || d.MipLevels != 1 ||
            d.SampleDesc.Count != 1 || d.Flags != D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
            return nullptr;

        for (size_t i = 0; i < _made.size(); ++i)
            if (_made[i].first == Want { d.Format, (unsigned int) d.Width, d.Height, state })
            {
                ID3D12Resource* const r = _made[i].second;
                _made.erase(_made.begin() + (ptrdiff_t) i);
                return r;
            }

        return nullptr;
    }

    // Once a frame: what nobody came for.
    void Tick()
    {
        std::lock_guard<std::recursive_mutex> lock(_mutex);

        if (_device != nullptr && ++_idle > 120)
            Clear();
    }

    // Before the device goes.
    void End()
    {
        {
            std::lock_guard<std::recursive_mutex> lock(_mutex);
            Clear();
        }

        Beside::The().Finish();
    }

  private:
    static ID3D12Resource* Make(ID3D12Device* device, const Want& w)
    {
        D3D12_HEAP_PROPERTIES heap {};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d {};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = w.w, d.Height = w.h;
        d.DepthOrArraySize = 1, d.MipLevels = 1;
        d.Format = w.format;
        d.SampleDesc.Count = 1;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        ID3D12Resource* r = nullptr;

        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, w.state, nullptr, __uuidof(ID3D12Resource), (void**) &r)))
            return nullptr;

        return r;
    }

    void Clear()
    {
        for (auto& m : _made)
            LetGoBeside(m.second);

        _made.clear();
        _wants.clear();
        _device = nullptr;
        _toMake = 0;
        ++_round;
    }

    std::recursive_mutex _mutex; // without a thread the work is done where it is asked for
    ID3D12Device* _device = nullptr; // only compared: the pictures hold it
    std::vector<Want> _wants;
    std::vector<std::pair<Want, ID3D12Resource*>> _made;
    int _toMake = 0, _idle = 0;
    unsigned int _round = 0;
};
} // namespace DlssNr
