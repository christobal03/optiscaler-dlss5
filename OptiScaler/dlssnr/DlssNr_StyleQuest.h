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
    Skin,
    Outlines,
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
    void Start(const Look& yours)
    {
        *this = {};
        _yours = _kept = yours;
        _ask = Ask::Style;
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
        if (_ask < Ask::Whole)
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

  private:
    void Begin()
    {
        _way = 1, _steps = 0, _at = 0;
        Next();
    }

    void Leave()
    {
        _ask = (Ask) ((int) _ask + 1);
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
        else if (!Step(1))
        {
            _way = -1;

            if (!Step(-1))
                Leave();
        }
    }

    bool Step(int way)
    {
        _other = _kept;

        switch (_ask)
        {
        case Ask::Strength: return Move(_other.strength, _kept.strength, 0.3f * way, 0.4f, 2.0f);
        case Ask::Tone: return Move(_other.tone, _kept.tone, 0.4f * way, 0.0f, 2.0f);
        case Ask::Colour: return Move(_other.colour, _kept.colour, 0.4f * way, 0.0f, 2.2f);
        case Ask::Structure: return Move(_other.structure, _kept.structure, 0.4f * way, 0.0f, 2.0f);
        case Ask::Skin: return Move(_other.skin, _kept.skin < 0.0f ? _kept.structure : _kept.skin, 0.5f * way, 0.0f, 2.0f);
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
    bool _seen[(int) Ask::Done + 1] {};
};
} // namespace DlssNrStyle
