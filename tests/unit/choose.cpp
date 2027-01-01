// "Help me choose" (dlssnr/DlssNr_Choose.h): what is put before the player, and that it ends.
#include "check.h"
#include <dlssnr/DlssNr_Choose.h>
#include <cmath>
#include <random>

using namespace DlssNrChoose;

// One between the choice and the cheaper one that was turned down.
static void Betweens(const Cost& cost)
{
    for (int pace : { 1, 2, 3, 4, 8 })
        for (int passes = 1; passes <= 3; ++passes)
            for (int size = 50; size <= 100; size += 5)
                for (int first = 50; first <= size; first += 5)
                {
                    Combo now { passes, passes < 2 || pace < passes ? size : first, size };
                    now.ms = cost.Of(now);

                    for (int cheaper : { 100, 80, 65, 50 })
                    {
                        const Room room { 15.7, 31.7, pace };
                        const Combo cheap { passes, std::min(first, cheaper), std::min(size, cheaper) };
                        auto frame = [&](const Combo& o) { return room.game + room.At(o, cost, PaceOf(o, pace)); };
                        Combo c;

                        if (!Between(now, cheap, cost, room, pace, c))
                            continue;

                        CHECK(c.passes == now.passes && c.size <= now.size && c.first <= now.first && c.size >= 50 && c.first >= 50);
                        CHECK(frame(c) < frame(now) * 0.98 && frame(c) > frame(cheap) && c.ms == cost.Of(c));
                        CHECK(c.first == c.size || (passes > 1 && pace >= passes));
                    }
                }

    // Silent Hill 2, 31/12: two whole passes, and the one with the first of them at half was not liked.
    Combo now { 2, 100, 100 }, c;
    now.ms = cost.Of(now);
    CHECK(Between(now, { 2, 50, 100 }, cost, { 15.7, 31.7, 4 }, 4, c) && c.passes == 2 && c.size == 100 && c.first == 80);
}

