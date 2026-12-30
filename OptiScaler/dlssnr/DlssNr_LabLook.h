#pragma once

// DLSS 5 Lab: what a smaller model does to the picture, in numbers. Every size was given the very same frames, so the pictures are laid
// on one another as they are. Knows nothing of the GPU nor of the game.
//
// Another picture is not a worse one: these say how far from the one of the whole size it is, and the same is asked of the whole size
// measured a second time. What is no more than that says nothing.

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace DlssNrLab
{
struct Row
{
    int size = 100;      // percent of the picture's width and height; 0: without DLSS 5
    bool again = false;  // the whole size, measured once more at the end
    double ms = -1.0;    // on the GPU, a frame
    double memory = 0.0; // of the video memory in use then, GB
    double light = -1.0; // percent of the picture at least a tenth lighter or darker
    double tint = -1.0;  // percent of it whose colour is at least a twentieth away
    double detail = -1.0; // fine detail, percent of what the whole size has
    double same = -1.0;   // how much of it is the same detail, percent
    double flicker = -1.0; // how much what DLSS 5 adds changes from one frame to the next, percent
};

struct Run
{
    std::string when, model, folder;
    int passes = 1, width = 0, height = 0;
    std::vector<Row> rows;
};

constexpr int kBlock = 8;

struct Frame
{
    int w = 0, h = 0, bw = 0, bh = 0;
    std::vector<float> light;           // log2, every pixel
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

inline void Compare(const Frame& whole, const Frame& x, Row& r)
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
    double a = 0.0, b = 0.0, ab = 0.0;

    for (int py = 1; py + 1 < x.h; ++py)
        for (int px = 1; px + 1 < x.w; ++px)
        {
            const size_t i = (size_t) py * x.w + px;
            auto fine = [i, w = (size_t) x.w](const std::vector<float>& l) { return l[i] - 0.25f * (l[i - 1] + l[i + 1] + l[i - w] + l[i + w]); };
            const double p = fine(whole.light), q = fine(x.light);
            a += p * p, b += q * q, ab += p * q;
        }

    if (a > 0.0 && b > 0.0)
        r.detail = 100.0 * std::sqrt(b / a), r.same = 100.0 * std::max(ab / std::sqrt(a * b), 0.0);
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

// The smallest size that is no further from the whole one than that is from itself, all the ones above it included. 100: none is.
inline int Lowest(const Run& run)
{
    const Row* again = nullptr;

    for (const Row& r : run.rows)
        if (r.again && r.light >= 0.0)
            again = &r;

    if (again == nullptr)
        return 0;

    int lowest = 100;

    for (const Row& r : run.rows)
    {
        if (r.again || r.size <= 0 || r.size >= 100)
            continue;

        if (r.light < 0.0 || r.light > again->light + 3.0 || r.tint > again->tint + 3.0 || r.same < again->same - 6.0 ||
            std::fabs(r.detail - 100.0) > std::fabs(again->detail - 100.0) + 4.0)
            break;

        lowest = r.size;
    }

    return lowest;
}
} // namespace DlssNrLab
