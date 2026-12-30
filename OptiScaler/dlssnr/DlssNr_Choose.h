#pragma once

// "Help me choose" of DLSS 5 Lab: two pictures at a time, without a word of what they are, until one is left. Only what the GPU can carry
// is shown. The first place takes four to six rounds; at the others the two that were left there meet again.
// Knows nothing of the GPU nor of the game.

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

// What one pass costs: some of it whatever the size, the rest goes with its pixels.
struct Cost
{
    double still = 0.0, pixels = 0.0;

    // Of one pass, at the whole size and at half of it.
    static Cost From(double whole, double half)
    {
        Cost c;
        c.pixels = std::max((whole - half) / 0.75, 0.0);
        c.still = std::max(whole - c.pixels, 0.0);
        return c;
    }

    double One(int size) const { return still + pixels * size * size * 1e-4; }
    double Of(const Combo& c) const { return c.passes < 2 ? One(c.size) : One(c.first) + (c.passes - 1) * One(c.size); }
};

struct Room
{
    double game = 0.0;  // ms a frame, the game alone
    double frame = 0.0; // ms a frame may take
    int pace = 3;       // the highest Speed that is wanted

    // On average, and on a frame that has a pass on it.
    bool Fits(const Combo& c, const Cost& cost) const
    {
        const double spare = frame - game;
        const double one = cost.One(c.passes < 2 ? c.size : std::max(c.size, c.first));
        // A pass can be cut in two where there are twice as many frames as passes.
        const double longest = pace >= 2 * c.passes ? one * 0.5 : pace >= c.passes ? one : one * std::ceil((double) c.passes / pace);
        return cost.Of(c) / pace <= spare && longest <= spare * 1.05;
    }
};

// Of every number of passes the finest that fits, the lightest, and one between.
inline std::vector<Combo> Combos(const Cost& cost, const Room& room)
{
    std::vector<Combo> all;

    for (int passes = 1; passes <= 3; ++passes)
    {
        std::vector<Combo> fit;

        // The first pass at half is hardly seen, and saves much: time, and the memory a third model would not find.
        for (Combo c : { Combo { passes, 50, 100 }, Combo { passes, 50, 85 }, Combo { passes, 50, 70 }, Combo { passes, 50, 60 },
                         Combo { passes, 50, 50 } })
        {
            if (passes < 2)
                c.first = c.size;

            c.ms = cost.Of(c);

            if (room.Fits(c, cost) && std::find(fit.begin(), fit.end(), c) == fit.end())
                fit.push_back(c);
        }

        if (fit.empty())
            continue;

        all.push_back(fit.front());

        if (fit.size() > 2)
            all.push_back(fit[fit.size() / 2]);

        if (fit.size() > 1)
            all.push_back(fit.back());
    }

    return all;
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
    void Start(const std::vector<Combo>& combos)
    {
        *this = {};
        _all = combos;

        for (int passes = 1; passes <= 3; ++passes)
            for (const Combo& c : _all)
                if (c.passes == passes)
                {
                    _high.push_back(c);
                    break;
                }

        if (_high.empty())
            return;

        _best = _high[0];
        _next = 1;
        Go();
    }

    // Another place: only the two that were left.
    void Again(const Combo& best, const Combo& other)
    {
        *this = {};
        _best = best, _other = other, _hasOther = true;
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

        case Stage::Light: // the finest against the lightest
            if (won == _light)
                _best = won, _stage = Stage::Check;
            else if (_middle == _light || _middle == _best)
                _stage = Stage::Check;
            else
                _stage = Stage::Middle;

            Keep(lost);
            break;

        case Stage::Middle:
            _best = won;
            Keep(lost);
            _stage = Stage::Check;
            break;

        case Stage::Check:
            _best = won;
            Keep(lost);
            _stage = Stage::Done;
            break;

        case Stage::Last:
            _best = won, _other = lost;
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
        Light,
        Middle,
        Check, // against the other number of passes once more, now that it is of another size
        Last,
        Done
    };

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

            // Of its number of passes: the lightest, and the one between.
            std::vector<Combo> own;

            for (const Combo& c : _all)
                if (c.passes == _best.passes)
                    own.push_back(c);

            _finest = _best;
            _light = own.back(), _middle = own[own.size() / 2];
            _stage = _light == _best ? Stage::Check : Stage::Light;

            if (_hasLoser)
                Keep(_loser);
        }

        if (_stage == Stage::Light)
        {
            _one = _best, _two = _light;
            return;
        }

        if (_stage == Stage::Middle)
        {
            _one = _best, _two = _middle;
            return;
        }

        // Nothing new to ask where the finest one stayed: it has met that one already.
        if (_stage == Stage::Check && _hasLoser && !(_best == _finest))
        {
            _one = _loser, _two = _best;
            return;
        }

        _stage = Stage::Done;
        _on = false;
    }

    std::vector<Combo> _all, _high;
    Combo _best, _other, _loser, _finest, _light, _middle, _one, _two;
    size_t _next = 0;
    int _round = 0;
    Stage _stage = Stage::Passes;
    bool _on = false, _hasOther = false, _hasLoser = false;
};

// Of what was chosen at every place: the one chosen most often, the lighter one where that is even.
inline Combo Most(const std::vector<Combo>& chosen)
{
    Combo best;
    int most = 0;

    for (const Combo& c : chosen)
        if (const int n = (int) std::count(chosen.begin(), chosen.end(), c); n > most || (n == most && c.ms < best.ms))
            best = c, most = n;

    return best;
}
} // namespace DlssNrChoose
