#pragma once

// Auto: keep the GPU's load under a limit by choosing how many frames share one model run: 1 to 4, 6 or 8.
// Whole numbers only, so the rhythm of long and short frames stays the same. The frame rate is the user's business
// (limiter, V-Sync, frame generation); Auto never looks at it as a goal.
//
// Pure logic, no OptiScaler or D3D types, so it can be simulated on its own.

#include <algorithm>
#include <cmath>

namespace DlssNrAuto
{

// What the frames look like, from their durations: rate, real frames per model run, and evenness.
class FrameMeter
{
  public:
    static constexpr int kFrames = 64;

    struct Reading
    {
        bool valid = false;
        double fps = 0.0;
        double pace = 1.0;   // frames per model run, counted
        double slowMs = 0.0; // the long frames
        double fastMs = 0.0; // the short ones
        int uneven = 0;      // 0 smooth, 1 measurable but hard to see, 2 felt
    };

    void Add(double seconds, bool ranModel)
    {
        // Loading screens, alt-tab: not the game's rhythm.
        if (seconds <= 0.0 || seconds > 0.25)
        {
            _count = 0;
            return;
        }

        _ms[_at] = seconds * 1000.0;
        _ran[_at] = ranModel;
        _at = (_at + 1) % kFrames;
        _count = std::min(_count + 1, kFrames);
    }

    Reading Read() const
    {
        Reading r {};

        if (_count < kFrames)
            return r;

        double sorted[kFrames];
        double sum = 0.0;
        int runs = 0;

        for (int i = 0; i < kFrames; ++i)
        {
            sorted[i] = _ms[i];
            sum += _ms[i];
            runs += _ran[i] ? 1 : 0;
        }

        std::sort(sorted, sorted + kFrames);
        r.valid = true;
        r.fps = 1000.0 * kFrames / sum;
        r.pace = runs > 0 ? (double) kFrames / runs : 0.0;
        r.fastMs = sorted[kFrames / 10];
        r.slowMs = sorted[kFrames - 1 - kFrames / 10];
        // Set by eye in Silent Hill 2 with frame generation: 39 / 28 ms looked smooth, 55 / 13 ms did not.
        const double gap = r.slowMs - r.fastMs;
        r.uneven = r.slowMs > r.fastMs * 1.7 && gap > 3.0 ? 2 : r.slowMs > r.fastMs * 1.25 && gap > 1.5 ? 1 : 0;
        return r;
    }

  private:
    double _ms[kFrames] = {};
    bool _ran[kFrames] = {};
    int _at = 0;
    int _count = 0;
};

enum class State
{
    Measuring,
    Holding,
    TooHigh,     // over the limit, about to raise Speed
    WaitingRoom, // Speed is raised, and going back would put the load over the limit again
    AtLimit,     // over the limit at Max Speed
    NoReading    // the driver gives no GPU load
};

class Controller
{
  public:
    static constexpr double kRaiseAfter = 2.5; // seconds over the limit before raising Speed
    static constexpr double kLowerAfter = 5.0; // seconds with room before lowering it
    static constexpr double kLongest = 40.0;   // and no longer than that, where it had to go up again
    static constexpr double kSettle = 3.0;     // the driver's reading is a one-second mean: let it catch up
    static constexpr double kMargin = 5.0;     // percent of room wanted on top when lowering
    static constexpr double kMaxAge = 0.16;    // seconds: the menu warns of ghosting when the edits get older
    static constexpr int kMost = 8;

    // The speeds there are: 1, 2, 3, 4, 6, 8.
    static constexpr int Next(int pace) { return pace < 4 ? pace + 1 : pace < 6 ? 6 : 8; }
    static constexpr int Before(int pace) { return pace > 6 ? 6 : pace > 4 ? 4 : pace > 1 ? pace - 1 : 1; }
    static constexpr int Known(int pace) { return pace > 6 ? 8 : pace > 4 ? 6 : pace < 1 ? 1 : pace; }

    // The one of them nearest to a speed that is not: older versions had 1.5, 2.25 and so on.
    static int Nearest(float pace)
    {
        int best = 1;

        for (int p = 2;; p = Next(p))
        {
            if (std::fabs(p - pace) <= std::fabs(best - pace))
                best = p;

            if (p == kMost)
                return best;
        }
    }

    void Start(int pace, int maxPace)
    {
        _maxPace = Known(maxPace);
        _pace = Known(std::clamp(pace, 1, _maxPace));
        _over = _under = 0.0;
        _settle = 1.0;
        _wait = kLowerAfter, _sinceLowered = 1e9, _calm = 0.0;
        _state = State::Measuring;
    }

