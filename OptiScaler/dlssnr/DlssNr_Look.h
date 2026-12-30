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

// Why the picture of a step says something, or not: the parts of it that could be compared.
struct Why
{
    double kept = -1.0;                         // compared, percent; -1 no pictures
    double light = 0.0, own = 0.0, out = 0.0;   // not: other light in the game, DLSS 5 at its best not agreeing with itself, out of sight
    double shift = 0.0;                         // how far the view had moved, texels
    double whole = 0.0;                         // how much lighter all of it was, stops: taken off
    int way = 0;                                // 0 the same light, 1 a broad change of it taken off, 2 some more allowed
};

namespace detail
{
// The mean over a wide square; what is not a number does not count.
inline std::vector<float> Broad(const std::vector<float>& a, Size s, int r)
{
    std::vector<double> sum((size_t) (s.w + 1) * (s.h + 1), 0.0);
    std::vector<int> n(sum.size(), 0);
    const size_t row = (size_t) s.w + 1;

    for (int y = 0; y < s.h; ++y)
        for (int x = 0; x < s.w; ++x)
        {
            const float v = a[(size_t) y * s.w + x];
            const bool ok = !std::isnan(v);
            const size_t k = (size_t) (y + 1) * row + x + 1;
            sum[k] = sum[k - 1] + sum[k - row] - sum[k - row - 1] + (ok ? v : 0.0f);
            n[k] = n[k - 1] + n[k - row] - n[k - row - 1] + (ok ? 1 : 0);
        }

    std::vector<float> out(a.size(), NAN);

    for (int y = 0; y < s.h; ++y)
        for (int x = 0; x < s.w; ++x)
        {
            const size_t x0 = (size_t) std::max(x - r, 0), x1 = (size_t) std::min(x + r + 1, s.w);
            const size_t y0 = (size_t) std::max(y - r, 0) * row, y1 = (size_t) std::min(y + r + 1, s.h) * row;

            if (const int m = n[y1 + x1] - n[y0 + x1] - n[y1 + x0] + n[y0 + x0]; m > 0)
                out[(size_t) y * s.w + x] = (float) ((sum[y1 + x1] - sum[y0 + x1] - sum[y1 + x0] + sum[y0 + x0]) / m);
        }

    return out;
}

// The pictures of one step laid on ref, and their mean: what DLSS 5 changed, and the game's own light.
struct Step
{
    std::vector<float> change, game;
    std::vector<unsigned short> n;
    int frames = 0;
    double shift = 0.0;
};

inline Step Gather(const std::vector<Frame>& frames, Size s, int step, const Frame& first)
{
    const size_t texels = (size_t) s.w * s.h;
    Step to;
    to.change.assign(texels, 0.0f), to.game.assign(texels, 0.0f), to.n.assign(texels, 0);

    for (const Frame& f : frames)
    {
        if (f.step != step || f.game.size() != texels || f.seen.size() != texels)
            continue;

        float by[2] {};

        if (&f != &first)
            Lay(f.game, first.game, s, by);

        to.shift = std::max(to.shift, (double) std::hypot(by[0], by[1]));

        for (int y = 0; y < s.h; ++y)
            for (int x = 0; x < s.w; ++x)
            {
                const float g = At(f.game, s, (float) x + by[0], (float) y + by[1]);
                const float o = At(f.seen, s, (float) x + by[0], (float) y + by[1]);

                if (std::isnan(g) || std::isnan(o))
                    continue;

                const size_t k = (size_t) y * s.w + x;
                to.change[k] += o - g, to.game[k] += g, ++to.n[k];
            }

        ++to.frames;
    }

    for (size_t k = 0; k < texels; ++k)
        if (to.n[k] * 2 >= to.frames && to.n[k] > 0)
            to.change[k] /= to.n[k], to.game[k] /= to.n[k];
        else
            to.change[k] = to.game[k] = NAN;

    return to;
}
} // namespace detail

