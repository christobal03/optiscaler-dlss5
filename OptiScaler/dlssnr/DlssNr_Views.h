#pragma once

#include <algorithm>

// Which of the pictures a game draws DLSS 5 works on.
//
// It remembers what it saw: the model's own history, the changes it carries from frame to frame, all of it is of one picture.
// Some games draw several a frame and hand each to the upscaler -- two players on one screen, a scope, a character turning in
// a menu. Two sizes had the model made again on every one of them, without end, until the video memory was full; twice the
// same size had what was seen by one player laid on the other's.
//
// So: of several sizes, the largest one only. Of several of the same size, none, as no half of the screen may look unlike the
// other. A window whose size changes is neither: the old size is not seen any more.
namespace DlssNrViews
{
enum class Verdict
{
    Work,  // the picture of this game
    Small, // another one, smaller: left as the game drew it
    Shared // several of the same size: all of them are
};

class Views
{
  public:
    // One picture that comes out of the upscaler. handle: whose, as the game numbers them; 0: not known.
    Verdict Look(unsigned int handle, unsigned int width, unsigned int height, double now)
    {
        if (width == 0 || height == 0)
            return Verdict::Small;

        if (width != _width || height != _height)
        {
            const bool larger = (double) width * height > (double) _width * _height;

            // Not the one it works on: the other must be gone for a while before a smaller one is taken for it.
            if (_width != 0 && !larger && !(++_without >= kWithout && now - _seenAt > kGone))
            {
                _smallAt = now;
                return Verdict::Small;
            }

            _width = width, _height = height;
            _handle = 0, _turns = 0, _alone = 0, _shared = false;
        }

        _seenAt = now, _without = 0;

        if (handle != 0)
        {
            // In turn, time after time: it is not one that was let go and made again.
            if (_handle != 0 && handle != _handle)
                _turns = std::min(_turns + 1, kTurns), _alone = 0;
            else if (++_alone >= kAlone)
                _turns = 0, _shared = false;

            _handle = handle;
            _shared = _shared || _turns >= kTurns;
        }

        return _shared ? Verdict::Shared : Verdict::Work;
    }

    bool Shared() const { return _shared; }
    bool Small(double now) const { return _smallAt > 0.0 && now - _smallAt < 1.0; }

  private:
    static constexpr int kWithout = 8, kTurns = 12, kAlone = 20;
    static constexpr double kGone = 0.3;

    unsigned int _width = 0, _height = 0, _handle = 0;
    double _seenAt = 0.0, _smallAt = 0.0;
    int _without = 0; // others since it was last seen
    int _turns = 0;   // times the picture was of another handle than the one before
    int _alone = 0;   // times it was not
    bool _shared = false;
};
} // namespace DlssNrViews
