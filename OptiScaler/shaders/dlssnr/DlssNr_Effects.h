#pragma once
// For tuning, not for playing: the effects' source can come from a file, dlssnr-effects\<name>.hlsl beside OptiScaler, in
// place of the one built in, and be read again while the game runs. A file that does not compile is left aside, and the menu
// says why. Also the three test sliders, which are not saved.
#include <algorithm>
#include <atomic>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <string>
#include <vector>
#include "../Shader_Common.h"
#include <Util.h>

namespace DlssNrEffects
{
// What a file is written against: constants, textures, entry points. One made for another version is refused.
inline constexpr int kInterface = 3;

inline std::atomic<bool> reloadWanted { false };
inline std::atomic<float> edgeWidth { 1.0f };
inline std::atomic<float> reach { 1.0f };
inline std::atomic<float> edgeDetail { 1.0f };
// Test A to D, 0 to 1: they do nothing until an effect from a file reads them (cbuffer b1).
inline std::atomic<float> test[4] {};
// The lights and shadows that move, as v7.28 follows them. Off: as v7.27 did, to compare.
inline std::atomic<bool> followLight = true;

inline std::mutex noteMutex;
inline std::map<std::string, std::string> notes; // by file, what reading it gave

inline void Say(const std::string& file, const std::string& text)
{
    std::lock_guard<std::mutex> lock(noteMutex);
    notes[file] = text;
}

inline void Forget()
{
    std::lock_guard<std::mutex> lock(noteMutex);
    notes.clear();
}

// Every file read, and what came of it. Empty: none, the built in effects run.
inline std::string Note()
{
    std::lock_guard<std::mutex> lock(noteMutex);
    std::string all;

    for (const auto& [file, text] : notes)
        all += (all.empty() ? "" : ", ") + file + ".hlsl " + text;

    return all;
}

// The same root parameter in every effect: b1, four values.
inline D3D12_ROOT_PARAMETER TestParameter()
{
    D3D12_ROOT_PARAMETER p {};
    p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p.Constants = { 1, 0, 4 };
    return p;
}

inline void SetTest(ID3D12GraphicsCommandList* list, UINT index)
{
    const float v[4] = { test[0], test[1], test[2], test[3] };
    list->SetComputeRoot32BitConstants(index, 4, v, 0);
}

// The effect as the file beside OptiScaler has it. Null without one, or when it cannot be used.
inline ID3DBlob* FromFile(const char* name, const char* entry, const std::string& defines = "")
{
    std::error_code ec;
    const auto path = Util::DllPath().remove_filename() / "dlssnr-effects" / (std::string(name) + ".hlsl");

    if (!std::filesystem::exists(path, ec))
        return nullptr;

    std::ifstream file(path, std::ios::binary);
    const std::string own((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());

    if (own.find("// interface " + std::to_string(kInterface)) == std::string::npos)
    {
        Say(name, "is for another version, not used");
        LOG_WARN("DLSS-NR effects: {}.hlsl is made for another version", name);
        return nullptr;
    }

    const std::string code = defines + own;
    ID3DBlob* blob = nullptr;
    ID3DBlob* error = nullptr;
    const HRESULT hr = D3DCompile(code.c_str(), code.size(), nullptr, nullptr, nullptr, entry, "cs_5_0",
                                  D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &error);
    const std::string why = error != nullptr ? std::string((const char*) error->GetBufferPointer()) : std::string();

    if (error != nullptr)
        error->Release();

    if (SUCCEEDED(hr) && blob != nullptr)
    {
        Say(name, "in use");
        LOG_INFO("DLSS-NR effects: {}.hlsl in use, {}", name, entry);
        return blob;
    }

    if (blob != nullptr)
        blob->Release();

    Say(name, "has an error, not used: " + why.substr(0, 300));
    LOG_ERROR("DLSS-NR effects: {}.hlsl, {}: {}", name, entry, why);
    return nullptr;
}

inline ID3DBlob* Compile(const char* name, const std::string& builtIn, const char* entry, const std::string& defines = "")
{
    if (ID3DBlob* blob = FromFile(name, entry, defines); blob != nullptr)
        return blob;

    return CompileShader((defines + builtIn).c_str(), entry, "cs_5_0");
}

// What each effect costs on the GPU, a frame on average: once Test tools has been opened. Only the render thread writes.
enum Cost
{
    Cost_Outline,
    Cost_Fill,
    Cost_Listen,
    Cost_Turn,
    Cost_Spread,
    Cost_Smooth,
    Cost_Light, // the motion, the surroundings and where the light moves
    Cost_Carry, // the edit brought to this frame, or stored with a new answer
    Cost_Apply, // its coarse levels, and laying it on the frame
    Cost_Count
};

// And every step of them alone, for the report: the cache's by their mode, then those of the other effects.
enum Step
{
    Step_Cache = 0,
    Step_Turn = 32,
    Step_Fill = 40,
    Step_Outline = 48,
    Step_Spread = 56,
    Step_Listen = 64,
    Step_Picture = 72, // what the model is shown and what is made of its answer: by the mode of dlssnr.hlsl
    Step_Count = 104
};

inline const char* StepGroup(int step)
{
    return step < Step_Turn ? "cache" : step < Step_Fill ? "turn" : step < Step_Outline ? "fill" : step < Step_Spread ? "outline"
                                                                 : step < Step_Listen ? "spread" : step < Step_Picture ? "listen" : "picture";
}

inline int StepNumber(int step) { return step < Step_Turn ? step : step >= Step_Picture ? step - Step_Picture : (step - Step_Turn) % 8; }

class Clock
{
  public:
    std::atomic<bool> wanted { false };
    std::atomic<float> ms[Cost_Count] {};
    std::atomic<float> steps[Step_Count] {};
    // Every step timed alone, nothing beside it: each waits until the one before is done. Slower, so only while measuring.
    std::atomic<bool> alone { false };
    std::atomic<float> stepsAlone[Step_Count] {};
    std::atomic<int> framesAlone { 0 };

    // what: one of Cost, or Cost_Count and a Step.
    int Begin(ID3D12GraphicsCommandList* list, int what)
    {
        if (!wanted || !Ready(list) || _used[_slot] >= kPairs)
            return -1;

        const int pair = _slot * kPairs + _used[_slot];
        _what[pair] = what;
        ++_used[_slot];
        _alone[_slot] = alone;
        WaitForAll(list, what);
        list->EndQuery(_heap, D3D12_QUERY_TYPE_TIMESTAMP, pair * 2);
        return pair;
    }

    void End(ID3D12GraphicsCommandList* list, int pair)
    {
        if (pair < 0 || _heap == nullptr)
            return;

        WaitForAll(list, _what[pair]);
        list->EndQuery(_heap, D3D12_QUERY_TYPE_TIMESTAMP, pair * 2 + 1);
    }

    // At the end of a frame's work. What is read was written kFrames ago: the GPU is well past it.
    void Frame(ID3D12GraphicsCommandList* list, ID3D12CommandQueue* queue)
    {
        if (_heap == nullptr || queue == nullptr)
            return;

        if (_used[_slot] > 0)
            list->ResolveQueryData(_heap, D3D12_QUERY_TYPE_TIMESTAMP, _slot * kPairs * 2, _used[_slot] * 2, _readback,
                                   (UINT64) _slot * kPairs * 2 * sizeof(UINT64));

        _slot = (_slot + 1) % kFrames;
        UINT64 frequency = 0;
        UINT64* ticks = nullptr;

        if (_filled >= kFrames && SUCCEEDED(queue->GetTimestampFrequency(&frequency)) && frequency != 0 &&
            SUCCEEDED(_readback->Map(0, nullptr, (void**) &ticks)) && ticks != nullptr)
        {
            float sum[Cost_Count + Step_Count] {};

            for (int i = 0; i < _used[_slot]; ++i)
            {
                const int pair = _slot * kPairs + i;
                const UINT64 a = ticks[pair * 2], b = ticks[pair * 2 + 1];

                if (b > a && b - a < frequency / 10)
                    sum[_what[pair]] += (float) ((double) (b - a) * 1000.0 / (double) frequency);
            }

            const D3D12_RANGE nothing { 0, 0 };
            _readback->Unmap(0, &nothing);

            // Those frames say nothing about the usual ones.
            if (_alone[_slot])
            {
                const int n = framesAlone.load();

                for (int i = 0; i < Step_Count; ++i)
                    stepsAlone[i] = (stepsAlone[i] * n + sum[Cost_Count + i]) / (float) (n + 1);

                framesAlone = n + 1;
            }
            else
            {
                for (int i = 0; i < Cost_Count; ++i)
                    ms[i] = ms[i] * 0.97f + sum[i] * 0.03f;

                for (int i = 0; i < Step_Count; ++i)
                    steps[i] = steps[i] * 0.97f + sum[Cost_Count + i] * 0.03f;
            }
        }

        _filled = _filled < kFrames ? _filled + 1 : _filled;
        _used[_slot] = 0;
        _alone[_slot] = false;
    }

    void StartAlone()
    {
        for (auto& s : stepsAlone)
            s = 0.0f;

        framesAlone = 0;
        alone = true;
    }

    // "cache 1: 0.96, cache 10: 0.35, ...", the dearest first.
    static std::string Words(const std::atomic<float> (&of)[Step_Count])
    {
        std::vector<std::pair<float, int>> all;

        for (int i = 0; i < Step_Count; ++i)
            if (const float v = of[i].load(); v >= 0.005f)
                all.push_back({ v, i });

        std::sort(all.rbegin(), all.rend());
        std::string text;

        for (const auto& [v, i] : all)
        {
            char one[48];
            snprintf(one, sizeof(one), "%s%s %d: %.2f", text.empty() ? "" : ", ", StepGroup(i), StepNumber(i), v);
            text += one;
        }

        return text;
    }

    void Release()
    {
        if (_heap != nullptr)
            _heap->Release();

        if (_readback != nullptr)
            _readback->Release();

        _heap = nullptr;
        _readback = nullptr;
        _broken = false;
        _slot = _filled = 0;

        for (int& u : _used)
            u = 0;
    }

  private:
    static constexpr int kPairs = 160;
    static constexpr int kFrames = 8;

    ID3D12QueryHeap* _heap = nullptr;
    ID3D12Resource* _readback = nullptr;
    bool _broken = false;
    int _slot = 0;
    int _filled = 0;
    int _used[kFrames] {};
    int _what[kFrames * kPairs] {};
    bool _alone[kFrames] {};

    void WaitForAll(ID3D12GraphicsCommandList* list, int what) const
    {
        if (!alone || what < Cost_Count)
            return;

        D3D12_RESOURCE_BARRIER b {};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        list->ResourceBarrier(1, &b);
    }

    bool Ready(ID3D12GraphicsCommandList* list)
    {
        if (_heap != nullptr || _broken)
            return _heap != nullptr;

        ID3D12Device* device = nullptr;

        if (FAILED(list->GetDevice(IID_PPV_ARGS(&device))) || device == nullptr)
            return false;

        D3D12_QUERY_HEAP_DESC hd {};
        hd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        hd.Count = kFrames * kPairs * 2;
        D3D12_HEAP_PROPERTIES hp { D3D12_HEAP_TYPE_READBACK };
        D3D12_RESOURCE_DESC rd {};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = hd.Count * sizeof(UINT64);
        rd.Height = 1;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        if (FAILED(device->CreateQueryHeap(&hd, IID_PPV_ARGS(&_heap))) ||
            FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                   IID_PPV_ARGS(&_readback))))
        {
            Release();
            _broken = true;
        }

        device->Release();
        return _heap != nullptr;
    }
};

inline Clock gpuClock;

struct Timed
{
    ID3D12GraphicsCommandList* list;
    int pair;

    Timed(ID3D12GraphicsCommandList* l, Cost what) : list(l), pair(gpuClock.Begin(l, what)) {}
    Timed(ID3D12GraphicsCommandList* l, Step first, int number) : list(l), pair(gpuClock.Begin(l, Cost_Count + first + number)) {}
    ~Timed() { gpuClock.End(list, pair); }
    Timed(const Timed&) = delete;
    Timed& operator=(const Timed&) = delete;
};
} // namespace DlssNrEffects
