#pragma once

#include <algorithm>
#include <cmath>

// Whether the number a game hands over as its exposure can be believed.
//
// What it is used for is the white point, the light the model is shown the picture in. Some games give something else under
// that name: Control's went from 0.00025 to 116 within seconds, a black frame then a blown one. That is known by its swing and
// by white points far above anything a scene asks for, not by a low one: The Last of Us walks down to 0.02 step by step in a
// dark room, and that is its real exposure.
namespace DlssNrExposure
{
class Belief
{
  public:
    // One reading, as the white point it asks for. False once it is not believed any more, for the session.
    bool Read(float white)
    {
        if (_lost)
            return false;

        _log[_readings++ % kKept] = std::log2(std::max(white, 1e-9f));

        if (white < kLowest || white > kHighest)
            _outOfRange++;
        else
            _last = white;

        const unsigned int have = std::min(_readings, kKept);
        const auto [lo, hi] = std::minmax_element(_log, _log + have);
        _lo = *lo;
        _hi = *hi;
        _lost = _outOfRange >= 3 || (have >= 30 && _hi - _lo > 8.0f);
        return !_lost;
    }

    bool Lost() const { return _lost; }
    // The last white point that made sense, 0 without one: what to go on with until the picture itself has been measured.
    float Last() const { return _last; }
    float Lowest() const { return std::exp2(_lo); }
    float Highest() const { return std::exp2(_hi); }
    unsigned int OutOfRange() const { return _outOfRange; }

  private:
    static constexpr unsigned int kKept = 120;
    static constexpr float kLowest = 0.002f, kHighest = 512.0f;

    float _log[kKept] = {};
    float _last = 0.0f, _lo = 0.0f, _hi = 0.0f;
    unsigned int _readings = 0, _outOfRange = 0;
    bool _lost = false;
};
} // namespace DlssNrExposure
