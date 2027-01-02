#pragma once

// "Help me choose the style": one setting at a time, a few versions of it side by side from the lowest to the highest, and then again closer
// around the one that is liked best. It begins at 100% each time, whatever was set. At the end what was found meets what there was before,
// without a word. The skin of the faces is a matter of its own, in front of a face: how marked it is, how strong DLSS 5 is on it, its colours, how soft.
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
    float skinStrength = 1.0f, skinColour = 1.0f, skinSoft = 0.0f; // on the skin only, over the rest (DlssNr_Skin_Dx12.h)

    bool operator==(const Look& o) const
    {
        const auto near_ = [](float a, float b) { return std::fabs(a - b) < 0.005f; };
        return style == o.style && passes == o.passes && near_(strength, o.strength) && near_(tone, o.tone) && near_(colour, o.colour) &&
               near_(structure, o.structure) && ((skin < 0.0f && o.skin < 0.0f) || near_(skin, o.skin)) && near_(outlines, o.outlines) &&
               near_(skinStrength, o.skinStrength) && near_(skinColour, o.skinColour) && near_(skinSoft, o.skinSoft);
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
    StrengthAgain, // the two that the others weigh on the most, close around what was chosen: only where something has changed since
    ColourAgain,
    Skin,        // of the faces, on its own: none of the others is asked about then
    SkinStrength,
    SkinColour,
    SkinSoft,
    Whole, // what was found, and what there was
    Done
};

// On how much of the picture there has to be something to see, percent. A face a few steps away is no more than one or two.
constexpr double kSeen = 0.3;

class Quest
{
  public:
    static constexpr int kSame = -1;     // no difference, or none of them: what there is stays
    static constexpr int kUnseen = -2;   // there is nothing to see between them: it was not asked
    static constexpr size_t kMost = 6;   // Wants() has no more
    static constexpr size_t kWide = 4;   // the first time of a setting; closer around what is liked: three

    // faces: the skin and nothing else. Otherwise all but that, and what is set for the skin stays. apart: where the skin is, is known here, and
    // DLSS 5 can be stronger or weaker on it.
    void Start(const Look& yours, bool faces = false, bool apart = true)
    {
        *this = {};
        _yours = yours, _faces = faces, _apart = apart;

        if (faces)
        {
            _kept = yours, _kept.skin = 1.0f;

            if (apart)
                _kept.skinStrength = _kept.skinColour = 1.0f, _kept.skinSoft = 0.0f;
        }
        else
            _kept.skin = yours.skin, _kept.skinStrength = yours.skinStrength, _kept.skinColour = yours.skinColour, _kept.skinSoft = yours.skinSoft;

        _ask = faces ? Ask::Skin : Ask::Style;
        Begin();
    }

    bool On() const { return _ask != Ask::Done; }
    Ask Asking() const { return _ask; }
    const Look& Kept() const { return _kept; }
    const Look& Yours() const { return _yours; }
    // The ones to choose from, from the lowest to the highest. Of the last question: what was found, and what there was.
    const std::vector<Look>& Options() const { return _options; }
    int KeptIndex() const { return (int) (std::find(_options.begin(), _options.end(), _kept) - _options.begin()); }
    int Turn() const { return _turn; }   // of this setting: 0 the wide one
    int Round() const { return _round; } // asked so far
    bool Seen(Ask a) const { return _seen[(int) a]; } // there was something to see
    bool Changed() const { return !(_kept == _yours); }

    // What one of them is set to, of what is asked about: of the sliders only.
    float ValueOf(const Look& l) const
    {
        switch (_ask)
        {
        case Ask::StrengthAgain:
        case Ask::Strength: return l.strength;
        case Ask::Tone: return l.tone;
        case Ask::ColourAgain:
        case Ask::Colour: return l.colour;
        case Ask::Structure: return l.structure;
        case Ask::SkinStrength: return l.skinStrength;
        case Ask::SkinColour: return l.skinColour;
        case Ask::SkinSoft: return l.skinSoft;
        default: return l.skin < 0.0f ? l.structure : l.skin; // it goes with the rest until it is set
        }
    }

    // Enough of it: on to the last question.
    void Enough()
    {
        if (_ask < Ask::Whole)
            _ask = Ask::Whole, Begin();
        else
            _ask = Ask::Done, _options.clear();
    }

    // Which one of how many.
    int Step() const { return _ask == Ask::Whole ? Steps() : (int) _ask + 1 - (_faces ? (int) Ask::Skin : 0); }
    int Steps() const { return !_faces ? (int) Ask::Skin + 1 : _apart ? 5 : 2; }

    // Of Options(), or kSame, or kUnseen.
    void Say(int which)
    {
        if (!On())
            return;

        if (which != kUnseen)
            ++_round, _seen[(int) _ask] = true;

        const bool one = which >= 0 && which < (int) _options.size();

        if (_ask == Ask::Whole)
        {
            // No difference: nothing has to be changed for it.
            _kept = one ? _options[(size_t) which] : _yours;
            _ask = Ask::Done, _options.clear();
            return;
        }

        if (one)
            _kept = _options[(size_t) which];

        // Where nobody sees a difference, a smaller one is not seen either.
        if (one && Slider() && _turn < 2)
        {
            ++_turn;

            if (Fill())
                return;
        }

        Leave();
    }

