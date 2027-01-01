#pragma once

// "Help me choose the style": what DLSS 5 is set to is held against something else, one thing at a time, and stays unless the other one is
// liked better. Which of the two is which is never said. At the end what was found meets what there was at the beginning, once more
// without a word.
// Knows nothing of the GPU nor of the game.

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace DlssNrStyle
{
struct Look
{
    int style = 0;           // of the model
    std::string passes;      // styles of the other passes; empty: the same
    float strength = 1.0f, tone = 1.0f, colour = 1.0f, structure = 1.0f;
    float skin = -1.0f;      // under 0: as the rest
    float outlines = 0.0f;   // cleaned

    bool operator==(const Look& o) const
    {
        const auto near_ = [](float a, float b) { return std::fabs(a - b) < 0.005f; };
        return style == o.style && passes == o.passes && near_(strength, o.strength) && near_(tone, o.tone) && near_(colour, o.colour) &&
               near_(structure, o.structure) && ((skin < 0.0f && o.skin < 0.0f) || near_(skin, o.skin)) && near_(outlines, o.outlines);
    }

    // The model has to be built anew from the one to the other.
    bool Builds(const Look& o) const
    {
        return style != o.style || passes != o.passes || tone != o.tone || structure != o.structure || skin != o.skin;
    }
};

enum class Ask
{
    Style,
    Strength,
    Tone,
    Colour,
    Structure,
    Outlines,
    Skin, // after all the rest: what the whole picture was set to changed the faces as well
    Whole, // what was found, and what there was
    Done
};

enum class Answer
{
    Kept,
    Other,
    Same,
    Unseen // there is nothing to see between them: it was not asked
};

// On how much of the picture there has to be something to see, percent. A face a few steps away is no more than one or two.
constexpr double kSeen = 0.3;

class Quest
{
  public:
    // only: that alone, Done: all of it. fine: up to five pairs for each slider, in smaller and smaller steps around what is liked, and
    // not two or three in one large step.
    void Start(const Look& yours, Ask only = Ask::Done, bool fine = false)
    {
        *this = {};
        _yours = _kept = yours;
        _only = only, _fine = fine;
        _ask = only == Ask::Done ? Ask::Style : only;
        Begin();
    }

    // At another place: only what was found, and what there was.
    void Again(const Look& found, const Look& yours)
    {
        *this = {};
        _yours = yours, _kept = found;
        _ask = Ask::Whole;
        Begin();
    }

    bool On() const { return _ask != Ask::Done; }
    Ask Asking() const { return _ask; }
    const Look& Kept() const { return _kept; }
    const Look& Other() const { return _other; }
    const Look& Yours() const { return _yours; }
    int Round() const { return _round; } // asked so far
    bool Seen(Ask a) const { return _seen[(int) a]; } // there was something to see
    bool Changed() const { return !(_kept == _yours); }

    // Enough of it: on to the last question.
    void Enough()
    {
        // Of the whole picture: the faces are still to come.
        if (_only == Ask::Done && _ask < Ask::Skin)
            _ask = Ask::Skin, Begin();
        else if (_ask < Ask::Whole)
            _ask = Ask::Whole, Begin();
        else
            _ask = Ask::Done;
    }

    void Say(Answer a)
    {
        if (!On())
            return;

        if (a != Answer::Unseen)
            ++_round, _seen[(int) _ask] = true;

        if (_ask == Ask::Whole)
        {
            // No difference: nothing has to be changed for it.
            if (a == Answer::Other || a == Answer::Same || a == Answer::Unseen)
                _kept = _yours;

            _ask = Ask::Done;
            return;
        }

        const bool won = a == Answer::Other;

        if (_fine && _ask != Ask::Style && _ask != Ask::Outlines)
        {
            // What was not liked is not asked for again, and what was there before neither.
            const float there = Value(_kept), tried = Value(_other);
            _tried.push_back(won ? there : tried);
            _asked += a != Answer::Unseen ? 1 : 0;

            if (won)
                _kept = _other, _way = tried > there ? 1 : -1;

            if (_asked >= kFine || !Seek())
                Leave();

            return;
        }

        if (won)
            _kept = _other, ++_steps;

        if (_ask == Ask::Style)
        {
            ++_at;
            Next();
            return;
        }

        // Liked better: one more step the same way, once. Else the other way, if nothing was found on this one.
        if (won && _steps < 2)
        {
            if (Step(_way))
                return;
        }
        else if (_way > 0 && _steps == 0)
        {
            _way = -1;

            if (Step(_way))
                return;
        }

        Leave();
    }

    // What there are to be pictures of, the most urgent first: these two, and whatever comes after either answer.
    std::vector<Look> Wants() const
    {
        std::vector<Look> wants;
        auto add = [&](const Look& l)
        {
            if (std::find(wants.begin(), wants.end(), l) == wants.end())
                wants.push_back(l);
        };
        add(_kept);

        if (!On())
        {
            add(_yours);
            return wants;
        }

        add(_other);

        for (Answer a : { Answer::Same, Answer::Other })
        {
            Quest then = *this;
            then.Say(a);
            add(then._kept);

            if (then.On())
                add(then._other);
        }

        return wants;
    }

    static constexpr size_t kMost = 6; // Wants() has no more
    static constexpr int kFine = 5;

  private:
    void Begin()
    {
        _way = 1, _steps = 0, _at = 0;
        _tried.clear(), _asked = 0, _part = 1.0f;
        Next();
    }

    void Leave()
    {
        _ask = _only != Ask::Done ? Ask::Whole : (Ask) ((int) _ask + 1);
        Begin();
    }

    // The first one that is another one.
    void Next()
    {
        if (_ask == Ask::Style)
        {
            for (; _at < 3; ++_at)
            {
                _other = _kept;
                _other.style = _at, _other.passes.clear();

                // Of the three the one it began with is not asked for again.
                if (_at != _yours.style && !(_other == _kept))
                    return;
            }

            Leave();
        }
        else if (_ask == Ask::Whole)
        {
            _other = _yours;

            if (_other == _kept)
                _ask = Ask::Done;
        }
        else if (_ask == Ask::Outlines)
        {
            // On or off: what is between is hardly told apart.
            _other = _kept;
            _other.outlines = _kept.outlines > 0.0f ? 0.0f : 1.0f;
            _way = -1; // and that is all of it
        }
        else if (_fine)
        {
            if (!Seek())
                Leave();
        }
        else if (!Step(1))
        {
            _way = -1;

            if (!Step(-1))
                Leave();
        }
    }

    // Of the slider that is asked about. The skin goes with the rest until it is set.
    float Value(const Look& l) const
    {
        switch (_ask)
        {
        case Ask::Strength: return l.strength;
        case Ask::Tone: return l.tone;
        case Ask::Colour: return l.colour;
        case Ask::Structure: return l.structure;
        default: return l.skin < 0.0f ? l.structure : l.skin;
        }
    }

    // The next one worth looking at: on one side of what is liked, then on the other, then both at half the distance.
    bool Seek()
    {
        for (; _part > 0.2f; _part *= 0.5f)
            for (int way : { _way, -_way })
                if (Step(way, _part))
                {
                    const float v = Value(_other);

                    if (std::none_of(_tried.begin(), _tried.end(), [&](float t) { return std::fabs(t - v) < 0.03f; }))
                        return true;
                }

        return false;
    }

    bool Step(int way, float part = 1.0f)
    {
        const float by = part * (float) way;
        _other = _kept;

        switch (_ask)
        {
        case Ask::Strength: return Move(_other.strength, _kept.strength, 0.3f * by, 0.4f, 2.0f);
        case Ask::Tone: return Move(_other.tone, _kept.tone, 0.4f * by, 0.0f, 2.0f);
        case Ask::Colour: return Move(_other.colour, _kept.colour, 0.4f * by, 0.0f, 2.2f);
        case Ask::Structure: return Move(_other.structure, _kept.structure, 0.4f * by, 0.0f, 2.0f);
        case Ask::Skin: return Move(_other.skin, _kept.skin < 0.0f ? _kept.structure : _kept.skin, 0.5f * by, 0.0f, 2.0f);
        default: return false;
        }
    }

    // False: there is no room for a step that would be seen.
    static bool Move(float& to, float from, float by, float least, float most)
    {
        to = std::clamp(std::round((from + by) * 100.0f) / 100.0f, least, most);
        return std::fabs(to - from) >= std::fabs(by) * 0.5f;
    }

    Look _yours, _kept, _other;
    Ask _ask = Ask::Done;
    int _way = 1, _steps = 0, _at = 0, _round = 0;
    Ask _only = Ask::Done;
    bool _fine = false;
    std::vector<float> _tried; // of this slider
    int _asked = 0;
    float _part = 1.0f;        // of the large step
    bool _seen[(int) Ask::Done + 1] {};
};
} // namespace DlssNrStyle
