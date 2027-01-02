// "Help me choose the style" (dlssnr/DlssNr_StyleQuest.h), answered at random and by somebody who knows what they like.
#include "check.h"
#include <dlssnr/DlssNr_StyleQuest.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <random>

using namespace DlssNrStyle;

static double Far(const Look& a, const Look& b)
{
    auto skin = [](const Look& l) { return l.skin < 0 ? l.structure : l.skin; };
    return (a.style != b.style) * 3 + std::fabs(a.strength - b.strength) * 2 + std::fabs(a.tone - b.tone) + std::fabs(a.colour - b.colour) +
           std::fabs(a.structure - b.structure) + std::fabs(skin(a) - skin(b)) * .7 + std::fabs(a.outlines - b.outlines) +
           std::fabs(a.skinStrength - b.skinStrength) + std::fabs(a.skinColour - b.skinColour) + std::fabs(a.skinSoft - b.skinSoft);
}

int main()
{
    std::mt19937 r(1);
    auto within = [&](float a, float b) { return std::round((a + (b - a) * (float) (r() % 1000) / 1000.f) * 100) / 100; };
    auto at = [](const Quest& q) { std::vector<int> v; for (const Look& l : q.Options()) v.push_back((int) std::lround(q.ValueOf(l) * 100)); return v; };
    auto nearest = [](const Quest& q, const Look& taste)
    {
        int best = q.KeptIndex();

        for (int i = 0; i < (int) q.Options().size(); ++i)
            if (Far(q.Options()[(size_t) i], taste) < Far(q.Options()[(size_t) best], taste) - 1e-5)
                best = i;

        return best;
    };
    int most = 0, mostFaces = 0;
    double off = 0, offSkin = 0;

    for (int game = 0; game < 40000; ++game)
    {
        Look yours, taste;
        yours.style = (int) (r() % 3);
        yours.strength = within(0, 2), yours.tone = within(0, 2), yours.colour = within(0, 4), yours.structure = within(0, 2);
        yours.skin = r() % 2 ? -1 : within(0, 2), yours.outlines = r() % 2 ? 0 : within(0, 1);

        yours.skinStrength = within(0, 2), yours.skinColour = within(0, 2), yours.skinSoft = within(0, 1);

        if (r() % 4 == 0)
            yours.passes = "1,2";

        taste.style = (int) (r() % 3), taste.strength = within(.7f, 1.6f), taste.tone = within(.6f, 1.8f), taste.colour = within(.6f, 1.8f);
        taste.structure = within(.6f, 1.8f), taste.outlines = (float) (r() % 2);
        const bool any = game % 3 == 0, faces = game % 4 == 0, apart = game % 8 == 0; // any: answers without a reason

        if (faces)
            taste = yours, taste.skin = within(.5f, 2);

        if (!faces)
            taste.skin = yours.skin, taste.skinStrength = yours.skinStrength, taste.skinColour = yours.skinColour, taste.skinSoft = yours.skinSoft;
        else if (apart)
            taste.skinStrength = within(.3f, 1.8f), taste.skinColour = within(.3f, 1.8f), taste.skinSoft = within(0, 1);

        Quest q;
        q.Start(yours, faces, apart);
        CHECK(q.On() && !(q.Kept() == yours && !faces && yours.strength != 1.0f)); // not from what there was
        int asked = 0;

        while (q.On() && asked++ < 40)
        {
            const auto& o = q.Options();
            CHECK(o.size() >= 2 && o.size() <= Quest::kWide && q.KeptIndex() < (int) o.size() && q.Step() >= 1 && q.Step() <= q.Steps());
            CHECK(!faces || q.Asking() >= Ask::Skin);
            CHECK(faces || q.Asking() < Ask::Skin || q.Asking() == Ask::Whole);
            CHECK(apart || q.Asking() <= Ask::Skin || q.Asking() == Ask::Whole);

            if (q.Turn() == 0 && q.Asking() >= Ask::Strength && q.Asking() <= Ask::Structure)
                CHECK(q.ValueOf(q.Kept()) == 1.0f); // at 100%, whatever was set

            for (size_t i = 0; i < o.size(); ++i)
                for (size_t k = i + 1; k < o.size(); ++k)
                    CHECK(!(o[i] == o[k])); // two pictures that are the same are no question

            if ((q.Asking() >= Ask::Strength && q.Asking() <= Ask::Structure) || (q.Asking() >= Ask::Skin && q.Asking() <= Ask::SkinSoft))
                for (size_t i = 1; i < o.size(); ++i)
                    CHECK(q.ValueOf(o[i]) > q.ValueOf(o[i - 1])); // from the lowest to the highest

            const auto wants = q.Wants((int) (r() % o.size()));
            CHECK(wants.size() >= 2 && wants.size() <= Quest::kMost && wants[0] == q.Kept());

            for (const Look& l : o)
                CHECK(std::find(wants.begin(), wants.end(), l) != wants.end());

            q.Say(any ? (int) (r() % (o.size() + 2)) - 2 : nearest(q, taste));
        }

        CHECK(asked < 40); // it ends
        CHECK(any || Far(q.Kept(), taste) <= Far(yours, taste) + 1e-4); // never worse than what there was: that is the last question

        if (faces)
        {
            mostFaces = std::max(mostFaces, q.Round());
            CHECK(apart || q.Round() <= 4);

            if (apart && !any && !(q.Kept() == yours))
                offSkin = std::max({ offSkin, (double) std::fabs(q.Kept().skinStrength - taste.skinStrength), (double) std::fabs(q.Kept().skinColour - taste.skinColour),
                                     (double) std::fabs(q.Kept().skinSoft - taste.skinSoft) });
            CHECK(q.Kept().tone == yours.tone && q.Kept().style == yours.style && q.Kept().passes == yours.passes);
        }
        else
        {
            most = std::max(most, q.Round());
            CHECK(q.Kept().skin == yours.skin && q.Kept().skinStrength == yours.skinStrength && q.Kept().skinColour == yours.skinColour && q.Kept().skinSoft == yours.skinSoft);
        }

        if (!any && faces)
            offSkin = std::max(offSkin, (double) std::fabs((q.Kept().skin < 0 ? q.Kept().structure : q.Kept().skin) - taste.skin));
        else if (!any && !(q.Kept() == yours))
            off = std::max({ off, (double) std::fabs(q.Kept().tone - taste.tone), (double) std::fabs(q.Kept().colour - taste.colour) });
    }

    printf("everything: %d questions at most, %.0f %% off at most; faces: %d, %.0f %%\n", most, off * 100, mostFaces, offSkin * 100);
    CHECK(most <= 17 && off <= 0.101 && mostFaces <= 13 && offSkin <= 0.131);

    // As it is told: 60, 100, 140, 180; then 120, 140, 160; then 110, 120, 130.
    {
        Look yours;
        yours.colour = 0.2f;
        Quest q;
        q.Start(yours);

        while (q.Asking() != Ask::Colour)
            q.Say(Quest::kSame);

        CHECK((at(q) == std::vector { 60, 100, 140, 180 }) && q.KeptIndex() == 1);
        q.Say(2);
        CHECK((at(q) == std::vector { 120, 140, 160 }) && q.KeptIndex() == 1);
        q.Say(0);
        CHECK((at(q) == std::vector { 110, 120, 130 }));
        q.Say(1);

        while (q.Asking() != Ask::Whole)
            q.Say(Quest::kSame);

        CHECK(q.Options().size() == 2 && q.Kept().colour == 1.2f && q.Options()[1] == yours);
        q.Say(1);
        CHECK(!q.On() && q.Kept() == yours); // what there was is liked better
        // A face: only its skin, from 100% as well.
        yours.skin = 1.8f;
        q.Start(yours, true);
        CHECK((at(q) == std::vector { 50, 100, 150, 200 }) && q.Kept().colour == 0.2f);
        q.Say(Quest::kSame);
        CHECK(q.Asking() == Ask::SkinStrength && (at(q) == std::vector { 60, 100, 140, 180 }));
        q.Say(0);
        CHECK((at(q) == std::vector { 40, 60, 80 }));
        q.Say(1);
        q.Say(1);
        q.Say(Quest::kSame);
        CHECK(q.Asking() == Ask::SkinSoft && (at(q) == std::vector { 0, 35, 70, 100 }) && q.Step() == 4 && q.Steps() == 5);
        q.Say(1);
        CHECK((at(q) == std::vector { 15, 35, 55 }));
    }

    // What was changed after the strength was chosen makes it look another way: once more, close around it. With nothing changed, not.
    for (int tone : { 1, 2 })
    {
        Quest q;
        q.Start({});
        bool strength = false, colour = false;

        while (q.On())
        {
            strength |= q.Asking() == Ask::StrengthAgain, colour |= q.Asking() == Ask::ColourAgain;

            if (q.Asking() == Ask::StrengthAgain)
                CHECK((at(q) == std::vector { 85, 100, 115 }));

            q.Say(q.Asking() == Ask::Tone && q.Turn() == 0 ? tone : Quest::kSame);
        }

        CHECK(strength == (tone == 2) && !colour);
    }

    // Enough: the last question, and then it is over.
    {
        Look yours;
        yours.tone = 1.5f;
        Quest q;
        q.Start(yours);
        q.Say(1);
        q.Enough();
        CHECK(q.Asking() == Ask::Whole);
        q.Enough();
        CHECK(!q.On());
        q.Start({});
        q.Enough();
        CHECK(!q.On()); // nothing was changed: nothing to ask
    }

    return Over("style");
}
