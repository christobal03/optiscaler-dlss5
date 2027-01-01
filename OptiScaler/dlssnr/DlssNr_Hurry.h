#pragma once

// The game has just become too heavy: what is looked at once a second sees it after two and a half, goes one step, waits three more and
// goes another. A Plague Tale, 01/01: four seconds to Speed x6, six more to x8. Here every frame is looked at, and a few that come late
// are enough, for the two things that cost nothing to do: another Speed is there on the next frame, the smaller size within a second.
// Not a stall of the game's own -- it is one long frame, or two --, nor long and short ones in turn (DlssNr_Even.h).
// Pure logic, as DlssNr_Auto.h. Held against 33 reports of a minute and more from five games: it speaks up within a second and mostly within
// three tenths of one in those that were too heavy, and never in the eleven that were smooth, stalls and all.

#include "DlssNr_Auto.h"

#include <algorithm>

namespace DlssNrAuto
{
class Hurry
{
  public:
    static constexpr double kRest = 1.2; // seconds before it speaks up again: what was done has to show first
    static constexpr int kLast = 16;     // frames that are looked at

    // One frame. ms: what it took; budget: what it may take, 0: not known; load: percent, as last read. True: something has to go, now.
    bool Frame(double ms, double budget, double load)
    {
        _rest = std::max(_rest - ms * 0.001, 0.0);

        // A loading, or nothing to hold it against.
        if (budget <= 0.0 || ms <= 0.0 || ms > 250.0)
        {
            _n = 0;
            return false;
        }

        // However long one of them is, it counts for half a frame.
        _ms[_at] = std::min(ms, budget * 1.5);
        _at = (_at + 1) % kLast;
        _n = std::min(_n + 1, kLast);
        double lost = 0.0, sum = 0.0;
        int late = 0;

        for (int i = 0; i < _n; ++i)
        {
            const double m = _ms[(_at + kLast - 1 - i) % kLast];
            lost += m - budget, sum += i < 6 ? m : 0.0, late += m > budget * 1.06;
        }

        _mean = sum / std::min(_n, 6);

        if (lost <= budget * 1.1 || late < 3 || _rest > 0.0 || load < 80.0)
            return false;

        _n = 0, _rest = kRest;
        return true;
    }

    // ms a frame, of the last few.
    double Mean() const { return _mean; }

  private:
    double _ms[kLast] {}, _rest = 0.0, _mean = 0.0;
    int _at = 0, _n = 0;
};

// The Speed that is enough, straight away. game, carried: ms on every frame; passes: ms of all of them together.
inline int EnoughPace(int pace, double budget, double game, double carried, double passes)
{
    int next = pace;

    while (next < Controller::kMost && game + carried + passes / next > budget * 0.93)
        next = Controller::Next(next);

    return next;
}
} // namespace DlssNrAuto
