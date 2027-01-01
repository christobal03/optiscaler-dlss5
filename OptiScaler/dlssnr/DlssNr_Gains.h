#pragma once

// What each setting spares, or takes, beside what it would be without it: ms of the graphics card a frame, on average. Worked out from what the
// passes and our effects take just now and from what a pass costs at every size (DlssNr_Sizes.h); where it was measured the menu says that
// instead. Pure logic.

#include "DlssNr_Sizes.h"

namespace DlssNrGains
{
struct Now
{
    double passes = 0.0;  // ms of all the passes of one round together
    double carried = 0.0; // and on every frame beside them
    double ours = 0.0;    // our effects, on average
    int count = 1, pace = 1;
    DlssNrSizes::Size full, work, model, first; // the picture; what is worked at; that packed by Periphery; the first pass of several, as model where it is none
    float small_ = 1.0f;  // our corrections, as a part of the picture
    float could = 1.0f;   // and what they would be where it is switched off
};

// Spared: above 0. Taken: below. 0: nothing to say.
struct Gains
{
    bool valid = false;
    double speed = 0.0;     // against every frame
    double size = 0.0;      // against the whole picture
    double passes = 0.0;    // against one
    double first = 0.0;     // against a whole first one
    double firstCould = 0.0; // where it is whole: at half
    double lighter = 0.0;
    double lighterCould = 0.0;
    double periphery = 0.0;
};

// What our effects take on the whole picture against what they take on a part of it. Measured at seven tenths (A Plague Tale on an RTX 3070,
// 01/01): 9.5 ms and 6.8, for half of the points. Not all of them go by the points.
inline double Heavier(double part) { return 1.0 / (1.0 - 0.56 * (1.0 - part * part)); }

inline Gains Work(const Now& n)
{
    Gains g;

    if (n.passes <= 0.0 || n.work.w == 0 || n.model.w == 0 || n.full.w == 0 || n.pace < 1)
        return g;

    g.valid = true;
    const double each = n.passes / n.pace, whole = DlssNrSizes::Cost(n.model), first = n.count > 1 && n.first.w != 0 ? DlssNrSizes::Cost(n.first) : whole;
    const double round = first + (n.count - 1) * whole;
    // With DLSS 5 on every frame nothing would have to be carried.
    g.speed = n.pace > 1 ? std::max(n.passes - each - n.carried * 0.5, 0.0) : 0.0;
    g.size = n.work.w < n.full.w ? each * (DlssNrSizes::Cost(n.full) / DlssNrSizes::Cost(n.work) - 1.0) : 0.0;
    g.passes = n.count > 1 ? -each * (n.count - 1) * whole / round : 0.0;
    g.first = first < whole ? each * (whole - first) / round : 0.0;

    if (n.count > 1 && first >= whole)
        g.firstCould = each * (whole - DlssNrSizes::Cost(DlssNrSizes::Of(n.model, 0.5f))) / round;

    g.periphery = n.model.w < n.work.w || n.model.h < n.work.h ? each * (DlssNrSizes::Cost(n.work) / whole - 1.0) : 0.0;
    g.lighter = n.small_ < 1.0f ? n.ours * (Heavier(n.small_) - 1.0) : 0.0;
    g.lighterCould = n.small_ >= 1.0f && n.could < 1.0f ? n.ours * (1.0 - 1.0 / Heavier(n.could)) : 0.0;
    return g;
}
} // namespace DlssNrGains
