#pragma once
// For tuning, not for playing: the effects' source can come from a file, dlssnr-effects\<name>.hlsl beside OptiScaler, in
// place of the one built in, and be read again while the game runs. A file that does not compile is left aside, and the menu
// says why. Also the three test sliders, which are not saved.
#include <atomic>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include "../Shader_Common.h"
#include <Util.h>

namespace DlssNrEffects
{
// What a file is written against: constants, textures, entry points. One made for another version is refused.
inline constexpr int kInterface = 2;

inline std::atomic<bool> reloadWanted { false };
inline std::atomic<float> edgeWidth { 1.0f };
inline std::atomic<float> reach { 1.0f };
inline std::atomic<float> edgeDetail { 1.0f };
// Test A to D, 0 to 1: they do nothing until an effect from a file reads them (cbuffer b1).
inline std::atomic<float> test[4] {};

inline std::mutex noteMutex;
inline std::string note; // what the last reading of the files gave

inline void Say(const std::string& text)
{
    std::lock_guard<std::mutex> lock(noteMutex);
    note = text;
}

inline std::string Note()
{
    std::lock_guard<std::mutex> lock(noteMutex);
    return note;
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

inline ID3DBlob* Compile(const char* name, const std::string& builtIn, const char* entry, const std::string& defines = "")
{
    std::error_code ec;
    const auto path = Util::DllPath().remove_filename() / "dlssnr-effects" / (std::string(name) + ".hlsl");

    if (std::filesystem::exists(path, ec))
    {
        std::ifstream file(path, std::ios::binary);
        const std::string own((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        const std::string wanted = "// interface " + std::to_string(kInterface);

        if (own.find(wanted) == std::string::npos)
        {
            Say(std::string(name) + ".hlsl is made for another version: not used");
            LOG_WARN("DLSS-NR effects: {}.hlsl is made for another version", name);
        }
        else
        {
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
                Say(std::string(name) + ".hlsl in use");
                LOG_INFO("DLSS-NR effects: {}.hlsl in use, {}", name, entry);
                return blob;
            }

            if (blob != nullptr)
                blob->Release();

            Say(std::string(name) + ".hlsl has an error, not used: " + why.substr(0, 300));
            LOG_ERROR("DLSS-NR effects: {}.hlsl, {}: {}", name, entry, why);
        }
    }

    return CompileShader((defines + builtIn).c_str(), entry, "cs_5_0");
}
} // namespace DlssNrEffects