    int Pace() const { return _pace; }
    State Now() const { return _state; }
    // The load expected one step slower (more model runs), percent. 0 at Speed 1.
    double Expected() const { return _expected; }
    // The Speed it would lower to.
    int Slower() const { return std::min(std::max(Before(_pace) >= _apart ? Before(_pace) : 1, _minPace), _pace); }

    // At once, without waiting for the load to say it for long enough (DlssNr_Hurry.h). True when Pace() changed.
    bool Jump(int next)
    {
        if (Known(next) <= _pace)
            return false;

        if (_sinceLowered < 30.0)
            _wait = std::min(_wait * 2.0, kLongest);

        _calm = 0.0;
        Move(Known(next));
        // What was late before it is still in what is read a moment later.
        _settle = 1.5;
        return true;
    }

    // Behind a loading, where what was held before is known (DlssNr_Held.h): from there, and down again as from anywhere. True when it has changed.
    bool Begin(int pace) { return Known(pace) > _pace && Move(Known(pace)); }

    // About once a second. load: percent, negative when unknown. modelMs: what a frame with the model costs the
    // GPU more than one without. apart: the lowest Speed above 1 that leaves each model pass a frame of its own (Spread
    // passes); those under it are passed over. minPace: the Speed it always comes back to. stay: not lower just now, whatever room there is
    // on average (DlssNr_Even.h). Returns true when Pace() changed.
    bool Sample(double seconds, double load, double maxLoad, int maxPace, double modelMs, double fps, int apart = 1,
                int minPace = 1, bool stay = false)
    {
        _maxPace = Known(maxPace);
        _minPace = std::min(Known(minPace), _maxPace);
        _expected = 0.0;

        _sinceLowered += seconds, _calm += seconds;

        if (_pace > _maxPace)
            return Move(_maxPace);

        // Out of reach of Max Speed, the passes run together whatever is chosen.
        _apart = apart <= _maxPace ? apart : 1;

        if (_pace > 1 && _pace < _apart)
            return Move(_apart);

        if (_pace < _minPace)
            return Move(_minPace);

        if (load < 0.0)
        {
            _state = State::NoReading;
            return false;
        }

        if (_settle > 0.0)
        {
            _settle -= seconds;
            _state = State::Measuring;
            return false;
        }

        if (Slower() < _pace && modelMs > 0.0 && fps > 0.0)
            _expected = load + modelMs * fps / 10.0 * (1.0 / Slower() - 1.0 / _pace);
        else if (Slower() < _pace)
            _expected = load * _pace / Slower(); // not measured: no more than if all of the load were the model's

        if (load > maxLoad)
        {
            _under = 0.0;
            _over += seconds;

            // Straight to the one that is enough, not one after the other: every change shows. A full GPU may want more than it
            // says, so with a little to spare.
            int next = std::max(Next(_pace), _apart);

            if (modelMs > 0.0 && fps > 0.0)
                while (next < _maxPace && load + modelMs * fps / 10.0 * (1.0 / next - 1.0 / _pace) > maxLoad - 2.0)
                    next = Next(next);

            next = std::min(next, _maxPace);

            // Max Speed is the player's word on how far it goes, whatever the frame rate.
            if (_pace >= _maxPace)
            {
                _state = State::AtLimit;
                return false;
            }

            _state = State::TooHigh;

            if (_over < kRaiseAfter)
                return false;

            // It was lowered a moment ago, and that was too much: longer before the next try.
            if (_sinceLowered < 30.0)
                _wait = std::min(_wait * 2.0, kLongest);

            _calm = 0.0;
            return Move(next);
        }

        _over = 0.0;

        if (!stay && Slower() < _pace && _expected > 0.0 && _expected <= maxLoad - kMargin)
        {
            _under += seconds;
            _state = State::Holding;

            if (_calm > 180.0)
                _wait = kLowerAfter;

            if (_under < _wait)
                return false;

            _sinceLowered = 0.0;
            return Move(Slower());
        }

        _under = 0.0;
        _state = Slower() < _pace ? State::WaitingRoom : State::Holding;
        return false;
    }

  private:
    bool Move(int next)
    {
        if (next == _pace)
            return false;

        _pace = next;
        _over = _under = 0.0;
        _settle = kSettle;
        _state = State::Measuring;
        return true;
    }

    State _state = State::Measuring;
    int _pace = 1;
    int _maxPace = 2;
    int _minPace = 1;
    int _apart = 1;
    double _over = 0.0;
    double _under = 0.0;
    double _settle = 0.0;
    double _wait = kLowerAfter, _sinceLowered = 1e9, _calm = 0.0;
    double _expected = 0.0;
};

} // namespace DlssNrAuto
