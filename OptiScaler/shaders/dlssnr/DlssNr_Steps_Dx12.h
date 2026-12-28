#pragma once

// How long each step inside one pass of the model takes, and whether a pass asks for the same things every time.
//
// A pass is some eighty kernels in a row. For a pass to be cut in two, its two halves on two frames, it takes a place in the
// middle, and the second half has to find everything as the first one left it. This only looks: eight runs of every pass, a
// time stamp between the steps, and a note of what each was given. The result goes to a file beside the recordings.
#include "SysUtils.h"

#include <dlssnr/NrPassBorrow.h>

#include <algorithm>
#include <cstring>
#include <format>
#include <fstream>
#include <string>
#include <vector>

class DlssNrSteps_Dx12
{
  public:
    static constexpr int kRuns = 8, kPasses = 3, kSteps = 128, kStamps = kSteps + 1;

    // To begin at that moment, in seconds: what was being measured before has to settle.
    void Ask(double at)
    {
        _at = at;
        _state = State::Asked;
    }

    bool Busy() const { return _state != State::Off; }

    // At the end of every frame. The runs are read when the GPU is long past them.
    void Frame(double now, ID3D12GraphicsCommandList* list, ID3D12CommandQueue* queue, int passes, const std::filesystem::path& file,
               const std::string& about)
    {
        if (_state == State::Asked && now >= _at)
        {
            if (!Make(list))
            {
                _state = State::Off;
                return;
            }

            for (auto& p : _runs)
            {
                p.clear();
                p.reserve(kRuns);
            }

            _passes = std::clamp(passes, 1, kPasses);
            _until = now + 6.0;
            _state = State::Looking;
        }
        else if (_state == State::Looking)
        {
            bool all = true;

            for (int p = 0; p < _passes; ++p)
                all = all && (int) _runs[p].size() >= kRuns;

            if (all || now > _until)
            {
                _state = State::Waiting;
                _wait = 12;
            }
        }
        else if (_state == State::Waiting && --_wait <= 0)
        {
            Write(queue, file, about);
            _state = State::Off;
        }
    }

    void Begin(ID3D12GraphicsCommandList* list, unsigned int pass)
    {
        if (_state != State::Looking || pass >= (unsigned int) kPasses || (int) _runs[pass].size() >= kRuns)
            return;

        _runs[pass].emplace_back();
        _run = &_runs[pass].back();
        _first = ((int) pass * kRuns + (int) _runs[pass].size() - 1) * kStamps;
        _list = list;
        NrPassBorrow::Watch(&DlssNrSteps_Dx12::OnStep, this);
    }

    void End()
    {
        if (_run == nullptr)
            return;

        NrPassBorrow::Watch(nullptr, nullptr);
        const int n = (int) _run->steps.size();

        if (n > 0)
        {
            _list->EndQuery(_heap, D3D12_QUERY_TYPE_TIMESTAMP, _first + n);
            _list->ResolveQueryData(_heap, D3D12_QUERY_TYPE_TIMESTAMP, _first, n + 1, _back, (UINT64) _first * sizeof(UINT64));
        }

        _run = nullptr;
        _list = nullptr;
    }

    void Release()
    {
        if (_heap != nullptr)
            _heap->Release();

        if (_back != nullptr)
            _back->Release();

        _heap = nullptr;
        _back = nullptr;
        _state = State::Off;
    }

  private:
    enum class State
    {
        Off,
        Asked,
        Looking,
        Waiting
    };

    struct Step
    {
        std::string name;
        unsigned int grid[3] = {};
        std::vector<unsigned int> given;
    };

    struct Run
    {
        std::vector<Step> steps;
    };

    static void OnStep(void* self, ID3D12GraphicsCommandList* list, const NrPassBorrow::Seen& seen)
    {
        auto& me = *(DlssNrSteps_Dx12*) self;

        if (me._run == nullptr || list != me._list || (int) me._run->steps.size() >= kSteps)
            return;

        list->EndQuery(me._heap, D3D12_QUERY_TYPE_TIMESTAMP, me._first + (UINT) me._run->steps.size());
        Step s;
        s.name = seen.name;
        std::copy_n(seen.grid, 3, s.grid);

        if (seen.params != nullptr && seen.size <= 4096)
        {
            s.given.resize((seen.size + 3) / 4);
            memcpy(s.given.data(), seen.params, seen.size);
        }

        me._run->steps.push_back(std::move(s));
    }

