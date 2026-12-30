#pragma once

// Whether what was asked for can run at all, however high Speed goes, and what would. Knows nothing of the GPU nor of the game.

#include <algorithm>
#include <cmath>

namespace DlssNrFits
{
struct Asked
{
    double game = 0.0;  // ms a frame on the GPU, the game alone
    double run = 0.0;   // ms, all the passes once
    int passes = 1;
    int size = 100;     // percent
    double frame = 0.0; // ms a frame may take
};

struct Answer
{
    bool fits = true;
    double best = 0.0; // ms a frame, at its best
    int size = 0;      // the largest that would fit, percent; 0: none worth it, the game has to become lighter
};

inline constexpr int kMostSpeed = 8;

// On average at the highest Speed, and on a frame with half a pass on it: a pass is not cut finer.
inline double AtBest(const Asked& a, double run) { return a.game + std::max(run / kMostSpeed, run / std::max(a.passes, 1) * 0.5); }

inline Answer Look(const Asked& a)
{
    Answer r;

    if (a.frame <= 0.0 || a.run <= 0.0 || a.game < 0.0)
        return r;

    r.best = AtBest(a, a.run);
    // It is reckoned, and not measured: only what is plainly too much.
    r.fits = r.best <= a.frame * 1.08;

    if (!r.fits && a.frame > a.game)
    {
        const double part = (a.frame - a.game) / (r.best - a.game);
        const int size = (int) (a.size * std::sqrt(part) / 5.0) * 5;
        r.size = size >= 50 ? size : 0;
    }

    return r;
}
} // namespace DlssNrFits
