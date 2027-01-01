// The size of DLSS 5 by itself (dlssnr/DlssNr_AutoSize.h), on a graphics card of arithmetic.
#include "check.h"
#include <dlssnr/DlssNr_AutoSize.h>
#include <dlssnr/DlssNr_Sizes.h>
#include <deque>
#include <random>

using namespace DlssNrAuto;

struct Card
{
    double fps = 30.0, pace = 1.0; // thirty drawn, sixty shown
    DlssNrSizes::Size picture { 2560, 1440 };
    std::deque<double> lately;

    double Pass(int level) const { return DlssNrSizes::Cost(DlssNrSizes::Of(picture, SizeController::kPart[level])); }
    double Model(int level) const { return Pass(level) / pace; }
    // As the driver says it: the mean of the last second.
    double Load(double game, int level)
    {
        lately.push_back(std::min((game + Model(level)) * fps / 10.0, 100.0));

        if (lately.size() > 2)
            lately.pop_front();

        double sum = 0.0;

        for (double l : lately)
            sum += l;

        return sum / (double) lately.size();
    }
};

int main()
{
    const double half = 0.5;
    auto run = [&](auto&& game, double seconds, double pace, int* changes, double* above, int* most)
    {
        Card card;
        card.pace = pace;
        SizeController c;
        *changes = 0, *above = 0.0, *most = 0;

        for (double t = 0.0; t < seconds; t += half)
        {
            const double g = game(t), load = card.Load(g, c.Level());
            *above += (g + card.Model(c.Level())) * card.fps > 1000.0 ? half : 0.0;
            *changes += c.Sample(half, load, 95.0, card.Model(c.Level()), card.fps, true, [&](int l) { return card.Pass(l) / card.Pass(c.Level()); });
            *most = std::max(*most, c.Level());
        }

        return c.Level();
    };

    int changes, most;
    double above;

    // Plenty of room, and it stays.
    CHECK(run([](double) { return 12.0; }, 300, 1, &changes, &above, &most) == 0 && changes == 0);
    // Too much at once: in two seconds it is down, in one go, and stays.
    CHECK(run([](double) { return 22.0; }, 120, 1, &changes, &above, &most) == 2 && changes == 1 && above <= 2.5);
    // A little too much: one step is enough.
    CHECK(run([](double) { return 17.0; }, 120, 1, &changes, &above, &most) == 1 && changes == 1);
    // A heavy scene of twenty seconds, and back.
    CHECK(run([](double t) { return t > 30 && t < 50 ? 22.0 : 12.0; }, 120, 1, &changes, &above, &most) == 0 && changes <= 3 && above <= 2.5 && most == 2);
    // Never enough: at the smallest one, and no to and fro.
    CHECK(run([](double) { return 30.0; }, 120, 1, &changes, &above, &most) == 2 && changes == 1);
    // To and fro every eight seconds: it gives up trying the larger one so often.
    run([](double t) { return std::fmod(t, 16.0) < 8.0 ? 21.5 : 12.0; }, 600, 1, &changes, &above, &most);
    CHECK(changes <= 45);

    // Anything at all: never out of its bounds, never more often than it may.
    std::mt19937 dice(7);

    for (int round = 0; round < 200; ++round)
    {
        SizeController c;
        double since = 1e9;

        for (int i = 0; i < 2000; ++i)
        {
            const double load = (double) (dice() % 110) - 5.0;
            since += half;

            if (c.Sample(half, load, 60.0 + dice() % 40, (double) (dice() % 20), (double) (dice() % 140), dice() % 3 != 0, [&](int l) { return SizeController::kPart[l] / c.Part(); }))
            {
                CHECK(since >= SizeController::kSettle);
                since = 0.0;
            }

            CHECK(c.Level() >= 0 && c.Level() < SizeController::kLevels);
        }
    }

    // While Speed is above what is set it does not grow.
    {
        SizeController c;
        auto same = [](int l) { return SizeController::kPart[l]; };

        for (int i = 0; i < 10; ++i)
            c.Sample(half, 100.0, 95.0, 8.0, 60.0, true, same);

        CHECK(c.AtFloor());

        for (int i = 0; i < 400; ++i)
            CHECK(!c.Sample(half, 20.0, 95.0, 4.0, 60.0, false, same));
    }

    // No larger than what all of it is made for.
    SizeController top;
    top.SetTop(2);
    CHECK(top.Sample(1.0, 50.0, 95.0, 4.0, 30.0, true, [](int) { return 1.0; }) && top.Level() == 2 && top.AtTop());
    for (int i = 0; i < 60; ++i)
        CHECK(!top.Sample(1.0, 20.0, 95.0, 4.0, 30.0, true, [](int) { return 1.0; }));
    top.SetTop(0);
    int up = 0;
    for (int i = 0; i < 60; ++i)
        up += top.Sample(1.0, 20.0, 95.0, 4.0, 30.0, true, [](int) { return 1.0; });
    CHECK(up == 2 && top.Level() == 0);

    // Our corrections go by the smaller size where that is what it mostly works at, and behind a loading only.
    Settled settled;
    for (int i = 0; i < 20; ++i)
        settled.Sample(1.0, true, false);
    CHECK(!settled.Loading() && !settled.On()); // too soon to say
    for (int i = 0; i < 40; ++i)
        settled.Sample(1.0, i % 10 != 0, false);
    CHECK(!settled.On() && settled.Loading() && settled.On() && !settled.Loading());
    for (int i = 0; i < 100; ++i)
        settled.Sample(1.0, true, i % 3 == 0); // room now and then is not room
    CHECK(!settled.Loading() && settled.On());
    for (int i = 0; i < 300; ++i)
        settled.Sample(1.0, true, true);
    CHECK(settled.Loading() && !settled.On());
    for (int i = 0; i < 100; ++i)
        settled.Sample(1.0, i % 2 == 0, true);
    CHECK(!settled.Loading() && !settled.On());

    return Over("autosize");
}
