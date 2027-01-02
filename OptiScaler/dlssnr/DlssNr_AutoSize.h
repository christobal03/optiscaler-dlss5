#pragma once

// The size of DLSS 5 by itself: from the one that is set down to seven tenths of it, for as long as the graphics card has too much to do.
// A higher Speed makes the load less, and the longest frames stay as long; a smaller size makes both less, and nothing is carried from
// one frame to the next for it. So it comes before Speed, and goes back up after it.
//
// Pure logic, as DlssNr_Auto.h.

#include <algorithm>
#include <cmath>

namespace DlssNrAuto
{
class SizeController
{
  public:
    // Of the size that is set. Not every step between them: at each change DLSS 5 sees the light a little otherwise, and between these three
    // the least (Kingdom Come, 30/12: 3 and 10 % away from the whole; 17 at 80 %, and 26 under 60).
    static constexpr int kLevels = 3;
    static constexpr float kPart[kLevels] = { 1.0f, 0.85f, 0.7f };
    static constexpr double kDownAfter = 1.0; // seconds over the limit; the load that is read is itself the mean of one
    static constexpr double kUpAfter = 5.0;   // seconds with room for the larger one
    static constexpr double kSettle = 2.0;    // after a change: what is read is still from before
    static constexpr double kMargin = 5.0;    // percent of room wanted on top before it goes up
    static constexpr double kLongest = 60.0;  // it waits no longer than that to try the larger one again

    void Start() { *this = SizeController {}; }

    // Under half of the picture it shows (26 % of it another light): never by itself.
    static int FloorFor(float set)
    {
        int floor = 0;

        while (floor + 1 < kLevels && set * kPart[floor + 1] >= 0.495f)
            ++floor;

        return floor;
    }

    void SetFloor(int level) { _floor = std::clamp(level, 0, kLevels - 1); }
    // No larger than that, for as long as all of it is made for no more (Settled).
    void SetTop(int level) { _top = std::clamp(level, 0, kLevels - 1); }

    int Level() const { return _level; }
    float Part() const { return kPart[_level]; }
    bool AtFloor() const { return _level >= _floor; }
    bool AtTop() const { return _level <= std::min(_top, _floor); }

    // As small as it may be, at once (DlssNr_Hurry.h). True when the level has changed.
    bool Jump()
    {
        if (_level >= _floor)
            return false;

        if (_sinceUp < 20.0)
            _wait = std::min(_wait * 2.0, kLongest);

        return Move(_floor);
    }

    // Behind a loading, as Speed does (DlssNr_Auto.h). True when the level has changed.
    bool Begin(int level) { return std::min(level, _floor) > _level && Move(std::min(level, _floor)); }

    // load: percent, negative when unknown. modelMs: what DLSS 5 takes of a frame on average, at the size of now. ratio(level): what a pass costs at
    // that level against the one of now. mayGrow: Speed is back where it was set. late: frames come late, whatever the load is, and it is the
    // passes (DlssNr_Even.h). fits: the longest frame would still be short enough one level up. True when the level has changed.
    template <typename Ratio>
    bool Sample(double seconds, double load, double maxLoad, double modelMs, double fps, bool mayGrow, Ratio&& ratio, bool late = false,
                bool fits = true)
    {
        _sinceUp += seconds;

        if (load < 0.0 || modelMs <= 0.0 || fps <= 0.0)
            return false;

        if (_settle > 0.0)
        {
            _settle -= seconds;
            return false;
        }

        auto at = [&](int level) { return load + modelMs * (ratio(level) - 1.0) * fps / 10.0; };

        // The size that is set has changed, and with it how far down it may go.
        if (_level > _floor)
            return Move(_floor);

        if (_level < std::min(_top, _floor))
            return Move(std::min(_top, _floor));

        if (load > maxLoad || late)
        {
            _room = 0.0;
            _over += seconds;

            if (AtFloor() || _over < kDownAfter)
                return false;

            // It went up a moment ago, and it was too much: longer before the next try. What shows is the change, not the size.
            if (_sinceUp < 20.0)
                _wait = std::min(_wait * 2.0, kLongest);

            // Straight to the one that is enough. What a card that is full would want more of it does not say: the smallest, then.
            int next = _level + 1;

            while (next < _floor && load > maxLoad && (load >= 98.5 || at(next) > maxLoad - 2.0))
                ++next;

            return Move(next);
        }

        _over = 0.0;

        // A long quiet while: as at the start.
        if (_sinceUp > 180.0)
            _wait = kUpAfter;

        if (!mayGrow || !fits || AtTop() || at(_level - 1) > maxLoad - kMargin)
        {
            _room = 0.0;
            return false;
        }

        _room += seconds;

        if (_room < _wait)
            return false;

        _sinceUp = 0.0;
        return Move(_level - 1);
    }

  private:
    bool Move(int level)
    {
        _level = level;
        _over = _room = 0.0;
        _settle = kSettle;
        return true;
    }

    int _level = 0, _floor = kLevels - 1, _top = 0;
    double _over = 0.0, _room = 0.0, _settle = 0.0, _wait = kUpAfter, _sinceUp = 1e9;
};

// A larger size is set and the smallest is what it nearly always works at: then our corrections may as well go by that (DlssNr_Small_Dx12.h),
// a quarter less to do. All of it is made again for that, so it changes behind a loading only, and goes back there too.
class Settled
{
  public:
    // small_: it works at the smallest just now. room: and the whole would fit, with all that goes with it.
    void Sample(double seconds, bool small_, bool room)
    {
        // Most of the last two minutes.
        const double fades = std::exp(-seconds / 60.0);
        _all = _all * fades + seconds, _small = _small * fades + (small_ ? seconds : 0.0), _room = _room * fades + (room ? seconds : 0.0);
    }

    // Behind a loading. True when it has changed.
    bool Loading()
    {
        const bool was = _on;

        if (_all > 25.0)
            _on = _on ? _room < _all * 0.9 : _small > _all * 0.8;

        if (_on != was)
            _all = _small = _room = 0.0;

        return _on != was;
    }

    bool On() const { return _on; }
    void Start() { *this = Settled {}; }

  private:
    bool _on = false;
    double _all = 0.0, _small = 0.0, _room = 0.0;
};
} // namespace DlssNrAuto