// Of every step, the part of the picture that is visibly lighter or darker than at its best, against the rest of it, in percent; -1
// where it is not known.
// best: the steps with nothing saved. A step is compared with the one before it and the one after it, whichever there are: the
// scene, its light and what DLSS 5 makes of them go on by themselves, and the less time there is between two pictures the better.
inline std::vector<double> Differs(std::vector<Frame>& frames, Size s, int steps, const std::vector<int>& best, std::vector<Why>* why = nullptr)
{
    constexpr float kSeen = 0.15f; // a tenth lighter or darker
    std::vector<double> all((size_t) std::max(steps, 0), -1.0);
    std::vector<Why> reasons(all.size());
    const size_t texels = (size_t) s.w * s.h;
    auto firstOf = [&](int step) -> const Frame*
    {
        for (const Frame& f : frames)
            if (f.step == step && f.game.size() == texels && f.seen.size() == texels)
                return &f;

        return nullptr;
    };
    std::vector<int> refs;

    for (int b : best)
        if (b >= 0 && b < steps && firstOf(b) != nullptr)
            refs.push_back(b);

    std::sort(refs.begin(), refs.end());

    if (refs.empty())
        return all;

    // Black is where it says little: a tenth of the mean light.
    double mean = 0.0;

    for (float v : firstOf(refs.front())->game)
        mean += v;

    const float floor = (float) std::max(mean / (double) texels * 0.1, 1e-7);

    for (Frame& f : frames)
        for (auto* a : { &f.game, &f.seen })
            for (float& v : *a)
                v = std::log2(std::max(v, 0.0f) + floor);

    int ia = -1, ib = -1;
    detail::Step a, b;
    std::vector<float> own;

    for (int step = 0; step < steps; ++step)
    {
        if (firstOf(step) == nullptr)
            continue;

        if (std::find(refs.begin(), refs.end(), step) != refs.end())
        {
            all[(size_t) step] = 0.0;
            continue;
        }

        int before = refs.front(), after = refs.back();

        for (int r : refs)
            if (r < step)
                before = r;

        for (size_t i = refs.size(); i-- > 0;)
            if (refs[i] > step)
                after = refs[i];

        if (after < step)
            after = before;

        if (before > step)
            before = after;

        const Frame& first = *firstOf(before);

        if (before != ia || after != ib)
        {
            a = detail::Gather(frames, s, before, first);
            b = after != before ? detail::Gather(frames, s, after, first) : a;
            ia = before, ib = after;
            own.resize(texels);

            for (size_t k = 0; k < texels; ++k)
                own[k] = b.change[k] - a.change[k];

            own = detail::Soft(own, s);
        }

        const detail::Step t = detail::Gather(frames, s, step, first);
        const float at = after > before ? (float) (step - before) / (float) (after - before) : 0.0f;
        std::vector<float> d(texels), g(texels);

        for (size_t k = 0; k < texels; ++k)
        {
            d[k] = t.change[k] - (a.change[k] + (b.change[k] - a.change[k]) * at);
            g[k] = t.game[k] - (a.game[k] + (b.game[k] - a.game[k]) * at);
        }

        d = detail::Soft(d, s), g = detail::Soft(g, s);

        // All of it a little lighter or darker at once: DLSS 5 answers to the light of the whole scene, which comes and goes by
        // itself, and the eye takes no notice of a step that small. What is counted is what became different against the rest.
        // Silent Hill 2, a room with a lamp that breathes: the same settings gave 41 to 86% with it, and 36 to 43 without.
        float whole = 0.0f;
        {
            std::vector<float> all_;
            all_.reserve(texels / 2);

            for (size_t k = 0; k < texels; ++k)
                if (!std::isnan(d[k]) && !std::isnan(g[k]) && std::fabs(g[k]) < 0.25f)
                    all_.push_back(d[k]);

            if (all_.size() * 10 >= texels)
            {
                std::nth_element(all_.begin(), all_.begin() + all_.size() / 2, all_.end());
                whole = std::clamp(all_[all_.size() / 2], -0.6f, 0.6f);
            }

            for (float& v : d)
                v -= whole;
        }

        const std::vector<float> broad = detail::Broad(g, s, 16);
        Why& w = reasons[(size_t) step];
        w.shift = t.shift;
        w.whole = whole;

        // Not where something else stands now, or where DLSS 5 at its best did not agree with itself. The same light in the game is
        // asked for first; where a cloud, a mist or a lamp has changed it broadly, that is taken off; then a little more is let
        // through: what DLSS 5 changed is taken from the game's picture of the same moment, so that light is not in it.
        for (int way = 0; way < 3 && all[(size_t) step] < 0.0; ++way)
        {
            size_t seen = 0, n = 0, light = 0, other = 0, out = 0;

            for (size_t k = 0; k < texels; ++k)
            {
                if (std::isnan(d[k]) || std::isnan(g[k]) || std::isnan(own[k]))
                    ++out;
                else if (way == 0   ? std::fabs(g[k]) >= 0.1f
                         : way == 1 ? std::fabs(g[k] - broad[k]) >= 0.1f || std::fabs(broad[k]) >= 0.7f
                                    : std::fabs(g[k] - broad[k]) >= 0.25f || std::fabs(broad[k]) >= 1.0f)
                    ++light;
                else if (std::fabs(own[k]) >= kSeen)
                    ++other;
                else
                    ++n, seen += std::fabs(d[k]) > kSeen;
            }

            auto part = [&](size_t v) { return 100.0 * (double) v / (double) texels; };
            w.kept = part(n), w.light = part(light), w.own = part(other), w.out = part(out), w.way = way;

            if (n * 5 >= texels)
                all[(size_t) step] = 100.0 * (double) seen / (double) n;
        }
    }

    if (why != nullptr)
        *why = std::move(reasons);

    return all;
}

