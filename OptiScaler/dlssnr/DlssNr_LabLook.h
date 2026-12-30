#pragma once

// DLSS 5 Lab: what a smaller model does to the picture, in numbers. Every size was given the very same frames, so the pictures are laid
// on one another as they are. Knows nothing of the GPU nor of the game.
//
// Another picture is not a worse one: these say how far from the one of the whole size it is. What is looked at is what DLSS 5 adds to
// the game's own picture: with the game's detail in it every size would look the same.

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace DlssNrLab
{
struct Step
{
    int size = 100;     // percent of the picture's width and height, of the last pass; 0: without DLSS 5
    int first = 100;    // of the first one
    bool again = false; // everything whole, measured once more at the end
    int passes = 0;     // 0: as many as the whole measure has
};

struct Row : Step
{
    double ms = -1.0;      // on the GPU, a frame
    double memory = 0.0;   // of the video memory in use then, GB
    double light = -1.0;   // percent of the picture at least a tenth lighter or darker
    double tint = -1.0;    // percent of it whose colour is at least a twentieth away
    double fine = -1.0;    // of what DLSS 5 draws at the whole size, how much is still there, percent: the finest, a pixel or two
    double detail = -1.0;  // the same of what is some pixels wide
    double flicker = -1.0; // how much what DLSS 5 adds changes from one frame to the next, percent
};

struct Run
{
    std::string when, model, folder;
    int passes = 1, width = 0, height = 0;
    bool out = false; // not to be counted in an average
    std::vector<Row> rows;
};

inline bool Whole(const Step& s) { return s.size == 100 && s.first == 100 && !s.again && s.passes == 0; }

// which: 0 every pass gets smaller, 1 the last one, 2 the first one. other: where the other one stays. The whole size comes first and
// once more at the end.
inline std::vector<Step> Steps(int passes, int which, int other)
{
    std::vector<Step> steps { { 0, 100, false }, { 100, 100, false } };

    if (passes < 2)
        which = 0;

    for (int n = 100; n >= 50; n -= 5)
    {
        Step s;

        if (which == 2)
        {
            if (n > other)
                continue;

            s.size = other, s.first = n;
        }
        else
        {
            s.size = n;
            s.first = which == 1 ? std::min(other, n) : n; // more than the last one is given is not to be had
        }

        if (!Whole(s))
            steps.push_back(s);
    }

    steps.push_back({ 100, 100, true });
    return steps;
}

constexpr int kBlock = 8;

struct Frame
{
    int w = 0, h = 0, bw = 0, bh = 0;
    std::vector<float> light;             // log2, every pixel
    std::vector<float> blocks, red, blue; // of blocks of eight: light, and red and blue against green, log2
};

// rows: called with y and room for w * 3 floats. floor: what is darker is not seen.
template <typename Rows> inline Frame Read(int w, int h, float floor, Rows&& rows)
{
    Frame f;
    f.w = w, f.h = h, f.bw = w / kBlock, f.bh = h / kBlock;
    f.light.resize((size_t) w * h);
    std::vector<double> sum((size_t) f.bw * f.bh * 3, 0.0);
    std::vector<float> row((size_t) w * 3);

    for (int y = 0; y < h; ++y)
    {
        rows(y, row.data());

        for (int x = 0; x < w; ++x)
        {
            const float* c = row.data() + (size_t) x * 3;
            f.light[(size_t) y * w + x] = std::log2(0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2] + floor);

            if (const int bx = x / kBlock, by = y / kBlock; bx < f.bw && by < f.bh)
                for (int k = 0; k < 3; ++k)
                    sum[((size_t) by * f.bw + bx) * 3 + k] += c[k];
        }
    }

    const size_t n = (size_t) f.bw * f.bh;
    f.blocks.resize(n), f.red.resize(n), f.blue.resize(n);
    constexpr double part = 1.0 / (kBlock * kBlock);

    for (size_t i = 0; i < n; ++i)
    {
        const double r = sum[i * 3] * part, g = sum[i * 3 + 1] * part, b = sum[i * 3 + 2] * part;
        f.blocks[i] = (float) std::log2(0.2126 * r + 0.7152 * g + 0.0722 * b + floor);
        f.red[i] = (float) std::log2((r + floor) / (g + floor));
        f.blue[i] = (float) std::log2((b + floor) / (g + floor));
    }

    return f;
}

