// Where DLSS 5 knows what is skin (dlssnr/DlssNr_SkinRead.h): found among its kernels, and read as it lies there.
#include "check.h"
#include <dlssnr/DlssNr_SkinRead.h>
#include <dlssnr/DlssNr_SkinWeights.h>
#include <dlssnr/NrPassBorrowTables.h>
#include <algorithm>
#include <array>
#include <random>
#include <string>
#include <vector>

using namespace DlssNrSkinRead;

struct Kernel
{
    std::string name;
    std::vector<unsigned char> params;
    unsigned int grid[3] { 1, 1, 1 };
};

static Kernel Simple(const char* name, uint64_t from = 0)
{
    Kernel k { name, std::vector<unsigned char>(64) };
    std::memcpy(k.params.data(), &from, 8);
    return k;
}

static Kernel Writer(uint64_t to, unsigned int rows, unsigned int cols, bool fp8 = true)
{
    Kernel k { std::string("cc_tform_fused_swin_8h_256_2_outview_x1") + (fp8 ? "_fp8" : ""), std::vector<unsigned char>(88), { (cols + 7) / 8, (rows + 7) / 8, 1 } };
    std::memcpy(&k.params[8], &to, 8), std::memcpy(&k.params[32], &rows, 4), std::memcpy(&k.params[36], &cols, 4);
    return k;
}

static std::vector<Kernel> Model(bool large, uint64_t at, unsigned int rows, unsigned int cols, bool fp8 = true)
{
    std::vector<Kernel> m { Simple("cc_cb_clear"), Simple("cc_pre_block"), Simple("cc_tform_fused_swin_8h_256_2_downsample_fp8"), Simple("cc_tform_fused_swin_8h_256_2_upsample_x_fp8") };

    for (int i = 0; i < (large ? 6 : 0); ++i)
        m.push_back(Simple("cc_tform_fused_swin_8h_256_2_chained_x_fp8"));

    m.push_back(Writer(at, rows, cols, fp8));
    m.push_back(Simple("cc_tform_fused_swin_4h_128_2_upsample_x_fp8", at));
    m.push_back(Simple("cc_post"));
    return m;
}

static int Run(Reader& r, const std::vector<Kernel>& m, Found& f, size_t from = 0, size_t to = 1000)
{
    int at = -1;

    for (size_t i = 0; i < m.size(); ++i)
    {
        if (r.Before(m[i].name.c_str(), m[i].params.data(), (unsigned int) m[i].params.size(), m[i].grid, i >= from && i < to, f))
        {
            CHECK(at < 0);
            at = (int) i;
        }
    }

    return at;
}

