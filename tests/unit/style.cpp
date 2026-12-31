// "Help me choose the style" (dlssnr/DlssNr_StyleQuest.h), answered at random and by somebody who knows what they like.
#include "check.h"
#include <dlssnr/DlssNr_StyleQuest.h>
#include <algorithm>
#include <cmath>
#include <random>

using namespace DlssNrStyle;

static double Far(const Look& a, const Look& b)
{
    auto skin = [](const Look& l) { return l.skin < 0 ? l.structure : l.skin; };
    return (a.style != b.style) * 3 + std::fabs(a.strength - b.strength) * 2 + std::fabs(a.tone - b.tone) + std::fabs(a.colour - b.colour) +
           std::fabs(a.structure - b.structure) + std::fabs(skin(a) - skin(b)) * .7 + std::fabs(a.outlines - b.outlines);
}

int main()
{
    std::mt19937 r(1);
    auto within = [&](float a, float b) { return std::round((a + (b - a) * (float) (r() % 1000) / 1000.f) * 100) / 100; };

    for (int game = 0; game < 40000; ++game)
    {
        Look yours, taste;
        yours.style = (int) (r() % 3);
        yours.strength = within(0, 2), yours.tone = within(0, 2), yours.colour = within(0, 4), yours.structure = within(0, 2);
        yours.skin = r() % 2 ? -1 : within(0, 2), yours.outlines = r() % 2 ? 0 : within(0, 1);

        if (r() % 4 == 0)
            yours.passes = "1,2";

        taste = yours;
        taste.style = (int) (r() % 3), taste.strength = within(0, 2), taste.tone = within(0, 2), taste.colour = within(0, 2);
        taste.structure = within(0, 2), taste.skin = within(0, 2), taste.outlines = (float) (r() % 2);
        const bool any = game % 3 == 0; // answers without a reason

        Quest q;
        q.Start(yours, game % 4 == 0 ? Ask::Done : (Ask) (1 + r() % 5), game % 5 != 0);
        int duels = 0;

        while (q.On() && duels++ < 60)
        {
            CHECK(!(q.Kept() == q.Other())); // two pictures that are the same are no question
            const auto wants = q.Wants();
            CHECK(wants.size() >= 2 && wants.size() <= Quest::kMost);
            CHECK(wants[0] == q.Kept() && wants[1] == q.Other());
            const double a = Far(q.Kept(), taste), b = Far(q.Other(), taste);
            q.Say(any ? (Answer) (r() % 4) : std::fabs(a - b) < .05 ? Answer::Same : b < a ? Answer::Other : Answer::Kept);
        }

        CHECK(duels < 60); // it ends
        CHECK(any || Far(q.Kept(), taste) <= Far(yours, taste) + 1e-4); // and never worse than what it began with
    }

    return Over("style");
}
