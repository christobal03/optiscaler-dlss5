// What is made and let go beside the game (dlssnr/DlssNr_Made.h), with a device that only counts.
#include "check.h"
#ifdef _WIN32
int main() { return 0; }
#else
#include <chrono>
#include <cstdint>
#include <cstring>
#include <atomic>
#include <utility>
#include <d3d12.h> // of standin/
#include <dlssnr/DlssNr_Made.h>

using namespace DlssNr;

static bool Until(auto&& what)
{
    for (int i = 0; i < 2000; ++i)
    {
        if (what())
            return true;

        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    return false;
}

int main()
{
    {
        ID3D12Device device;
        auto& ahead = Ahead::The();
        auto wants = [](unsigned int w) { return std::vector<Ahead::Want> { { DXGI_FORMAT_R16G16B16A16_FLOAT, w, 90 }, { DXGI_FORMAT_R16G16B16A16_FLOAT, w, 90 }, { DXGI_FORMAT_R16G16_FLOAT, w, 50 } }; };
        auto desc = [](const Ahead::Want& w) { D3D12_RESOURCE_DESC d {}; d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; d.Width = w.w; d.Height = w.h; d.DepthOrArraySize = d.MipLevels = 1; d.Format = w.format; d.SampleDesc.Count = 1; d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS; return d; };
        const auto rest = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

        // Made once, taken once each.
        CHECK(Until([&] { return ahead.Ready(&device, wants(160)); }));
        CHECK(g_made == 3);
        ID3D12Resource* a = ahead.Take(&device, desc(wants(160)[0]), rest);
        ID3D12Resource* b = ahead.Take(&device, desc(wants(160)[0]), rest);
        CHECK(a != nullptr && b != nullptr && a != b);
        CHECK(ahead.Take(&device, desc(wants(160)[0]), rest) == nullptr);
        CHECK(ahead.Take(&device, desc(wants(161)[0]), rest) == nullptr);
        CHECK(ahead.Take(&device, desc(wants(160)[2]), D3D12_RESOURCE_STATE_COPY_DEST) == nullptr);
        ID3D12Device other;
        CHECK(ahead.Take(&other, desc(wants(160)[2]), rest) == nullptr);
        LetGoBeside(a), LetGoBeside(b);

        // Another size before anybody came, again and again: nothing is left behind.
        for (unsigned int w = 200; w < 260; ++w)
            ahead.Ready(&device, wants(w));

        CHECK(Until([&] { return ahead.Ready(&device, wants(259)); }));
        Beside::The().Finish();
        CHECK(g_alive == 3);

        // Nobody came for them.
        for (int i = 0; i < 130; ++i)
            ahead.Tick();

        Beside::The().Finish();
        CHECK(g_alive == 0);
        CHECK(ahead.Ready(&device, {}));

        // One that cannot be made does not hold up the rest.
        g_fail = true;
        CHECK(Until([&] { return ahead.Ready(&device, wants(300)); }));
        CHECK(ahead.Take(&device, desc(wants(300)[0]), rest) == nullptr);
        g_fail = false;
        ahead.Ready(&device, wants(400));
        ahead.End();
        CHECK(g_alive == 0);
        CHECK(device.refs == 1 && other.refs == 1);
    }

    return Over("ahead");
}
#endif
