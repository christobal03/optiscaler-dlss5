#pragma once

// What a game held with, so that it begins there after a loading and comes down from it, in place of beginning too heavy and being late
// until it is found out. Speed and the size that is chosen by itself; neither is gone by on its own.

#include <algorithm>
#include <cmath>

namespace DlssNrAuto
{
class Held
{
  public:
    static constexpr int kPaces = 9, kSizes = 3;
    static constexpr double kFades = 180.0; // seconds: the last minutes, more or less
    static constexpr double kEnough = 30.0; // less than that says nothing yet
    static constexpr double kAbove = 0.2;   // of the time it may have needed more than what is held for

    struct What
    {
        int pace = 1, size = 0;
        bool operator==(const What&) const = default;
    };

    // While the game is played: what it runs at just now.
    void Sample(double seconds, int pace, int size)
    {
        const double fades = std::exp(-seconds / kFades);

        for (auto& t : _pace)
            t *= fades;

        for (auto& t : _size)
            t *= fades;

        _all = _all * fades + seconds;
        _pace[std::clamp(pace, 1, kPaces - 1)] += seconds;
        _size[std::clamp(size, 0, kSizes - 1)] += seconds;
    }

    bool Known() const { return _all >= kEnough; }

    What Now() const { return { Of(_pace, kPaces, 1), Of(_size, kSizes, 0) }; }

    void Start() { *this = Held {}; }

  private:
    int Of(const double* times, int count, int least) const
    {
        double above = 0.0;

        for (int i = count - 1; i > least; --i)
            if ((above += times[i]) > _all * kAbove)
                return i;

        return least;
    }

    double _pace[kPaces] {}, _size[kSizes] {};
    double _all = 0.0;
};
} // namespace DlssNrAuto
