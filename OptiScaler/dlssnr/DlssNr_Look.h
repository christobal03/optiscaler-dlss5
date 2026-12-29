#pragma once

// How far the picture of a setting is from the one of DLSS 5 with nothing saved, out of the pictures Measure my settings takes.
//
// What counts is not the picture itself, which moves on between two of them, but what DLSS 5 changed in it: how much lighter or
// darker each place became. The camera breathes: every frame is laid on the first one before. Nothing here knows the GPU.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace DlssNrLook
{
struct Frame
{
    int step = 0;
    std::vector<float> game, seen; // light, half the size of the small pictures
    float detail = -1.0f; // of a whole frame: how much fine detail there is, against the game's own picture
};

struct Size
{
    int w = 0, h = 0;
};

inline float Small(unsigned int v, int bits)
{
    const unsigned int e = v >> bits, m = v & ((1u << bits) - 1u);
    return e == 0 ? std::ldexp((float) m, -14 - bits) : std::ldexp(1.0f + (float) m / (float) (1u << bits), (int) std::min(e, 30u) - 15);
}

// R11G11B10_FLOAT, four texels into one.
inline std::vector<float> Light(const uint8_t* data, size_t pitch, int w, int h, Size& size)
{
    size = { w / 2, h / 2 };
    std::vector<float> out((size_t) size.w * size.h);

    for (int y = 0; y < size.h; ++y)
        for (int x = 0; x < size.w; ++x)
        {
            float sum = 0.0f;

            for (int k = 0; k < 4; ++k)
            {
                uint32_t v;
                std::memcpy(&v, data + (size_t) (y * 2 + (k >> 1)) * pitch + (size_t) (x * 2 + (k & 1)) * 4, 4);
                sum += 0.2126f * Small(v & 2047, 6) + 0.7152f * Small((v >> 11) & 2047, 6) + 0.0722f * Small(v >> 22, 5);
            }

            out[(size_t) y * size.w + x] = sum * 0.25f;
        }

    return out;
}

// How much the finest detail stands out in the middle of a whole frame, DLSS 5's against the game's own: from one texel to the
// ones around it. seen and game: R11G11B10_FLOAT.
inline float Detail(const uint8_t* seen, size_t seenPitch, const uint8_t* game, size_t gamePitch, int w, int h)
{
    auto light = [](const uint8_t* data, size_t pitch, int x, int y)
    {
        uint32_t v;
        std::memcpy(&v, data + (size_t) y * pitch + (size_t) x * 4, 4);
        return 0.2126f * Small(v & 2047, 6) + 0.7152f * Small((v >> 11) & 2047, 6) + 0.0722f * Small(v >> 22, 5);
    };
    double sum[2] {}, mean = 0.0;
    int n = 0;

    for (int y = h / 4; y < h * 3 / 4; y += 16)
        for (int x = w / 4; x < w * 3 / 4; x += 16)
            mean += light(game, gamePitch, x, y), ++n;

    const float floor = (float) std::max(mean / std::max(n, 1) * 0.1, 1e-7);

    for (int y = h / 4; y < h * 3 / 4; y += 3)
        for (int x = w / 4; x < w * 3 / 4; x += 3)
            for (int k = 0; k < 2; ++k)
            {
                const uint8_t* data = k == 0 ? seen : game;
                const size_t pitch = k == 0 ? seenPitch : gamePitch;
                auto at = [&](int dx, int dy) { return std::log2(light(data, pitch, x + dx, y + dy) + floor); };
                const double d = at(0, 0) - 0.25 * (at(1, 0) + at(-1, 0) + at(0, 1) + at(0, -1));
                sum[k] += d * d;
            }

    return sum[1] > 1e-9 ? (float) std::sqrt(sum[0] / sum[1]) : -1.0f;
}

// Of every step, how much of that is left of what there is at its best, percent; -1 where it is not known.
inline std::vector<double> Details(const std::vector<Frame>& frames, int steps, const std::vector<int>& best)
{
    std::vector<double> sum((size_t) std::max(steps, 0), 0.0), out((size_t) std::max(steps, 0), -1.0);
    std::vector<int> n((size_t) std::max(steps, 0), 0);

    for (const Frame& f : frames)
        if (f.detail > 0.0f && f.step >= 0 && f.step < steps)
            sum[(size_t) f.step] += f.detail, ++n[(size_t) f.step];

    double whole = 0.0;
    int k = 0;

    for (int b : best)
        if (b >= 0 && b < steps && n[(size_t) b] > 0)
            whole += sum[(size_t) b] / n[(size_t) b], ++k;

    if (k > 0 && whole > 0.0)
        for (size_t i = 0; i < out.size(); ++i)
            if (n[i] > 0)
                out[i] = 100.0 * sum[i] / n[i] / (whole / k);

    return out;
}

namespace detail
{
// The mean over three by three; what is not a number does not count.
inline std::vector<float> Soft(const std::vector<float>& a, Size s)
{
    std::vector<float> out(a.size(), NAN);

    for (int y = 0; y < s.h; ++y)
        for (int x = 0; x < s.w; ++x)
        {
            float sum = 0.0f;
            int n = 0;

            for (int j = std::max(y - 1, 0); j <= std::min(y + 1, s.h - 1); ++j)
                for (int i = std::max(x - 1, 0); i <= std::min(x + 1, s.w - 1); ++i)
                    if (const float v = a[(size_t) j * s.w + i]; !std::isnan(v))
                        sum += v, ++n;

            if (n >= 5)
                out[(size_t) y * s.w + x] = sum / (float) n;
        }

    return out;
}

inline float Off(const std::vector<float>& a, const std::vector<float>& ref, Size s, int dx, int dy)
{
    constexpr int kEdge = 14;
    double sum = 0.0;
    int n = 0;

    for (int y = kEdge; y < s.h - kEdge; y += 3)
        for (int x = kEdge + y % 2; x < s.w - kEdge; x += 3)
            sum += std::min(std::fabs(a[(size_t) (y + dy) * s.w + x + dx] - ref[(size_t) y * s.w + x]), 0.5f), ++n;

    return (float) (sum / std::max(n, 1));
}

// Where a lies on ref, in texels and parts of one.
inline void Lay(const std::vector<float>& a, const std::vector<float>& ref, Size s, float (&by)[2])
{
    int bx = 0, bz = 0;
    float best = 1e9f;

    for (int dy = -12; dy <= 12; dy += 2)
        for (int dx = -12; dx <= 12; dx += 2)
            if (const float o = Off(a, ref, s, dx, dy); o < best)
                best = o, bx = dx, bz = dy;

    const int cx = bx, cy = bz;

    for (int dy = cy - 1; dy <= cy + 1; ++dy)
        for (int dx = cx - 1; dx <= cx + 1; ++dx)
            if (const float o = Off(a, ref, s, dx, dy); o < best)
                best = o, bx = dx, bz = dy;

    // Between two texels: the bottom of the curve through it and its neighbours.
    auto between = [&](float before, float after)
    {
        const float bend = before + after - 2.0f * best;
        return bend > 1e-6f ? std::clamp(0.5f * (before - after) / bend, -0.5f, 0.5f) : 0.0f;
    };

    by[0] = (float) bx + between(Off(a, ref, s, bx - 1, bz), Off(a, ref, s, bx + 1, bz));
    by[1] = (float) bz + between(Off(a, ref, s, bx, bz - 1), Off(a, ref, s, bx, bz + 1));
}

inline float At(const std::vector<float>& a, Size s, float x, float y)
{
    const int i = (int) std::floor(x), j = (int) std::floor(y);

    if (i < 0 || j < 0 || i + 1 >= s.w || j + 1 >= s.h)
        return NAN;

    const float u = x - (float) i, v = y - (float) j;
    const float* p = a.data() + (size_t) j * s.w + i;
    return (p[0] * (1 - u) + p[1] * u) * (1 - v) + (p[s.w] * (1 - u) + p[s.w + 1] * u) * v;
}
} // namespace detail

// Of every step, the part of the picture that is visibly lighter or darker than at its best, in percent; -1 where it is not known.
// best: the steps with nothing saved, one or two; what changed in the scene between those two is taken off.
inline std::vector<double> Differs(std::vector<Frame>& frames, Size s, int steps, const std::vector<int>& best, double* noise = nullptr)
{
    constexpr float kSeen = 0.15f; // a tenth lighter or darker
    std::vector<double> all((size_t) std::max(steps, 0), -1.0);
    const size_t texels = (size_t) s.w * s.h;
    const Frame* first = nullptr;

    for (const Frame& f : frames)
        if (first == nullptr && !best.empty() && f.step == best.front() && f.game.size() == texels)
            first = &f;

    if (first == nullptr)
        return all;

    // Black is where it says little: a tenth of the mean light.
    double mean = 0.0;

    for (float v : first->game)
        mean += v;

    const float floor = (float) std::max(mean / (double) texels * 0.1, 1e-7);

    for (Frame& f : frames)
        for (auto* a : { &f.game, &f.seen })
            for (float& v : *a)
                v = std::log2(std::max(v, 0.0f) + floor);

    struct Step
    {
        std::vector<float> change, game;
        std::vector<unsigned short> n;
        int frames = 0;
    };

    const std::vector<float>& ref = first->game;
    std::vector<Step> of((size_t) steps);

    for (Frame& f : frames)
    {
        if (f.step < 0 || f.step >= steps || f.game.size() != texels || f.seen.size() != texels)
            continue;

        Step& to = of[(size_t) f.step];

        if (to.change.empty())
            to.change.assign(texels, 0.0f), to.game.assign(texels, 0.0f), to.n.assign(texels, 0);

        float by[2] {};

        if (&f != first)
            detail::Lay(f.game, ref, s, by);

        for (int y = 0; y < s.h; ++y)
            for (int x = 0; x < s.w; ++x)
            {
                const float g = detail::At(f.game, s, (float) x + by[0], (float) y + by[1]);
                const float o = detail::At(f.seen, s, (float) x + by[0], (float) y + by[1]);

                if (std::isnan(g) || std::isnan(o))
                    continue;

                const size_t k = (size_t) y * s.w + x;
                to.change[k] += o - g, to.game[k] += g, ++to.n[k];
            }

        ++to.frames;
    }

    for (Step& t : of)
        for (size_t k = 0; k < t.n.size(); ++k)
            if (t.n[k] * 2 >= t.frames && t.n[k] > 0)
                t.change[k] /= t.n[k], t.game[k] /= t.n[k];
            else
                t.change[k] = t.game[k] = NAN;

    const Step& a = of[(size_t) best.front()];
    const Step& b = best.size() > 1 && best.back() < steps && of[(size_t) best.back()].frames > 0 ? of[(size_t) best.back()] : a;

    if (a.frames == 0)
        return all;

    auto part = [&](const Step& t, float at, bool own)
    {
        std::vector<float> d(texels), g(texels);

        for (size_t k = 0; k < texels; ++k)
        {
            d[k] = own ? b.change[k] - a.change[k] : t.change[k] - (a.change[k] + (b.change[k] - a.change[k]) * at);
            g[k] = t.game[k] - (a.game[k] + (b.game[k] - a.game[k]) * at);
        }

        d = detail::Soft(d, s), g = detail::Soft(g, s);
        const auto own2 = [&]
        {
            std::vector<float> o(texels);

            for (size_t k = 0; k < texels; ++k)
                o[k] = b.change[k] - a.change[k];

            return detail::Soft(o, s);
        }();
        size_t seen = 0, n = 0;

        // Not where something else stands now, or where DLSS 5 at its best did not agree with itself.
        for (size_t k = 0; k < texels; ++k)
            if (!std::isnan(d[k]) && !std::isnan(g[k]) && std::fabs(g[k]) < 0.1f && (own || std::fabs(own2[k]) < kSeen))
                ++n, seen += std::fabs(d[k]) > kSeen;

        return n * 5 >= texels ? 100.0 * (double) seen / (double) n : -1.0;
    };

    const float from = (float) best.front(), span = (float) std::max(best.back() - best.front(), 1);

    for (int k = 0; k < steps; ++k)
        if (of[(size_t) k].frames > 0)
            all[(size_t) k] = part(of[(size_t) k], &a == &b ? 0.0f : std::clamp(((float) k - from) / span, 0.0f, 1.0f), false);

    if (noise != nullptr)
        *noise = &a == &b ? -1.0 : part(b, 1.0f, true);

    return all;
}
} // namespace DlssNrLook
