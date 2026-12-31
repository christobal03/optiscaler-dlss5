// "Help me choose" (dlssnr/DlssNr_Choose.h): what is put before the player, and that it ends.
#include "check.h"
#include <dlssnr/DlssNr_Choose.h>
#include <cmath>
#include <random>

using namespace DlssNrChoose;

int main()
{
    const Cost cost = Cost::From(16.14, 5.72);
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

    return Over("choose");
}