// The same, where every step was given the very same frames of the game, played again (DlssNr_Replay_Dx12.h): frame by frame, all of
// the picture, with nothing to be taken off for a scene that has moved on. False: the frames were not the same after all.
inline bool Same(const std::vector<Frame>& frames, Size s, int steps, int best, std::vector<double>& out, std::vector<Why>& why)
{
    constexpr float kSeen = 0.15f;
    const size_t texels = (size_t) s.w * s.h;
    std::vector<std::vector<const Frame*>> of((size_t) std::max(steps, 0));
    out.assign(of.size(), -1.0);
    why.assign(of.size(), {});

    for (const Frame& f : frames)
        if (f.step >= 0 && f.step < steps && f.game.size() == texels && f.seen.size() == texels)
            of[(size_t) f.step].push_back(&f);

    if (best < 0 || best >= steps || of[(size_t) best].empty() || texels == 0)
        return false;

    const auto& ref = of[(size_t) best];
    double mean = 0.0;

    for (float v : ref.front()->game)
        mean += v;

    const float floor = (float) std::max(mean / (double) texels * 0.1, 1e-7);
    auto stops = [floor](float v) { return std::log2(std::max(v, 0.0f) + floor); };

    for (int step = 0; step < steps; ++step)
    {
        const auto& mine = of[(size_t) step];

        if (mine.empty())
            continue;

        if (step == best)
        {
            out[(size_t) step] = 0.0;
            continue;
        }

        const size_t count = std::min(mine.size(), ref.size());
        double sum = 0.0, all = 0.0;
        size_t other = 0, asked = 0;
        std::vector<float> d(texels), sorted;

        for (size_t i = 0; i < count; ++i)
        {
            for (size_t k = 0; k < texels; ++k)
            {
                d[k] = stops(mine[i]->seen[k]) - stops(ref[i]->seen[k]);
                other += std::fabs(stops(mine[i]->game[k]) - stops(ref[i]->game[k])) > 0.03f;
            }

            asked += texels;
            d = detail::Soft(d, s);
            sorted = d;
            sorted.erase(std::remove_if(sorted.begin(), sorted.end(), [](float v) { return std::isnan(v); }), sorted.end());

            if (sorted.empty())
                continue;

            std::nth_element(sorted.begin(), sorted.begin() + sorted.size() / 2, sorted.end());
            // All of it a little lighter or darker at once is not seen as a fault, as above.
            const float whole = std::clamp(sorted[sorted.size() / 2], -0.6f, 0.6f);
            size_t seen = 0;

            for (float v : sorted)
                seen += std::fabs(v - whole) > kSeen;

            sum += 100.0 * (double) seen / (double) sorted.size();
            all += whole;
        }

        Why& w = why[(size_t) step];
        w.kept = 100.0, w.way = 3, w.whole = all / (double) count;
        w.light = 100.0 * (double) other / (double) std::max<size_t>(asked, 1);

        if (w.light > 1.0)
            return false;

        out[(size_t) step] = sum / (double) count;
    }

    return true;
}
} // namespace DlssNrLook
