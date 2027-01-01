#include "pch.h"

#include <d3dcompiler.h>

#include <map>
#include <mutex>
#include <string>
#include <string_view>

#ifdef _DEBUG
#include <imgui/ImGuiNotify.hpp>
#endif

// The same one again is not compiled again: some effects are made anew when a size changes, and theirs took a tenth of a second.
ID3DBlob* CompileShader(const char* shaderCode, const char* entryPoint, const char* target)
{
    static std::mutex mutex;
    static auto* const made = new std::map<std::pair<size_t, std::string>, ID3DBlob*>;
    const std::pair<size_t, std::string> key { std::hash<std::string_view> {}(shaderCode), std::to_string(strlen(shaderCode)) + entryPoint + target };

    {
        std::lock_guard<std::mutex> lock(mutex);

        if (const auto it = made->find(key); it != made->end())
        {
            it->second->AddRef();
            return it->second;
        }
    }

    ID3DBlob* shaderBlob = nullptr;
    ID3DBlob* errorBlob = nullptr;

    HRESULT hr = D3DCompile(shaderCode, strlen(shaderCode), nullptr, nullptr, nullptr, entryPoint, target,
                            D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &shaderBlob, &errorBlob);

    if (FAILED(hr))
    {
        LOG_ERROR("error while compiling shader");

#ifdef _DEBUG
        ImGui::InsertNotification({ ImGuiToastType::Error, 10000, "Error while compiling a shader!" });
#endif

        if (errorBlob)
        {
            LOG_ERROR("error while compiling shader : {0}", (char*) errorBlob->GetBufferPointer());
            errorBlob->Release();
        }

        if (shaderBlob)
            shaderBlob->Release();

        return nullptr;
    }

    if (errorBlob)
        errorBlob->Release();

    std::lock_guard<std::mutex> lock(mutex);

    if (shaderBlob != nullptr && made->emplace(key, shaderBlob).second)
        shaderBlob->AddRef();

    return shaderBlob;
}
