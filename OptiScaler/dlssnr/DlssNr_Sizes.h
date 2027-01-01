#pragma once

// What the model makes of the size it is given. It works on a picture of its own, filled up to a size it can cut in windows, and what
// is filled up costs as much as the rest: a few pixels less, or more, can spare a tenth of a pass, or nothing.
//
// Read from nvngx_dlssnr.dll 310.9.16 itself, run against a graphics card that only counts what it is asked: every size from 320x200 to
// 3840x2160, eight by eight, 108,486 of them, and not one is otherwise. The times are those of an RTX 3070, step by step; with them two
// Labs of eleven sizes each come out within a fifth of a millisecond.

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace DlssNrSizes
{
struct Size
{
    unsigned int w = 0, h = 0;
    bool operator==(const Size&) const = default;
};

// The picture it works on.
inline Size Padded(Size given)
{
    // In eighths. A side with an odd number of them goes by 128 pixels, an even one by 64.
    const unsigned int x = (given.w + 7) / 8, y = (given.h + 7) / 8;
    const unsigned int stepX = 1 + x % 2, stepY = 1 + y % 2;
    auto up = [](unsigned int v, unsigned int step) { return std::max((v + 8 * step - 1) / (8 * step) * step, 5u); };
    unsigned int a = up(x, stepX);
    const unsigned int b = up(y, stepY);

    // Both of them whole fours of their steps: one more across.
    if (a % (4 * stepX) == 0 && b % (4 * stepY) == 0)
        a += stepX;

    return { a * 64, b * 64 };
}

// Milliseconds of one pass on an RTX 3070. Another card: the same shape, another scale.
inline double Cost(Size given)
{
    const Size p = Padded(given);
    auto windows = [&](unsigned int side) { return (double) ((p.w + side - 1) / side) * ((p.h + side - 1) / side); };
    // On the way down and up again: windows of 8 at a half, a quarter... of the picture; then all of it at once, in patches of 64.
    const double tokens = std::ceil(16.0 * windows(256) / 32.0) * 32.0;
    return 1.0 + 0.89 * (2.195 * (p.w / 1664.0) * (p.h / 896.0) + 0.61 * windows(32) / (52.0 * 28.0) + 0.575 * windows(64) / (26.0 * 14.0) +
                         0.64 * windows(128) / (13.0 * 7.0) + 0.615 * windows(256) / (7.0 * 4.0) + 2.33 * tokens / 448.0);
}

// The size that costs the least right beside the one that is wanted: a hundredth and a half smaller at most, three larger. The one
// that is wanted where nothing is to be had.
inline Size Fit(Size wanted, Size most)
{
    const double asked = Cost(wanted);
    double least = asked * 0.99;
    Size best = wanted;
    auto far_ = [&](Size s) { return std::abs((double) s.w * s.h - (double) wanted.w * wanted.h); };

    for (unsigned int h = ((unsigned int) std::ceil(wanted.h * 0.985) + 15) / 16 * 16; h <= wanted.h * 1.03 && h <= most.h; h += 16)
        for (unsigned int w = ((unsigned int) std::ceil(wanted.w * 0.985) + 15) / 16 * 16; w <= wanted.w * 1.03 && w <= most.w; w += 16)
        {
            // Its shape stays.
            if (w == 0 || h == 0 || std::abs((double) w * wanted.h / ((double) h * wanted.w) - 1.0) > 0.01)
                continue;

            const double ms = Cost({ w, h });

            if (ms < least - 0.02 || (ms < least + 0.02 && best != wanted && far_({ w, h }) < far_(best)))
                least = std::min(least, ms), best = { w, h };
        }

    return best;
}

// Of a picture, that part of each side.
inline Size Of(Size picture, float scale)
{
    const Size plain { (unsigned int) (picture.w * scale + 0.5f), (unsigned int) (picture.h * scale + 0.5f) };
    return scale < 1.0f && plain.w >= 64 && plain.h >= 64 ? Fit(plain, picture) : plain;
}

// A model made for the one works at the other as it is: it is given a smaller picture, and nothing of it is made again.
inline bool Holds(Size made, Size asked)
{
    const Size a = Padded(made), b = Padded(asked);
    return asked.w != 0 && asked.h != 0 && asked.w <= made.w && asked.h <= made.h && b.w <= a.w && b.h <= a.h;
}
} // namespace DlssNrSizes