int main()
{
    for (bool large : { true, false })
        for (bool fp8 : { true, false })
        {
            Reader r;
            Found f;
            const auto m = Model(large, 0x10000, 68, 120, fp8);
            const int follower = (int) m.size() - 2;

            for (int frame = 0; frame < 3; ++frame)
            {
                CHECK(Run(r, m, f) == follower && !r.Odd());
                CHECK(f.tensor == 0x10000 && f.rows == 68 && f.cols == 120 && f.bytes == (fp8 ? 1 : 2) && f.net == (large ? 0 : 1));
            }

            // Half a pass, and the other half: once, in the half that the next kernel is in.
            for (size_t cut = 1; cut < m.size(); ++cut)
            {
                CHECK((Run(r, m, f, 0, cut) >= 0) == (cut > (size_t) follower));
                CHECK((Run(r, m, f, cut) >= 0) == (cut <= (size_t) follower));
            }
        }

    // The networks that are known: where a pass that borrows at this size takes it from as well (the fourth cut).
    for (const auto& v : NrPassBorrow::Tables::kVariants)
    {
        std::vector<Kernel> m;
        int writer = -1;

        for (int i = 0; i < v.count; ++i)
        {
            const std::string name = v.kernels[i].name;
            m.push_back(Simple(name.c_str(), writer >= 0 && writer == i - 1 ? 0x10000 : 0x90000));
            m.back().params.resize(v.kernels[i].paramSize);

            if (name.find("_256_") != std::string::npos && name.find("outview") != std::string::npos)
            {
                writer = i, m.back() = Writer(0x10000, 92, 160);
                m.back().name = name;
            }
        }

        Reader r;
        Found f;
        const int at = Run(r, m, f);
        bool cut = false;

        for (int c = 0; c < v.cutCount; ++c)
            cut |= v.cuts[c].last + 1 == at;

        CHECK(at > 0 && cut && f.net == (v.model[0] == 'A' ? 0 : 1) && f.bytes == 1);
        printf("%s %s %s: kernel %d of %d\n", v.model, v.runtimeName, v.layout, at, v.count);
    }

    // Anything that is not as it is known: nothing is read.
    auto none = [](auto change)
    {
        auto m = Model(true, 0x10000, 68, 120);
        change(m);
        Reader r;
        Found f;
        return Run(r, m, f) < 0;
    };
    CHECK(!none([](auto&) {}));
    CHECK(none([](auto& m) { m[m.size() - 2] = Simple("cc_tform_fused_swin_4h_128_2_upsample_x_fp8", 0x20000); })); // it takes something else
    CHECK(none([](auto& m) { m[m.size() - 2].name = "cc_tform_fused_swin_4h_64_2_upsample_x_fp8"; }));
    CHECK(none([](auto& m) { m.insert(m.end() - 2, Simple("cc_other")); }));
    CHECK(none([](auto& m) { m.erase(m.begin() + 5); })); // five of six
    CHECK(none([](auto& m) { m[m.size() - 3].params.resize(80); }));
    CHECK(none([](auto& m) { m[m.size() - 3].grid[0] = 99; }));
    CHECK(none([](auto& m) { m[m.size() - 3] = Writer(0x10000, 66, 120); }));
    CHECK(none([](auto& m) { m[m.size() - 3] = Writer(0x10000, 4000, 120); }));
    CHECK(none([](auto& m) { m[m.size() - 3] = Writer(0, 68, 120); }));
    {
        // 960 x 540: 60 x 36.
        Reader r;
        Found f;
        CHECK(Run(r, Model(true, 0x10000, 36, 60), f) < 0 && r.Uneven() && !r.Odd());
        CHECK(Run(r, Model(true, 0x10000, 36, 68), f) < 0 && r.Uneven() && !r.Odd());
        CHECK(Run(r, Model(true, 0x10000, 40, 64), f) > 0 && !r.Uneven() && !r.Odd());
    }
    CHECK(none([](auto& m) { m[m.size() - 3].name = "sl_other"; }));
    {
        Reader r;
        Found f;
        unsigned int grid[3] {};
        CHECK(!r.Before(nullptr, nullptr, 0, grid, true, f) && !r.Before("cc_tform_fused_swin_8h_256_2_outview_x", nullptr, 88, grid, true, f));
    }

    // Each number of each token has a place of its own, and each weight is used once.
    for (int bytes : { 1, 2 })
    {
        const unsigned int tokens = 96;
        std::vector<int> taken(tokens * 256 * bytes);

        for (unsigned int t = 0; t < tokens; ++t)
            for (unsigned int k = 0; k < 256; ++k)
            {
                const size_t at = ByteOf(tokens, t, k, bytes);
                CHECK(at + bytes <= taken.size() && at % bytes == 0 && ++taken[at] == 1);
            }

        // As the shader goes through them.
        for (unsigned int t = 0; t < tokens; ++t)
            for (unsigned int tile = 0; tile < 16u * bytes; ++tile)
                for (unsigned int k = 0; k < 16u / bytes; ++k)
                    CHECK(ByteOf(tokens, t, tile * (16 / bytes) + k, bytes) == (tile * (tokens / 32) + (t >> 5)) * 512 + (t & 31) * 16 + k * bytes);
    }

    std::array<int, 256> used {};

    for (int k = 0; k < 256; ++k)
        ++used[(size_t) WeightOf(k)];

    CHECK(std::all_of(used.begin(), used.end(), [](int n) { return n == 1; }));
    CHECK(OfByte(0) == 0.0f && OfByte(0x38) == 1.0f && OfByte(0xb8) == -1.0f && OfByte(1) == 1.0f / 512.0f && OfByte(0x7f) == 480.0f && OfByte(0x3c) == 1.5f);

    for (const auto* w : { &kLarge, &kSmall, &kSmallHalf, &kSmallMadeOver })
        for (float v : w->w)
            CHECK(std::isfinite(v) && std::fabs(v) < 2.0f);

    return Over("skin");
}
