#pragma once

// What of the video memory we take ourselves, for the one who works on it ([DlssNr] MemoryReport): each texture and buffer that is made out
// of this DLL, where from, and how much of it is still there. A resource tells when it goes: an object of ours hangs on it.

#include <d3d12.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace DlssNr
{
struct OursTaken
{
    struct Row
    {
        double mb = 0.0;
        int count = 0;
    };
    std::mutex mutex;
    std::map<std::string, Row> rows;
    double now = 0.0;

    static OursTaken& The()
    {
        static OursTaken* one = new OursTaken();
        return *one;
    }
};

class OursGoes final : public IUnknown
{
  public:
    OursGoes(std::string name, double mb) : _name(std::move(name)), _mb(mb) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override
    {
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++_count; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG left = --_count;

        if (left == 0)
        {
            {
                auto& t = OursTaken::The();
                std::lock_guard<std::mutex> lock(t.mutex);
                auto& r = t.rows[_name];
                r.mb -= _mb, --r.count, t.now -= _mb;
            }
            delete this;
        }

        return left;
    }

  private:
    std::atomic<ULONG> _count = 1;
    std::string _name;
    double _mb;
};

inline void NoteOurs(ID3D12Device* device, const D3D12_RESOURCE_DESC* d, ID3D12Resource* made, void* from)
{
    HMODULE module = nullptr;

    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR) from, &module))
        return;

    char path[MAX_PATH] {};
    GetModuleFileNameA(module, path, MAX_PATH);
    const std::string whole = path;
    const auto info = device->GetResourceAllocationInfo(0, 1, d);
    const double mb = (double) info.SizeInBytes / 1048576.0;

    if (mb < 0.5)
        return;

    const std::string name = std::format("{}+{:X} {}x{} format {}", whole.substr(whole.find_last_of('\\') + 1), (size_t) from - (size_t) module, d->Width, d->Height, (int) d->Format);
    {
        auto& t = OursTaken::The();
        std::lock_guard<std::mutex> lock(t.mutex);
        auto& r = t.rows[name];
        r.mb += mb, ++r.count, t.now += mb;
    }
    static const GUID key = { 0x5b0f1c2e, 0x7a41, 0x4c55, { 0x9d, 0x21, 0x33, 0x8e, 0x10, 0x52, 0xaa, 0x07 } };
    auto* const goes = new OursGoes(name, mb);
    made->SetPrivateDataInterface(key, goes);
    goes->Release();
}

// The modules other than the game: every line of it, the largest first.
inline void SayOurs()
{
    auto& t = OursTaken::The();
    std::lock_guard<std::mutex> lock(t.mutex);
    std::vector<std::pair<double, std::string>> order;

    for (const auto& [name, r] : t.rows)
        if (r.count > 0)
            order.emplace_back(r.mb, std::format("{} x{}", name, r.count));

    std::sort(order.rbegin(), order.rend());
    int said = 0;

    for (const auto& [mb, name] : order)
        if (said++ < 120)
            LOG_INFO("Taken: {:7.1f} MB  {}", mb, name);
}
} // namespace DlssNr