    bool Make(ID3D12GraphicsCommandList* list)
    {
        if (_heap != nullptr)
            return true;

        ID3D12Device* device = nullptr;

        if (list == nullptr || FAILED(list->GetDevice(IID_PPV_ARGS(&device))) || device == nullptr)
            return false;

        const UINT count = kPasses * kRuns * kStamps;
        D3D12_QUERY_HEAP_DESC hd {};
        hd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        hd.Count = count;
        D3D12_HEAP_PROPERTIES heap {};
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd {};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = (UINT64) count * sizeof(UINT64);
        rd.Height = rd.DepthOrArraySize = rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        const bool made = SUCCEEDED(device->CreateQueryHeap(&hd, IID_PPV_ARGS(&_heap))) &&
                          SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                                    nullptr, IID_PPV_ARGS(&_back)));
        device->Release();

        if (!made)
        {
            Release();
            return false;
        }

        return true;
    }

    void Write(ID3D12CommandQueue* queue, const std::filesystem::path& file, const std::string& about)
    {
        UINT64 frequency = 0;
        const UINT64* ticks = nullptr;

        if (queue == nullptr || FAILED(queue->GetTimestampFrequency(&frequency)) || frequency == 0 ||
            FAILED(_back->Map(0, nullptr, (void**) &ticks)) || ticks == nullptr)
            return;

        std::string text = about + "\n";

        for (int p = 0; p < _passes; ++p)
        {
            const auto& runs = _runs[p];

            if (runs.empty() || runs[0].steps.empty())
            {
                text += std::format("\nPass {}: nothing seen, {} runs\n", p + 1, runs.size());
                continue;
            }

            const size_t n = runs[0].steps.size();
            std::vector<double> ms(n, 0.0);
            double whole = 0.0;
            int good = 0;
            bool alike = true;

            for (size_t r = 0; r < runs.size(); ++r)
            {
                if (runs[r].steps.size() != n)
                {
                    alike = false;
                    continue;
                }

                const UINT64* t = ticks + (p * kRuns + (int) r) * kStamps;

                if (t[n] <= t[0] || t[n] - t[0] > frequency / 10)
                    continue;

                ++good;
                whole += (double) (t[n] - t[0]) * 1000.0 / (double) frequency;

                for (size_t k = 0; k < n; ++k)
                    ms[k] += t[k + 1] > t[k] ? (double) (t[k + 1] - t[k]) * 1000.0 / (double) frequency : 0.0;
            }

            text += std::format("\nPass {}: {} steps, {} runs{}, {:.3f} ms\n", p + 1, n, runs.size(), alike ? "" : " not alike",
                                good > 0 ? whole / good : 0.0);
            double sum = 0.0;

            for (size_t k = 0; k < n; ++k)
            {
                const Step& s = runs[0].steps[k];
                const double one = good > 0 ? ms[k] / good : 0.0;
                sum += one;
                text += std::format("{:3} {:.3f} {:.3f} {} {}x{}x{}", k, one, sum, s.name, s.grid[0], s.grid[1], s.grid[2]);

                // What changes from one run to the next: place in four bytes, and what it was in each.
                for (size_t i = 0; i < s.given.size(); ++i)
                {
                    bool same = true;

                    for (const Run& r : runs)
                        same = same && k < r.steps.size() && i < r.steps[k].given.size() && r.steps[k].given[i] == s.given[i];

                    if (same)
                        continue;

                    text += std::format(" [{}", i * 4);

                    for (const Run& r : runs)
                        text += k < r.steps.size() && i < r.steps[k].given.size() ? std::format(" {:x}", r.steps[k].given[i]) : " -";

                    text += "]";
                }

                text += "\n";
            }

            text += "given, first run\n";

            for (size_t k = 0; k < n; ++k)
            {
                text += std::format("{:3}", k);

                for (unsigned int v : runs[0].steps[k].given)
                    text += std::format(" {:x}", v);

                text += "\n";
            }
        }

        const D3D12_RANGE nothing { 0, 0 };
        _back->Unmap(0, &nothing);

        try
        {
            std::error_code error;
            std::filesystem::create_directories(file.parent_path(), error);
            std::ofstream(file, std::ios::trunc) << text;
        }
        catch (...)
        {
        }
    }

    State _state = State::Off;
    double _at = 0.0, _until = 0.0;
    int _passes = 1, _wait = 0;
    std::vector<Run> _runs[kPasses]; // made room for whole before the first: a pointer goes into it
    Run* _run = nullptr;
    UINT _first = 0;
    ID3D12GraphicsCommandList* _list = nullptr;
    ID3D12QueryHeap* _heap = nullptr;
    ID3D12Resource* _back = nullptr;
};