// The darkest that is still seen: a fiftieth of what the picture is on average.
inline float Floor(const std::vector<float>& lights)
{
    double sum = 0.0;

    for (float l : lights)
        sum += std::log2(std::max(l, 1e-8f));

    return std::max((float) std::exp2(sum / (double) std::max<size_t>(lights.size(), 1)) * 0.02f, 1e-7f);
}

// The look of a picture: how light it is and of what colour, in cells of thirty-two pixels. Nothing of its detail.
struct Tone
{
    int w = 0, h = 0;
    float floor = 0.0f;
    std::vector<float> v; // light, red and blue against green, log2
    std::vector<float> points; // the same of every sixteenth pixel, its detail included; only where it is asked for
};

// rows: called with y and room for w * 3 floats. floor: of the one it is compared with; 0: its own.
template <typename Rows> inline Tone ToneOf(int w, int h, float floor, Rows&& rows, bool points = false)
{
    constexpr int kCell = 32, kEvery = 4;
    Tone t;
    t.w = w / kCell, t.h = h / kCell;
    std::vector<double> sum((size_t) t.w * t.h * 3, 0.0);
    std::vector<float> row((size_t) w * 3);

    for (int y = 0; y < t.h * kCell; y += kEvery)
    {
        rows(y, row.data());

        if (points)
            for (int x = 0; x < t.w * kCell; x += kEvery)
                for (int k = 0; k < 3; ++k)
                    if (const float c = row[(size_t) x * 3 + k]; c > 0.0f && c < 1e6f)
                        t.points.push_back(c);
                    else
                        t.points.push_back(0.0f);

        for (int x = 0; x < t.w * kCell; x += kEvery)
            for (int k = 0; k < 3; ++k)
                if (const float c = row[(size_t) x * 3 + k]; c > 0.0f && c < 1e6f)
                    sum[((size_t) (y / kCell) * t.w + x / kCell) * 3 + k] += c;
    }

    constexpr double part = (double) (kEvery * kEvery) / (kCell * kCell);
    std::vector<float> lights;

    for (size_t i = 0; i < sum.size(); i += 3)
        lights.push_back((float) ((0.2126 * sum[i] + 0.7152 * sum[i + 1] + 0.0722 * sum[i + 2]) * part));

    t.floor = floor > 0.0f ? floor : Floor(lights);
    t.v.resize(sum.size());

    for (size_t i = 0; i < sum.size(); i += 3)
    {
        const double r = sum[i] * part + t.floor, g = sum[i + 1] * part + t.floor, b = sum[i + 2] * part + t.floor;
        t.v[i] = (float) std::log2(0.2126 * r + 0.7152 * g + 0.0722 * b);
        t.v[i + 1] = (float) std::log2(r / g), t.v[i + 2] = (float) std::log2(b / g);
    }

    for (size_t i = 0; i < t.points.size(); i += 3)
    {
        const float r = t.points[i] + t.floor, g = t.points[i + 1] + t.floor, b = t.points[i + 2] + t.floor;
        t.points[i] = std::log2(0.2126f * r + 0.7152f * g + 0.0722f * b);
        t.points[i + 1] = std::log2(r / g), t.points[i + 2] = std::log2(b / g);
    }

    return t;
}

