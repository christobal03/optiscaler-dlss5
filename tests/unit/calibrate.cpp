// Calibrate with sizes beside Speed (dlssnr/DlssNr_Calibrate.h), with what was measured in A Plague Tale on an RTX 3070 on 01/01.
#include "check.h"
#define DLSSNR_ALONE
#include <dlssnr/DlssNr_Calibrate.h>

using namespace DlssNrCalibrate;
using DlssNrCosts::Tried;

static std::vector<Tried> Measured(const Set& base, bool sizes)
{
    std::vector<Tried> all;
    const double mean = 13.63, longest = 18.21;
    auto add = [&](What what, int value, double m, double l, double picture, double detail)
    { all.push_back({ what, value, 0, mean + m, longest + l, mean, longest, picture, detail }); };
    add(What::Yours, 0, 0, 0, 1, 101);
    add(What::Best, 0, 13.15, 8.69, 0, 100);
    add(What::Periphery, 1, -0.73, -0.66, 6, 97);
    add(What::Periphery, 2, -1.54, -2.76, 4, 96);
    add(What::Periphery, 3, -3.63, -5.56, 7, 96);
    add(What::Speed, 2, 6.28, 6.42, 0, 100);
    add(What::Speed, 3, 1.38, 6.62, 1, 102);
    add(What::Speed, 6, -1.49, 0.47, 2, 103);
    add(What::Speed, 8, -3.03, 0.73, 2, 102);

    if (sizes)
    {
        // Half a pass of it on the longest frame; the picture as it was at 90 % an hour before, and from there.
        add(What::Scale, DlssNrCosts::Smaller(base.scale, 85), -1.9, -1.9, 14, 90);
        add(What::Scale, DlssNrCosts::Smaller(base.scale, 70), -3.6, -3.7, 20, 86);
    }

    return all;
}

int main()
{
    Goal goal;
    goal.passes = 2, goal.fps = 30.0, goal.maxPace = 8, goal.wish = 4, goal.sizes = true, goal.scale = 100, goal.firstAt = 50;
    const Set base = Base(goal);
    CHECK(base.pace == 4 && base.cut && base.scale == 100);

    for (double game : { 12.0, 18.0, 20.0, 22.0, 24.0 })
        for (bool sizes : { false, true })
        {
            Known k = Sort(goal, base, game, Measured(base, sizes));
            Fill(k);
            Derive(k);
            Search search;
            search.Start(k, game, nullptr);

            // The graphics card: what fits on average and on its longest frame is smooth.
            const Search::Try* got = nullptr;

            while (const auto* t = search.Next())
            {
                Flow::Read r;
                const bool over = game + t->mean > 33.3, late = game + t->longest > 34.5;
                r.seconds = 6.0, r.frames = 180, r.fps = over ? 33300.0 / (game + t->mean) / 1.11 : 30.0, r.late = late ? 30.0 : 0.0, r.load = std::min((game + t->mean) * 3.0, 100.0);
                const bool holds = Holds(r, goal, true) == Hold::Yes;

                if (search.Went(r, holds, 0.0, 0.0))
                {
                    got = t;
                    break;
                }
            }

            printf("game %.0f ms, %s: %s\n", game, sizes ? "with sizes " : "Speed alone", got != nullptr ? Words(got->set).c_str() : "nothing");

            if (sizes && game <= 20.0)
                CHECK(got != nullptr && got->set.pace <= goal.wish);

            if (got != nullptr)
                CHECK(got->set.scale <= base.scale && got->set.scale >= 70 && got->set.firstAt == base.firstAt);
        }

    // Nothing known of a size: it is not chosen. And only those two there are.
    Known k = Sort(goal, base, 18.0, Measured(base, false));
    Derive(k);
    Set s = base;
    s.scale = 85;
    CHECK(!Work(k, s).possible);
    k = Sort(goal, base, 18.0, Measured(base, true));
    Derive(k);
    CHECK(Work(k, s).possible && Work(k, s).mean < Work(k, base).mean && Work(k, s).harm > Work(k, base).harm);
    s.scale = 90;
    CHECK(!Work(k, s).possible);
    return Over("calibrate");
}
