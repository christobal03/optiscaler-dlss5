#pragma once

// What a setting would do to the game, before it is on: how many frames would be left, whether it goes into the video memory, and what right
// beside it would do. For a word of warning, and no more than that: who wants it all the same has it.
// Knows nothing of the GPU nor of the game.

#include "DlssNr_Choose.h"

namespace DlssNrTooHeavy
{
struct Set
{
    int passes = 1, first = 100, size = 100; // percent
    int pace = 1;
    bool operator==(const Set&) const = default;
};

struct Here
{
    DlssNrChoose::Cost cost; // of one pass
    double game = 0.0;       // ms a frame, the game alone
    double wanted = 30.0;    // frames a second it has to draw itself
    bool lighter = false;    // our corrections go by the size (DlssNr_Small_Dx12.h)
    double around = 1.0;     // what is carried between two passes, as it is measured here (DlssNrChoose::Room)
    double memory = -1.0;    // GB of video memory still to be had with what is on now; below 0: not known
    Set now;
};

struct Answer
{
    bool heavy = false;
    double model = 0.0; // ms a frame, DLSS 5 alone
    double fps = 0.0;   // drawn by the game itself
    double needs = 0.0; // GB more than now
    bool full = false;  // that is more than there is
    bool other = false; // there is one beside it that goes
    Set instead;
    double insteadFps = 0.0;
};

// GB for one pass: what it has learnt, and some ninety bytes for every pixel it works on.
inline double Memory(const Here& h, int size)
{
    const auto p = DlssNrSizes::Padded(DlssNrSizes::Of(h.cost.picture, (float) size * 0.01f));
    return (0.114e9 + 90.0 * p.w * p.h) / 1073741824.0;
}

inline double Memory(const Here& h, const Set& s)
{
    return h.cost.picture.w == 0 ? 0.0 : Memory(h, s.passes > 1 ? s.first : s.size) + (s.passes - 1) * Memory(h, s.size);
}

inline double Model(const Here& h, const Set& s)
{
    DlssNrChoose::Combo c { s.passes, s.first, s.size };
    DlssNrChoose::Room room;
    room.around = h.around;
    room.lighter = h.lighter;
    return room.At(c, h.cost, s.pace);
}

// The frames the game can draw: the graphics card does one after the other.
inline double Fps(const Here& h, const Set& s) { return 1000.0 / std::max(h.game + Model(h, s), 1.0); }

inline Answer Look(const Here& h, const Set& s)
{
    Answer a;

    if (h.cost.pixels <= 0.0 || h.game <= 0.0 || h.wanted <= 0.0)
        return a;

    a.model = Model(h, s);
    a.fps = Fps(h, s);
    a.needs = Memory(h, s) - Memory(h, h.now);
    a.full = h.memory >= 0.0 && a.needs > h.memory + 0.25;
    // It is reckoned: only what is plainly too much, and worse than what is on.
    a.heavy = (a.fps < h.wanted * 0.9 && a.fps < Fps(h, h.now) * 0.97) || a.full;

    if (!a.heavy)
        return a;

    // The same passes first, a smaller size; then a higher Speed; then fewer passes. What is kept of it is as much as goes.
    auto goes = [&](const Set& o) { return Fps(h, o) >= h.wanted && (h.memory < 0.0 || Memory(h, o) - Memory(h, h.now) <= h.memory); };
    auto offer = [&](const Set& o)
    {
        if (a.other || o == s || !goes(o))
            return;

        a.other = true, a.instead = o, a.insteadFps = Fps(h, o);
    };

    for (int passes = s.passes; passes >= 1; --passes)
        for (int pace : { s.pace, 2, 3, 4, 6, 8 })
        {
            if (pace < s.pace || (pace > 1 && pace < passes))
                continue;

            for (int size = s.size; size >= 70; size = (size - 1) / 5 * 5)
                offer({ passes, passes > 1 ? std::min(s.first, size) : size, size, pace });
        }

    for (int size = std::min(s.size / 5 * 5, 65); size >= 50; size -= 5)
        offer({ 1, size, size, std::max(s.pace, 8) });

    return a;
}
} // namespace DlssNrTooHeavy