// On how much of the picture there is anything to see between two of them, detail included, percent; -1 not known.
inline double Differs(const Tone& a, const Tone& b)
{
    if (a.points.empty() || a.points.size() != b.points.size() || a.floor != b.floor)
        return -1.0;

    size_t seen = 0;

    for (size_t i = 0; i < a.points.size(); i += 3)
        if (std::fabs(a.points[i] - b.points[i]) + std::fabs(a.points[i + 1] - b.points[i + 1]) + std::fabs(a.points[i + 2] - b.points[i + 2]) > 0.1f)
            ++seen;

    return 100.0 * (double) seen / (double) (a.points.size() / 3);
}

// On how much of the picture they are visibly not of the same light or colour, percent; -1 not known. Measured: another size of the
// passes 3 to 28, another number of them 43 to 81.
inline double Unlike(const Tone& a, const Tone& b)
{
    if (a.v.empty() || a.v.size() != b.v.size() || a.floor != b.floor)
        return -1.0;

    size_t seen = 0;

    for (size_t i = 0; i < a.v.size(); i += 3)
        if (std::fabs(a.v[i] - b.v[i]) + std::fabs(a.v[i + 1] - b.v[i + 1]) + std::fabs(a.v[i + 2] - b.v[i + 2]) > 0.25f)
            ++seen;

    return 100.0 * (double) seen / (double) (a.v.size() / 3);
}

constexpr double kSameLook = 15.0, kCloseLook = 35.0;

inline std::vector<float> Blur(const std::vector<float>& from, int w, int h, float sigma)
{
    const int r = (int) std::ceil(sigma * 2.5f);
    std::vector<float> k((size_t) r * 2 + 1), across(from.size()), out(from.size(), 0.0f);
    float all = 0.0f;

    for (int i = -r; i <= r; ++i)
        all += k[(size_t) (i + r)] = std::exp(-0.5f * (float) (i * i) / (sigma * sigma));

    for (float& v : k)
        v /= all;

    for (int y = 0; y < h; ++y)
    {
        const float* row = from.data() + (size_t) y * w;

        for (int x = 0; x < w; ++x)
        {
            float v = 0.0f;

            for (int i = -r; i <= r; ++i)
                v += k[(size_t) (i + r)] * row[std::clamp(x + i, 0, w - 1)];

            across[(size_t) y * w + x] = v;
        }
    }

    for (int y = 0; y < h; ++y)
        for (int i = -r; i <= r; ++i)
        {
            const float* row = across.data() + (size_t) std::clamp(y + i, 0, h - 1) * w;
            float* to = out.data() + (size_t) y * w;
            const float part = k[(size_t) (i + r)];

            for (int x = 0; x < w; ++x)
                to[x] += part * row[x];
        }

    return out;
}

// What DLSS 5 adds, the finest of it and what is some pixels wide.
struct Added
{
    std::vector<float> fine, detail;
};

inline Added AddedTo(const Frame& game, const Frame& x)
{
    Added a;

    if (game.light.size() != x.light.size() || x.light.empty())
        return a;

    std::vector<float> all(x.light.size());

    for (size_t i = 0; i < all.size(); ++i)
        all[i] = x.light[i] - game.light[i];

    const auto one = Blur(all, x.w, x.h, 1.0f);
    const auto wide = Blur(all, x.w, x.h, 3.0f);
    a.fine.resize(all.size()), a.detail.resize(all.size());

    for (size_t i = 0; i < all.size(); ++i)
        a.fine[i] = all[i] - one[i], a.detail[i] = one[i] - wide[i];

    return a;
}

// How much of a is in b, percent: weaker, or in another place, is less.
inline double Kept(const std::vector<float>& a, const std::vector<float>& b)
{
    if (a.empty() || a.size() != b.size())
        return -1.0;

    double aa = 0.0, bb = 0.0, ab = 0.0;

    for (size_t i = 0; i < a.size(); ++i)
        aa += (double) a[i] * a[i], bb += (double) b[i] * b[i], ab += (double) a[i] * b[i];

    if (aa <= 0.0 || bb <= 0.0)
        return -1.0;

    return 100.0 * std::clamp(std::min(ab / aa, ab / std::sqrt(aa * bb)), 0.0, 1.0);
}

