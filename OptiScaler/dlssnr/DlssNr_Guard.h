#pragma once

// What keeps a game smooth with DLSS 5 in it, beside its load: how many frames it has to draw, and whether its video memory is over.
// Both were met in A Plague Tale on an RTX 3070 (01/01). A third pass took the game 0.2 GB over what Windows gives it: its own work
// went from 15 to 45 ms a frame, and no Speed helped, for DLSS 5 took 8. And for half a minute it drew 26 frames of the 30 wanted with
// the graphics card at 94 to 97 %, which was not said to be too much.
// Pure logic, as DlssNr_Auto.h.

#include <algorithm>
#include <cmath>

namespace DlssNrAuto
{
// How many frames it is to draw. What was asked for, once the game has shown that it gets there -- frame generation that is not seen, or
// a limit below it, would make it too much for ever --, and else what it holds by itself.
class Target
{
  public:
    static constexpr double kKept = 300.0; // seconds what it held is believed

    // wanted: frames a second the game draws, 0: nothing was asked for. held: ms a frame it is held at just now (DlssNrCosts::Budget), 0: nothing
    // holds it.
    void Sample(double seconds, double fps, double wanted, double held)
    {
        _since += seconds;

        if (wanted != _wanted)
            _wanted = wanted, _there = 0.0, _seen = false;

        if (wanted > 0.0 && fps >= wanted * 0.975)
        {
            if ((_there += seconds) >= 3.0)
                _seen = true, _since = 0.0;
        }
        else
            _there = 0.0;

        // Slower by a whole step of the screen is not where it is to stay: 20 and 15 of a screen of 60 are as even as 30.
        if (held > 0.0 && (_held <= 0.0 || held <= _held * 1.02 || _since > kKept))
        {
            if ((_steady += seconds) >= 3.0)
                _held = held, _since = 0.0;
        }
        else
            _steady = 0.0;

        if (_since > kKept)
            _seen = false;
    }

    // ms a frame may take; 0: not known.
    double Budget() const { return _wanted > 0.0 && _seen ? 1000.0 / _wanted : _held; }

    // Fewer than that, plainly.
    bool Behind(double fps) const { return Budget() > 0.0 && fps > 0.0 && fps < 1000.0 / Budget() * 0.955; }

  private:
    double _wanted = -1.0, _held = 0.0, _there = 0.0, _steady = 0.0, _since = 0.0;
    bool _seen = false;
};

// The video memory is over, and the game pays for it with its own frames.
class Choke
{
  public:
    static constexpr double kAfter = 2.0;  // seconds of it
    static constexpr double kUnknown = 5.0; // and so many where it was over from the start, and nothing is known of the game without that
    static constexpr double kSettle = 6.0; // after something was given back: Windows brings the rest in again

    // taken, given: GB of this game; 0: not known. game: ms a frame, without DLSS 5. spent: Speed and the size have
    // nothing more to give. True: something is to be given back, now.
    bool Sample(double seconds, double taken, double given, double left, double game, bool behind, bool spent = false)
    {
        const bool over = given > 0.0 ? taken > given - 0.02 : left >= 0.0 && left < 0.1;
        _over = over ? 0.0 : _over + seconds;
        const double usual = Usual();
        // It goes to and fro about what it is given while it is short.
        const bool near_ = _over < 10.0;
        _slow = game > 0.0 && (usual > 0.0 ? game > usual * 1.45 + 3.0 : over && behind);

        if (!(near_ && _slow) && game > 0.0 && !behind)
        {
            _ms[_at] = game;
            _at = (_at + 1) % kMost;
            _n = std::min(_n + 1, kMost);
        }

        _settle = std::max(_settle - seconds, 0.0);

        // Half as long again is the memory. A fifth longer may be the scene, and where there is nothing else left to make lighter it goes
        // the same way, a little later: 24 ms instead of 15 went on for a quarter of a minute (A Plague Tale, 01/01).
        const bool held = near_ && behind && spent && usual > 0.0 && game > usual * 1.15 + 1.0 && _settle <= 0.0;
        _spentFor = held ? _spentFor + seconds : 0.0;

        if (_spentFor >= kUnknown)
        {
            _for = _spentFor = 0.0, _settle = kSettle;
            return true;
        }

        if (!near_ || !_slow || !behind || _settle > 0.0)
        {
            _for = 0.0;
            return false;
        }

        if ((_for += seconds) < (usual > 0.0 ? kAfter : kUnknown))
            return false;

        _for = _spentFor = 0.0, _settle = kSettle;
        return true;
    }

    // What is read of the game just now is not what it takes.
    bool Now() const { return _over < 10.0 && _slow; }

    // Most of the last minute and a half; 0: not known yet.
    double Usual() const
    {
        if (_n < 5)
            return 0.0;

        double sorted[kMost];
        std::copy(_ms, _ms + _n, sorted);
        std::nth_element(sorted, sorted + _n / 2, sorted + _n);
        return sorted[_n / 2];
    }

  private:
    static constexpr int kMost = 90;
    double _ms[kMost] = {};
    int _n = 0, _at = 0;
    double _over = 1e9, _for = 0.0, _settle = 0.0, _spentFor = 0.0;
    bool _slow = false;
};

// What DLSS 5 gives back, one after the other, and takes again where nobody sees it.
struct Shed
{
    int passes = 0;     // so many fewer than are set
    bool small_ = false; // made for the smallest size it goes down to, and no larger for now
    int times = 0;      // it was all put back and was too much again: then it stays as it is

    bool Any() const { return passes > 0 || small_; }

    // wanted: passes that are set. canShrink: a smaller size is there. False: there is nothing left to give.
    bool Next(int wanted, bool canShrink)
    {
        // A third pass is the least that is seen, and goes without anything being loaded. The second one is what shows most, so it goes last.
        if (wanted - passes > 2)
            return ++passes, true;

        if (!small_ && canShrink)
            return small_ = true;

        if (wanted - passes > 1)
            return ++passes, true;

        return false;
    }

    // Behind a loading. left: GB still to be had; needs: what all of it takes again.
    bool Back(double left, double needs)
    {
        if (!Any() || times >= 2 || left < needs + 0.25)
            return false;

        passes = 0, small_ = false, ++times;
        return true;
    }
};
} // namespace DlssNrAuto