    // What there are to be pictures of, the most urgent first: these, and what comes next if it is likely (one of them) that is taken.
    std::vector<Look> Wants(int likely = kSame) const
    {
        std::vector<Look> wants;
        auto add = [&](const Look& l)
        {
            if (wants.size() < kMost && std::find(wants.begin(), wants.end(), l) == wants.end())
                wants.push_back(l);
        };
        add(_kept);

        if (!On())
        {
            add(_yours);
            return wants;
        }

        // From what there is outwards: two are enough to begin with.
        std::vector<Look> by = _options;
        const int kept = KeptIndex();
        std::stable_sort(by.begin(), by.end(), [&](const Look& a, const Look& b) { return Far(a, kept) < Far(b, kept); });

        for (const Look& l : by)
            add(l);

        Quest then = *this;
        then.Say(likely >= 0 ? likely : kept);

        for (const Look& l : then._options)
            add(l);

        return wants;
    }

  private:
    int Far(const Look& l, int kept) const { return std::abs((int) (std::find(_options.begin(), _options.end(), l) - _options.begin()) - kept); }
    bool Slider() const { return _ask == Ask::Strength || _ask == Ask::Tone || _ask == Ask::Colour || _ask == Ask::Structure || (_ask >= Ask::Skin && _ask <= Ask::SkinSoft); }

    void Begin()
    {
        // Once, and close at once.
        const bool again = _ask == Ask::StrengthAgain || _ask == Ask::ColourAgain;
        _turn = again ? 1 : 0;

        if ((again && !Shifted()) || !Fill())
            Leave();
    }

    // Something else was changed after it that changes how it looks.
    bool Shifted() const
    {
        const Look& then = _ask == Ask::StrengthAgain ? _atStrength : _atColour;
        return std::fabs(_kept.tone - then.tone) > 0.05f || std::fabs(_kept.structure - then.structure) > 0.05f || std::fabs(_kept.strength - then.strength) > 0.05f ||
               (_ask == Ask::StrengthAgain && std::fabs(_kept.colour - then.colour) > 0.05f);
    }

    void Leave()
    {
        if (_ask == Ask::Strength)
            _atStrength = _kept;
        else if (_ask == Ask::Colour)
            _atColour = _kept;

        if (_ask == Ask::Whole)
        {
            _ask = Ask::Done, _options.clear();
            return;
        }

        _ask = _ask == Ask::ColourAgain || (_ask == Ask::Skin && !_apart) ? Ask::Whole : (Ask) ((int) _ask + 1);
        Begin();
    }

    // False: there is nothing to choose from.
    bool Fill()
    {
        _options.clear();

        if (_ask == Ask::Style)
        {
            for (int i = 0; i < 3; ++i)
            {
                Look l = _kept;

                if (i != _kept.style)
                    l.style = i, l.passes.clear();

                _options.push_back(l);
            }
        }
        else if (_ask == Ask::Outlines)
        {
            // On or off: what is between is hardly told apart.
            Look l = _kept;
            l.outlines = _kept.outlines > 0.0f ? 0.0f : 1.0f;
            _options = { _kept, l };
            std::sort(_options.begin(), _options.end(), [](const Look& a, const Look& b) { return a.outlines < b.outlines; });
        }
        else if (_ask == Ask::Whole)
        {
            if (Changed())
                _options = { _kept, _yours };
        }
        else
        {
            const bool strength = _ask == Ask::Strength || _ask == Ask::StrengthAgain;
            static constexpr float kBy[4][3] = { { 0.3f, 0.15f, 0.05f }, { 0.4f, 0.2f, 0.1f }, { 0.5f, 0.25f, 0.1f }, { 0.35f, 0.2f, 0.1f } };
            const float by = kBy[strength ? 0 : _ask == Ask::Skin ? 2 : _ask == Ask::SkinSoft ? 3 : 1][std::clamp(_turn, 0, 2)];
            const float least = strength ? 0.4f : 0.0f, now = ValueOf(_kept);
            const float most = _ask == Ask::Colour || _ask == Ask::ColourAgain ? 2.2f : _ask == Ask::SkinSoft ? 1.0f : 2.0f;
            std::vector<float> at { now };

            // One lower, one higher, and the first time as many more as there is room for.
            for (int step : { -1, 1, 2, -2, 3, -3 })
            {
                if (at.size() >= (_turn == 0 ? kWide : 3) || (_turn > 0 && std::abs(step) > 1))
                    break;

                const float v = std::clamp(std::round((now + by * (float) step) * 100.0f) / 100.0f, least, most);

                if ((v - now) * (float) step > 0.0f && std::all_of(at.begin(), at.end(), [&](float a) { return std::fabs(a - v) >= by * 0.5f - 0.001f; }))
                    at.push_back(v);
            }

            std::sort(at.begin(), at.end());

            for (float v : at)
                _options.push_back(v == now ? _kept : With(v));
        }

        return _options.size() > 1;
    }

    Look With(float v) const
    {
        Look l = _kept;
        (_ask == Ask::Strength || _ask == Ask::StrengthAgain ? l.strength : _ask == Ask::Tone ? l.tone : _ask == Ask::Colour || _ask == Ask::ColourAgain ? l.colour : _ask == Ask::Structure ? l.structure :
         _ask == Ask::SkinStrength ? l.skinStrength : _ask == Ask::SkinColour ? l.skinColour : _ask == Ask::SkinSoft ? l.skinSoft : l.skin) = v;
        return l;
    }

    Look _yours, _kept;
    Look _atStrength, _atColour; // as all of it was when these were chosen
    std::vector<Look> _options;
    Ask _ask = Ask::Done;
    int _turn = 0, _round = 0;
    bool _faces = false, _apart = true;
    bool _seen[(int) Ask::Done + 1] {};
};
} // namespace DlssNrStyle