int main()
{
    // By steps: the two that were measured are kept, more never costs less, and the Lab of Kingdom Come comes out (the sizes of then were not the ones beside that cost less).
    {
        const Cost c = Cost::From(16.145, 5.692, { 2560, 1440 });
        CHECK(std::abs(c.One(100) - 16.145) < 0.01 && std::abs(c.One(50) - 5.692) < 0.01);
        const double seen[] = { 15.289, 13.877, 12.393, 10.551, 10.080, 8.452, 7.788, 6.699, 6.352 };

        for (int i = 0; i < 9; ++i)
            CHECK(c.One(95 - 5 * i) < seen[i] + 0.7 && c.One(95 - 5 * i) > seen[i] - 1.1 && c.One(95 - 5 * i) <= c.One(100 - 5 * i) + 1e-9);

        CHECK(Cost::From(1.0, 0.39).One(70) == Cost::From(1.0, 0.39, { 0, 0 }).One(70));
    }

    const Cost cost = Cost::From(16.14, 5.72);
    Betweens(cost);
    std::mt19937 r(3);
    std::uniform_real_distribution<double> u(0, 1);
    std::normal_distribution<double> doubt(0, .12);

    for (bool thorough : { false, true })
        for (int pace : { 1, 2, 3, 4, 6, 8 })
        {
            const auto all = Combos(cost, Room { 10.5, 31.7, pace }, thorough);

            for (const Combo& c : all)
                CHECK(c.passes >= 1 && c.passes <= 3 && c.size >= 25 && c.size <= 100 && std::isfinite(c.ms));

            if (all.size() < 2)
                continue;

            double lost = 0;
            const int games = 3000;

            for (int game = 0; game < games; ++game)
            {
                const double one = u(r) * 2 - 1, three = u(r) * 2 - 1, detail = u(r) * 3;
                auto liked = [&](const Combo& c) { return (c.passes == 1 ? one : c.passes == 3 ? three : 0) + detail * (c.size - 50) / 50.0; };
                Duels d;
                d.Start(all, thorough);
                int n = 0;

                while (d.On() && n++ < 14)
                {
                    CHECK(!(d.One() == d.Two()));
                    const double a = liked(d.One()) + doubt(r), b = liked(d.Two()) + doubt(r);
                    d.Say(std::fabs(a - b) < .15 ? Answer::Same : a > b ? Answer::One : Answer::Two);
                }

                CHECK(n < 14);
                double best = -9;

                for (const Combo& c : all)
                    best = std::max(best, liked(c));

                lost += best - liked(d.Best());
            }

            CHECK(lost / games < 0.35); // close to what they like best, on average
        }

    // The highest Speed that is still smooth to them, among those that are asked about.
    for (int most : { 2, 3, 4, 6, 8 })
        for (const auto& speeds : { std::vector<int> { 2, 3, 4, 6, 8 }, { 3, 4, 6, 8 }, { 4, 6, 8 }, { 6, 8 }, { 8 }, {} })
        {
            Speeds s;
            s.Start(speeds);
            int n = 0;

            while (s.On() && n++ < 5)
            {
                CHECK(s.Low() != s.High());
                s.Say(s.High() > most);
            }

            CHECK(n < 5);
        }

    // Those that are not fluid when they are played go from below, whatever was said before.
    for (const auto& speeds : { std::vector<int> { 2, 3, 4, 6 }, { 3, 4, 6 }, { 4, 6 }, { 6 }, {} })
        for (int fluid : { 2, 3, 4, 6, 8 })
            for (int most : { 2, 3, 4, 6, 8 })
            {
                Speeds s;
                s.Start(speeds);
                int n = 0;
                bool gone = false;

                while (s.On() && n++ < 12 && !gone)
                {
                    if (s.Low() < fluid)
                        gone = !s.Drop();
                    else if (s.High() >= fluid)
                        s.Say(s.High() > most);

                    CHECK(!s.On() || s.Low() < s.High());
                }

                CHECK(n < 12);
                // The first of those that are fluid, or a higher one that pleases as well.
                if (!speeds.empty() && speeds.size() > 1 && fluid <= 6 && !gone)
                    CHECK(s.Best() >= fluid || s.Best() == speeds.back());
            }

    // Behind for a while, and not for a moment, nor right after a change.
    {
        auto play = [](double fps, int uneven, double seconds, Keeps& k)
        {
            bool slow = false;

            for (double t = 0.0; t < seconds; t += 1.0 / 30.0)
                slow = k.Slow(1.0 / 30.0, true, fps, 30.0, uneven) || slow;

            return slow;
        };
        Keeps k;
        CHECK(!play(20.0, 0, 3.9, k)); // it settles
        CHECK(!play(30.0, 0, 20.0, k));
        CHECK(!play(20.0, 0, 2.5, k));
        CHECK(!play(29.9, 2, 20.0, k)); // uneven, but there: another frame is made of them
        CHECK(play(27.0, 0, 3.5, k));
        CHECK(!play(20.0, 0, 9.0, k)); // said once
        k.Anew();
        CHECK(!play(20.0, 0, 3.9, k));
        CHECK(play(29.0, 2, 4.0, k));
        k.Anew();
        CHECK(!k.Slow(100.0, false, 10.0, 30.0, 2) && !k.Slow(100.0, true, 10.0, 0.0, 2));
    }

    // Where the game is heavy: a minute in the street, then some seconds in front of a face.
    {
        Heavy h;
        double t = 0.0;
        CHECK(h.Get(t, 12.0) == 12.0);

        for (int i = 0; i < 100; ++i)
            h.Add(t += 0.5, i % 25 == 0 ? 60.0 : 21.0 + i % 3);

        for (int i = 0; i < 40; ++i)
            h.Add(t += 0.5, 12.0);

        CHECK(h.Get(t, 12.0) >= 21.0 && h.Get(t, 12.0) <= 24.0);
        CHECK(h.Get(t, 30.0) == 30.0 && h.Get(t, 5.0) == 12.5); // not less than now, nor without measure
        CHECK(h.Get(t + 170.0, 12.0) >= 12.0 && h.Get(t + 200.0, 12.0) == 12.0); // forgotten

        for (int i = 0; i < 2000; ++i)
            h.Add(t += 0.5, 14.0);

        CHECK(h.Get(t, 12.0) == 14.0);
        h.Clear();
        CHECK(h.Get(t, 12.0) == 12.0);
    }

    // What ran is measured, and what is said of the others follows it: three passes, 65 of 50, x4, 11.0 ms where more were reckoned.
    const Cost here = Cost::From(15.99, 6.22);
    Room room { 15.7, 31.7, 4 };
    const Combo ran { 3, 50, 65 };
    CHECK(room.At(ran, here, 4) > 12.0);
    const bool before = room.Fits({ 3, 50, 80 }, here);
    room.Measured(ran, here, 4, 11.03);
    CHECK(std::fabs(room.At(ran, here, 4) - 11.03) < 0.01 && room.Fits({ 3, 50, 80 }, here) == before);
    room.around = 1.0;
    room.Measured(ran, here, 1, 11.03);
    room.Measured(ran, here, 4, -1.0);
    CHECK(room.around == 1.0);

    // Silent Hill 2, 31/12: one whole pass on every frame takes 15.9 ms, the game 11.2. At 60 without frame generation nothing fits, with it all does.
    const Cost seen = CostOf({ 1, 100, 100 }, 1, 15.9);
    CHECK(std::fabs(seen.One(100) - 15.9) < 0.01);
    CHECK(Level(seen, { 11.2, 15.8, 4 }) == 0 && Level(seen, { 12.7, 31.7, 4 }) >= 4 && Level(seen, { 5.0, 15.8, 4 }) >= 2);
    // The same from other settings: three passes at 65, the first at 50, x4.
    CHECK(std::fabs(CostOf({ 3, 50, 65 }, 4, room.At(ran, here, 4)).One(100) - 15.99) < 0.4);

    for (int game = 2; game < 40; ++game)
        for (int frame = game; frame < 40; ++frame)
            CHECK(Level(seen, { (double) game, (double) frame, 4 }) <= Level(seen, { (double) game, frame + 1.0, 4 }) + 1);

    {
        // Where our corrections go by the size there is more room for the smaller ones, and none less for the whole.
        const auto cost = DlssNrChoose::Cost::From(16.0, 5.7, { 2560, 1440 });
        DlssNrChoose::Room a, b;
        a.game = b.game = 15.0, a.frame = b.frame = 31.0, a.pace = b.pace = 4, b.lighter = true;
        const DlssNrChoose::Combo whole { 2, 50, 100 }, less { 2, 50, 65 };
        CHECK(a.At(whole, cost, 4) == b.At(whole, cost, 4) && a.At(less, cost, 4) - b.At(less, cost, 4) > 1.0);
        CHECK(DlssNrChoose::Combos(cost, b, true).size() >= DlssNrChoose::Combos(cost, a, true).size());
    }
    return Over("choose");
}
