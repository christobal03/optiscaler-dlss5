#pragma once

// "Help me choose" of DLSS 5 Lab: two pictures at a time, without a word of what they are, until one is left. Only what the GPU can carry
// is shown. The first place takes four to six rounds; at the others the two that were left there meet again.
// Knows nothing of the GPU nor of the game.

#include "DlssNr_Gains.h"
#include "DlssNr_Sizes.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace DlssNrChoose
{
struct Combo
{
    int passes = 1, first = 100, size = 100; // percent of the picture's width and height; size: of the last pass, and the ones between
    double ms = 0.0;                         // on the GPU, all of its passes

    bool operator==(const Combo& o) const { return passes == o.passes && size == o.size && (passes < 2 || first == o.first); }
};

// What one pass costs: some of it whatever the size, the rest goes with its pixels. By steps, where the size of the picture is known.
struct Cost
{
    double still = 0.0, pixels = 0.0;
    DlssNrSizes::Size picture;

    // Of one pass, at the whole size and at half of it.
    static Cost From(double whole, double half, DlssNrSizes::Size picture = {})
    {
        Cost c;
        c.picture = picture;
        c.pixels = std::max((whole - half) / 0.75, 0.0);
        c.still = std::max(whole - c.pixels, 0.0);
        return c;
    }

    double One(int size) const
    {
        if (picture.w == 0 || picture.h == 0 || size < 25 || size > 100)
            return still + pixels * size * size * 1e-4;

        // Between the two that were measured, as the model itself goes from one to the other (DlssNr_Sizes.h).
        auto at = [&](int s) { return DlssNrSizes::Cost(DlssNrSizes::Of(picture, (float) s * 0.01f)); };
        const double low = at(50), part = (at(size) - low) / std::max(at(100) - low, 0.01);
        return std::max(still + pixels * (0.25 + 0.75 * part), 0.05);
    }

    double Of(const Combo& c) const { return c.passes < 2 ? One(c.size) : One(c.first) + (c.passes - 1) * One(c.size); }
};

struct Room
{
    double game = 0.0;  // ms a frame, the game alone
    double frame = 0.0; // ms a frame may take
    int pace = 3;        // the highest Speed that is wanted
    double around = 1.0; // what is measured here of Around(), for what is said of the time; what fits stays on the safe side
    double whole = 0.0;  // ms a frame there are for the frames that are wanted, all of them
    bool lighter = false; // our corrections go by the size (DlssNr_Small_Dx12.h)

    // What is carried to the frames without a pass, and corrected there, costs too, and on every frame. Measured: with one, two and three
    // passes some 4, 5.5 and 6.5 ms where a whole pass is 16.
    static double Around(int passes, const Cost& cost) { return (0.17 + 0.08 * passes) * cost.One(100); }

    // And where DLSS 5 works at less, less of it: measured at 70%, 6.8 ms of 9.5.
    double Around(const Combo& c, const Cost& cost) const
    {
        const double part = !lighter || c.size > 85 ? 1.0 : c.size > 70 ? 0.85 : 0.7;
        return Around(c.passes, cost) / DlssNrGains::Heavier(part);
    }

    // The highest Speed is not counted on: it is for the heavier scenes.
    bool Fits(const Combo& c, const Cost& cost) const { return FitsAt(c, cost, std::min(pace, 6)); }

    // All of it, ms a frame on average.
    double At(const Combo& c, const Cost& cost, int pace) const { return cost.Of(c) / std::max(pace, 1) + (pace > 1 ? Around(c, cost) * around : 0.0); }

    // What runs takes mean ms a frame at that Speed: the rest of it is what is carried and corrected.
    void Measured(const Combo& c, const Cost& cost, int pace, double mean)
    {
        const double reckoned = Around(c, cost);

        if (pace > 1 && mean > 0.0 && reckoned > 0.0)
            around = std::clamp((mean - cost.Of(c) / pace) / reckoned, 0.4, 1.3);
    }

    // On average, and on a frame that has a pass on it.
    bool FitsAt(const Combo& c, const Cost& cost, int pace) const
    {
        // A first pass of a size of its own needs a frame of its own.
        if (c.passes > 1 && c.first != c.size && pace < c.passes)
            return false;

        const double spare = frame - game - (pace > 1 ? Around(c, cost) : 0.0);

        if (spare <= 0.0)
            return false;

        const double one = cost.One(c.passes < 2 ? c.size : std::max(c.size, c.first));
        // A pass can be cut in two where there are twice as many frames as passes.
        const double longest = pace >= 2 * c.passes ? one * 0.5 : pace >= c.passes ? one : one * std::ceil((double) c.passes / pace);
        return cost.Of(c) / pace <= spare && longest <= spare + (frame - game) * 0.15; // one that is a little long is made up for by the next
    }
};

// What one pass costs, from what runs: mean ms a frame, at that Speed. The smaller size as on every card that was measured.
inline Cost CostOf(const Combo& c, int pace, double mean, bool lighter = false)
{
    const Cost one = Cost::From(1.0, 0.39);
    Room room;
    room.lighter = lighter;
    const double whole = mean / (one.Of(c) / std::max(pace, 1) + (pace > 1 ? room.Around(c, one) : 0.0));
    return Cost::From(whole, whole * 0.39);
}

// Of every number of passes what fits, the finest first. thorough: more sizes, and the first pass whole.
inline std::vector<Combo> Combos(const Cost& cost, const Room& room, bool thorough)
{
    std::vector<Combo> all;

    for (int passes = 1; passes <= 3; ++passes)
    {
        std::vector<Combo> fit;
        auto add = [&](int first, int size)
        {
            Combo c { passes, first, size };

            // A first pass of a size of its own needs a frame of its own.
            if (passes < 2 || room.pace < passes)
                c.first = c.size;

            c.ms = cost.Of(c);

            if (room.Fits(c, cost) && std::find(fit.begin(), fit.end(), c) == fit.end())
                fit.push_back(c);
        };

        // Not with three: the memory a third one of that size would not find.
        if (thorough && passes == 2)
            add(100, 100);

        // The first pass at half is hardly seen, and saves much.
        for (int size : { 100, 80, 65, 50 })
            add(50, size);

        // Little fits: every step of it.
        if (fit.size() == 1 && fit[0].size == 50)
            fit.clear(), add(50, 60), add(50, 55), add(50, 50);

        if (!thorough && fit.size() > 3)
            fit.erase(fit.begin() + 1);

        all.insert(all.end(), fit.begin(), fit.end());
    }

    return all;
}

// How good DLSS 5 can be there, for who has never seen it: 0 it does not fit, 5 as good as it gets.
inline int Level(const Cost& cost, const Room& room)
{
    const auto all = Combos(cost, room, true);

    // One alone is nothing to choose from, and at the very edge.
    if (all.size() < 2 || cost.One(100) <= 0.0)
        return 0;

    double most = 0.0;

    for (const auto& c : all)
        most = std::max(most, c.ms / cost.One(100));

    return most < 0.6 ? 1 : most < 0.95 ? 2 : most < 1.6 ? 3 : most < 2.2 ? 4 : 5;
}

enum class Answer
{
    One,
    Two,
    Same // the lighter one, then
};

class Duels
{
  public:
    // The first place. Combos() in its order.
    void Start(const std::vector<Combo>& combos, bool thorough)
    {
        *this = {};
        _thorough = thorough;
        _all = combos;

        for (int passes = 1; passes <= 3; ++passes)
            if (const auto own = Of(passes); !own.empty())
                _high.push_back(own[0]);

        if (_high.empty())
            return;

        _best = _high[0];
        _next = 1;
        Go();
    }

    // Another place: only the two that were left. thorough: twice, should it be chance.
    void Again(const Combo& best, const Combo& other, bool thorough)
    {
        *this = {};
        _thorough = thorough;
        _best = best;
        Keep(other);
        _one = best, _two = other;
        _stage = Stage::Last;
        _on = !(best == other);
    }

    bool On() const { return _on; }
    int Round() const { return _round; }
    const Combo& One() const { return _one; }
    const Combo& Two() const { return _two; }
    const Combo& Best() const { return _best; }
    // The one it was closest to: for the next place.
    bool HasOther() const { return _hasOther; }
    const Combo& Other() const { return _other; }

    void Say(Answer a)
    {
        if (!_on)
            return;

        const bool one = a == Answer::One || (a == Answer::Same && _one.ms <= _two.ms);
        const Combo won = one ? _one : _two, lost = one ? _two : _one;
        ++_round;

        switch (_stage)
        {
        case Stage::Passes:
            _best = won;
            _loser = lost, _hasLoser = true;
            break;

        case Stage::Sizes: // _own[0] is the best so far among the finer ones, _low the lightest that is not good enough
            Keep(lost);

            if (won == _own[_at])
                _best = won, _high_ = _at;
            else
                _low = _at;

            if (_first)
            {
                // The lightest is as good: nothing between can be better.
                _first = false;

                if (_low != _at)
                    _low = _high_ + 1;
            }

            break;

        case Stage::First:
            _best = won;
            Keep(lost);
            _stage = Stage::Check;
            break;

        case Stage::Check:
            _best = won;
            Keep(lost);
            _stage = Stage::Twice;
            break;

        case Stage::Last:
            _best = won;
            Keep(lost);
            _stage = Stage::Twice;
            break;

        case Stage::Twice:
            // Said the other way round this time: there is no difference then.
            if (a != Answer::Same && !(won == _best) && _other.ms < _best.ms)
                std::swap(_best, _other);

            _stage = Stage::Done;
            break;

        default: break;
        }

        Go();
    }

  private:
    enum class Stage
    {
        Passes,
        Sizes,
        First, // whether a first pass that is whole is seen
        Check, // against the other number of passes once more, now that it is of another size
        Last,
        Twice, // the last two once more
        Done
    };

    std::vector<Combo> Of(int passes) const
    {
        std::vector<Combo> own;

        for (const Combo& c : _all)
            if (c.passes == passes && !Whole(c))
                own.push_back(c);

        return own;
    }

    static bool Whole(const Combo& c) { return c.passes == 2 && c.first == 100; }
    void Keep(const Combo& c) { _other = c, _hasOther = true; }

    void Go()
    {
        _on = true;

        if (_stage == Stage::Passes)
        {
            if (_next < _high.size())
            {
                _one = _best, _two = _high[_next++];
                return;
            }

            _finest = _best;
            _own = Of(_best.passes);
            _high_ = 0, _low = _own.size(), _first = true;
            _stage = Stage::Sizes;

            if (_hasLoser)
                Keep(_loser);
        }

        // The lightest first, then between the two: half of what is left every time.
        if (_stage == Stage::Sizes)
        {
            if (_low - _high_ > 1)
            {
                _at = _first ? _own.size() - 1 : (_high_ + _low) / 2;
                _one = _best, _two = _own[_at];
                return;
            }

            _stage = Stage::First;
        }

        if (_stage == Stage::First)
        {
            for (const Combo& c : _all)
                if (Whole(c) && _best.passes == 2 && _best.size == 100 && !(c == _best))
                {
                    _one = _best, _two = c;
                    return;
                }

            _stage = Stage::Check;
        }

        // Nothing new to ask where the finest one stayed: it has met that one already.
        if (_stage == Stage::Check)
        {
            if (_hasLoser && !(_best == _finest))
            {
                _one = _loser, _two = _best;
                return;
            }

            _stage = Stage::Twice;
        }

        if (_stage == Stage::Twice && _thorough && _hasOther && _round > 0 && !(_other == _best))
        {
            _one = _other, _two = _best;
            return;
        }

        _stage = Stage::Done;
        _on = false;
    }

    std::vector<Combo> _all, _high, _own;
    Combo _best, _other, _loser, _finest, _one, _two;
    size_t _next = 0, _high_ = 0, _low = 0, _at = 0;
    int _round = 0;
    Stage _stage = Stage::Passes;
    bool _on = false, _hasOther = false, _hasLoser = false, _first = false, _thorough = false;
};

// How high Speed may go, seen while playing: the lowest one that fits against a higher one, until the highest is found that is not worse.
class Speeds
{
  public:
    // The Speeds that fit, the lowest first.
    void Start(const std::vector<int>& fit)
    {
        *this = {};
        _fit = fit;
        _bad = _fit.size();

        // x4 first: a good reserve is left above it.
        for (size_t i = 1; i < _fit.size(); ++i)
            if (_at == 0 || _fit[i] <= 4)
                _at = i;

        _on = _fit.size() > 1;
    }

    bool On() const { return _on; }
    int Round() const { return _round; }
    int Low() const { return _fit.empty() ? 8 : _fit[0]; }
    int High() const { return _on ? _fit[_at] : Best(); }
    int Best() const { return _fit.empty() ? 8 : _fit[_ok]; }

    // worse: the higher one is, to the eye.
    void Say(bool worse)
    {
        if (!_on)
            return;

        ++_round;
        (worse ? _bad : _ok) = _at;
        _on = _bad - _ok > 1;
        _at = (_ok + _bad) / 2;
    }

    // Seen not to be fluid at the lowest of them: that one goes, whatever was reckoned. False: there was no other.
    bool Drop()
    {
        if (_fit.size() < 2)
            return false;

        ++_round;
        _fit.erase(_fit.begin());
        // What the eye turned down is turned down still, where something is left under it.
        _bad = std::max<size_t>(_bad - 1, 1), _ok = 0;
        _on = _bad > 1 && _fit.size() > 1;
        _at = _on ? std::clamp<size_t>(_at > 0 ? _at - 1 : 0, 1, _bad - 1) : 0;
        return true;
    }

  private:
    std::vector<int> _fit;
    size_t _ok = 0, _bad = 0, _at = 0;
    int _round = 0;
    bool _on = false;
};

// What the game takes where it takes much: as it was seen in the last minutes, and not at this moment. To choose, one stands in front of a
// face, and with little behind it the game is light; in A Plague Tale: Requiem 12 ms there and 22 with the view on the street and its
// people. Of the readings, a sixth may be above it: a door that opens, a place that loads.
class Heavy
{
  public:
    static constexpr double kLasts = 180.0; // seconds
    static constexpr int kMost = 400;

    void Clear() { _n = _at = 0; }

    void Add(double now, double ms)
    {
        if (!(ms >= 0.0) || ms > 500.0)
            return;

        _when[_at] = now, _ms[_at] = ms;
        _at = (_at + 1) % kMost;
        _n = std::min(_n + 1, kMost);
    }

    // Never less than what it takes now, and not without measure more. Too few readings are none.
    double Get(double now, double ms) const
    {
        double seen[kMost];
        int n = 0;

        for (int i = 0; i < _n; ++i)
            if (now - _when[i] <= kLasts && now >= _when[i])
                seen[n++] = _ms[i];

        if (n < 8)
            return ms;

        const int at = std::min(n * 5 / 6, n - 1);
        std::nth_element(seen, seen + at, seen + n);
        return std::clamp(seen[at], ms, std::max(ms * 2.5, 1.0));
    }

  private:
    double _when[kMost] {}, _ms[kMost] {};
    int _n = 0, _at = 0;
};

// Whether what is on now keeps up, seen while playing. It has to be behind for a while: a door that opens is no reason, nor the first
// seconds of a change.
class Keeps
{
  public:
    static constexpr double kSettles = 4.0, kBehind = 3.0;

    void Anew() { *this = {}; }

    // True once: it does not.
    bool Slow(double seconds, bool valid, double fps, double wanted, int uneven)
    {
        _on += seconds;

        if (_said || !valid || wanted <= 0.0 || _on < kSettles)
            return false;

        const bool behind = fps < wanted * 0.93 || (uneven == 2 && fps < wanted * 0.98);
        _behind = std::max(behind ? _behind + seconds : _behind - 2.0 * seconds, 0.0);
        _said = _behind > kBehind;
        return _said;
    }

  private:
    double _on = 0.0, _behind = 0.0;
    bool _said = false;
};

// Of this one, those that fit. Not the highest there is: that one stays in reserve for heavier scenes.
inline std::vector<int> SpeedsOf(const Combo& c, const Cost& cost, const Room& room)
{
    std::vector<int> fit;

    for (int pace : { 2, 3, 4, 6 })
        if (room.FitsAt(c, cost, pace))
            fit.push_back(pace);

    return fit;
}

// The next lighter one, and as close to it as is worth it: a first pass that is whole is made half first, that is hardly seen; then the
// size, a tenth at a time; and at half of it a pass less. own: a first pass may have a size of its own. False: there is none.
inline bool Lower(const Combo& now, const Cost& cost, bool own, Combo& next)
{
    next = now;

    if (now.passes >= 2 && own && now.first > 50 && now.size > 50)
        next.first = 50;
    else if (now.size > 50)
    {
        for (int size : { 100, 90, 80, 70, 60, 50 })
            if (size <= now.size - 5)
            {
                next.size = size;
                break;
            }

        next.first = now.passes >= 2 && own ? std::min(now.first, next.size) : next.size;
    }
    else
    {
        if (now.passes < 2)
            return false;

        const double most = cost.Of(now) * 0.93;
        next.passes = now.passes - 1;

        for (int size : { 100, 90, 80, 70, 60, 50 })
        {
            next.size = size, next.first = next.passes >= 2 && own ? 50 : size;

            if (cost.Of(next) <= most)
                break;
        }
    }

    next.ms = cost.Of(next);
    return next.ms < cost.Of(now);
}

// The Speed it is to be used at: every pass needs a frame of its own.
inline int PaceOf(const Combo& c, int pace) { return std::max(std::clamp(pace, 1, 6), c.passes > 1 ? c.passes : 1); }

// One that is faster than now, and closer to it than cheap: as many passes, so that the look stays, and what is seen least is given up first.
// That is the first pass, then the size of all of them. False: there is nothing between worth it.
inline bool Between(const Combo& now, const Combo& cheap, const Cost& cost, const Room& room, int pace, Combo& found)
{
    std::vector<Combo> all;
    const bool own = now.passes >= 2 && pace >= now.passes;

    if (own)
        for (int first : { 80, 90, 65, 50 })
            if (first <= now.first - 10)
                all.push_back({ now.passes, first, now.size });

    for (int less : { 10, 5, 15, 20 })
        if (now.size - less >= 50)
            all.push_back({ now.passes, own ? std::min(now.first, now.size - less) : now.size - less, now.size - less });

    auto frame = [&](const Combo& c) { return room.game + room.At(c, cost, PaceOf(c, pace)); };
    const double most = frame(now), least = std::min(frame(cheap), most);

    for (Combo& c : all)
    {
        c.ms = cost.Of(c);

        // A fortieth at least, or it is not worth a question; and not all but the one that was turned down.
        if (const double takes = frame(c); takes < most * 0.975 && takes > least + (most - least) * 0.2)
        {
            found = c;
            return true;
        }
    }

    return false;
}

// What is next to it on both sides, the heaviest first: of as many passes up to the whole size, and down as Lower goes. at: where it is.
inline std::vector<Combo> Ladder(const Combo& now, const Cost& cost, bool own, size_t& at)
{
    std::vector<Combo> all;

    for (int size : { 100, 90, 80, 70, 60, 50 })
        if (size >= now.size + 5)
        {
            Combo c { now.passes, now.passes >= 2 && own && now.first < now.size ? now.first : size, size };
            c.ms = cost.Of(c);
            all.push_back(c);
        }

    at = all.size();
    all.push_back(now);
    all.back().ms = cost.Of(now);

    for (Combo next; all.size() < 40 && Lower(all.back(), cost, own, next);)
        all.push_back(next);

    return all;
}

// Of what was chosen at every place: the one chosen most often, the lighter one where that is even.
inline Combo Most(const std::vector<Combo>& chosen)
{
    Combo best;
    int most = 0;

    for (const Combo& c : chosen)
        if (const int n = (int) std::count(chosen.begin(), chosen.end(), c); n > most || (n == most && c.ms > best.ms)) // where it is even, the one that is good enough at both
            best = c, most = n;

    return best;
}
} // namespace DlssNrChoose