inline void Compare(const Frame& whole, const Added& wholeAdded, const Frame& x, const Added& added, Row& r)
{
    if (whole.w != x.w || whole.h != x.h || whole.blocks.empty())
        return;

    size_t light = 0, tint = 0;

    for (size_t i = 0; i < x.blocks.size(); ++i)
    {
        light += std::fabs(x.blocks[i] - whole.blocks[i]) > 0.1375f;
        tint += std::max(std::fabs(x.red[i] - whole.red[i]), std::fabs(x.blue[i] - whole.blue[i])) > 0.07f;
    }

    r.light = 100.0 * (double) light / (double) x.blocks.size();
    r.tint = 100.0 * (double) tint / (double) x.blocks.size();
    r.fine = Kept(wholeAdded.fine, added.fine);
    r.detail = Kept(wholeAdded.detail, added.detail);
}

// game: the frames as the game drew them. What moves in them is not DLSS 5's doing.
inline double Flicker(const std::vector<std::vector<float>>& game, const std::vector<std::vector<float>>& seen)
{
    double sum = 0.0;
    size_t n = 0;

    for (size_t t = 1; t < seen.size() && t < game.size(); ++t)
    {
        if (seen[t].size() != game[t].size() || seen[t - 1].size() != seen[t].size() || game[t - 1].size() != game[t].size())
            continue;

        for (size_t i = 0; i < seen[t].size(); ++i, ++n)
            sum += std::fabs((seen[t][i] - game[t][i]) - (seen[t - 1][i] - game[t - 1][i]));
    }

    return n > 0 ? 100.0 * (std::exp2(sum / (double) n) - 1.0) : -1.0;
}

// The lightest row that still has so much of the detail, every heavier one included. -1: none but the whole one.
inline int Lightest(const Run& run, double detail)
{
    int at = -1;

    for (size_t i = 0; i < run.rows.size(); ++i)
    {
        const Row& r = run.rows[i];

        if (r.again || r.size <= 0 || Whole(r))
            continue;

        if (r.detail < detail)
            break;

        at = (int) i;
    }

    return at;
}

// The same thing measured: they can be put together.
inline bool Alike(const Run& a, const Run& b)
{
    if (a.model != b.model || a.passes != b.passes || a.width != b.width || a.height != b.height || a.rows.size() != b.rows.size())
        return false;

    for (size_t i = 0; i < a.rows.size(); ++i)
        if (a.rows[i].size != b.rows[i].size || a.rows[i].first != b.rows[i].first || a.rows[i].again != b.rows[i].again)
            return false;

    return true;
}

// The mean of them, and the least and the most of each number. What one of them does not have is left out.
struct Together
{
    Run mean, least, most;
    int runs = 0;
};

inline Together Average(const std::vector<const Run*>& runs)
{
    Together t;

    if (runs.empty())
        return t;

    t.runs = (int) runs.size();
    t.mean = t.least = t.most = *runs[0];
    static constexpr double Row::*kNumbers[] = { &Row::ms, &Row::memory, &Row::light, &Row::tint, &Row::fine, &Row::detail, &Row::flicker };

    for (size_t i = 0; i < t.mean.rows.size(); ++i)
        for (auto number : kNumbers)
        {
            double sum = 0.0, low = -1.0, high = -1.0;
            int n = 0;

            for (const Run* run : runs)
                if (const double v = i < run->rows.size() ? run->rows[i].*number : -1.0; v >= 0.0)
                {
                    sum += v;
                    low = n == 0 ? v : std::min(low, v);
                    high = n == 0 ? v : std::max(high, v);
                    ++n;
                }

            t.mean.rows[i].*number = n > 0 ? sum / n : -1.0;
            t.least.rows[i].*number = low, t.most.rows[i].*number = high;
        }

    return t;
}
} // namespace DlssNrLab
