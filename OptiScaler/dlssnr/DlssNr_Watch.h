#pragma once

// The model can lose its mind: from one place on, what it remembers is no longer a number, that spreads from frame to frame, and the
// picture turns green for good (Silent Hill 2, 31/12, one pass on every frame, seconds after it had been made anew). Its light is kept to
// that of the frame, so only the colours say it. They are looked at (shaders/watch), and here it is decided what is done: first it is
// made to forget, then it is made anew, and where that does not help either DLSS 5 stands aside.
// Knows nothing of the GPU nor of the game.

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace DlssNrWatch
{
struct Reading
{
    uint32_t looked = 0; // spots that are bright enough to have a colour
    uint32_t wrong = 0;  // of another colour altogether than the frame before DLSS 5
    uint32_t broken = 0; // not a number

    double Share() const { return looked == 0 ? 0.0 : (double) wrong / looked; }
    bool Sick(double limit = 0.05) const { return looked >= 200 && (Share() > limit || broken > 0); }
};

// How much of the picture may be of another colour for the look that is asked for. As it comes, next to none: at the very most some percent
// of it are a sixth as far off. But colours at 180 %, or a strong contrast by three passes, are another colour here and there (A Plague Tale,
// 01/01: 6 and 18 %, and DLSS 5 was switched off in the middle of "Help me choose the style").
inline double Limit(int passes, double strength, double tone, double colour, double structure, double warmth)
{
    return std::min(0.05 + 0.04 * std::max(passes - 1, 0) + 0.3 * std::max(strength - 1.0, 0.0) + 0.1 * std::abs(tone - 1.0) + 0.3 * std::max(colour - 1.0, 0.0) +
                        0.05 * std::abs(structure - 1.0) + 0.3 * std::abs(warmth),
                    0.5);
}

enum class Do
{
    Nothing,
    Usual,  // a model made anew does the very same: then that is how it looks here, and nobody is ill
    Forget, // all it remembers
    Anew,   // another one is made
    Stop
};

class Judge
{
  public:
    // One reading; frames: since the one before.
    Do Take(const Reading& r, int frames, double limit = 0.05)
    {
        _calm += frames;
        limit = std::max(limit, _usual);

        // What was done needs its time: a new model takes longer than one that forgets.
        if (_wait > 0)
        {
            _wait -= frames;
            _sick = 0;
            return Do::Nothing;
        }

        if (!r.Sick(limit))
        {
            _sick = 0;

            // Well for a long while: the next time begins gently again.
            if (_calm > 3600)
                _tried = 0, _usual = 0.0;

            return Do::Nothing;
        }

        // A flash or a cut is one reading, not two in a row.
        if (++_sick < 2)
            return Do::Nothing;

        _sick = 0, _calm = 0;
        const double share = r.Share(), was = _share;
        _share = share;

        // What is ill spreads from nothing each time, and over most of the picture.
        if (_tried >= 2 && r.broken == 0 && share < 0.4 && std::abs(share - was) < 0.3 * std::max(share, was))
            return _usual = std::min(share * 1.6, 0.5), _tried = 0, Do::Usual;

        ++_tried;

        if (_tried == 1)
            return _wait = 30, Do::Forget;

        if (_tried <= 4)
            return _wait = 150, Do::Anew;

        return Do::Stop;
    }

    int Tried() const { return _tried; }

  private:
    int _sick = 0, _wait = 0, _tried = 0, _calm = 0;
    double _share = 0.0, _usual = 0.0;
};
} // namespace DlssNrWatch
