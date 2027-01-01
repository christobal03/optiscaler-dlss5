// A scene that becomes too heavy from one frame to the next (dlssnr/DlssNr_Hurry.h): how long it is late, with what is looked at once a second
// alone, and with every frame looked at. A graphics card of arithmetic, with the costs of A Plague Tale on an RTX 3070 (01/01).
#include "check.h"
#include <dlssnr/DlssNr_AutoSize.h>
#include <dlssnr/DlssNr_Even.h>
#include <dlssnr/DlssNr_Hurry.h>
#include <dlssnr/DlssNr_Sizes.h>
#include <deque>
#include <functional>

using namespace DlssNrAuto;

struct Run
{
    double late = 0.0; // seconds that were lost, all late frames together
    double until = 0.0; // the last late frame after the scene changed, seconds
    int changes = 0, pace = 0, calls = 0;
};

static Run Play(const std::function<double(double)>& game, double seconds, double from, bool hurry, int passes = 2, bool sizes = true, double stall = 0.0)
{
    constexpr double budget = 1000.0 / 30.0, carried = 7.0;
    const DlssNrSizes::Size picture { 2560, 1440 };
    const double whole = DlssNrSizes::Cost(picture);
    auto part = [&](int level) { return DlssNrSizes::Cost(DlssNrSizes::Of(picture, SizeController::kPart[level])) / whole; };
    Controller speed;
    SizeController size;
    FrameMeter meter;
    Hurry fast;
    speed.Start(4, 8);
    Run r;
    double clock = 0.0, read = 0.0, load = 60.0, quarter = 0.0, busy = 0.0, costGame = game(0.0);
    std::deque<std::pair<double, double>> second; // what the driver says is the mean of one
    int turn = 0;
    bool cut = false;
    double lateFor = 0.0;

    while (clock < seconds)
    {
        const double one = 11.2 * part(size.Level()), all = one * (passes - 0.42);
        const int pace = speed.Pace(), step = turn++ % pace;
        // Each on a frame of its own, or in halves on two.
        const double work = game(clock) + carried + (cut && pace >= 2 * passes ? (step < 2 ? one * 0.5 : step < 2 * passes ? (all - one) / (passes - 1) * 0.5 : 0.0)
                                                     : step < 1 ? one : step < passes ? (all - one) / (passes - 1) : 0.0);
        // V-Sync at 60: what misses its turn waits for the next.
        double ms = std::max(budget, std::ceil(work / (budget * 0.5) - 0.02) * budget * 0.5);

        // The disk: nothing to do with any of it.
        if (stall > 0.0 && std::fmod(clock, 20.0) < ms * 0.001)
            ms += stall;

        meter.Add(ms * 0.001, step == 0);
        second.push_back({ ms, work });
        clock += ms * 0.001, read += ms * 0.001, quarter += ms * 0.001;
        busy = 0.0;
        double span = 0.0;

        for (const auto& s : second)
            span += s.first, busy += s.second;

        while (span > 1000.0 && second.size() > 1)
            span -= second.front().first, busy -= second.front().second, second.pop_front();

        if (ms > budget * 1.1 && clock > from)
            r.late += (ms - budget) * 0.001, r.until = clock - from;

        const double now = std::min(100.0 * busy / std::max(span, 1.0), 100.0);

        if (hurry && quarter >= 0.25)
            quarter = 0.0, load = now;

        if (hurry && fast.Frame(ms, budget, load))
        {
            ++r.calls;
            const double is = std::max(costGame, fast.Mean() * load * 0.01 - carried - all / pace);
            const int enough = EnoughPace(pace, budget, is, carried, all);
            const bool sized = sizes && !size.AtFloor() && (enough >= 6 || is + carried + one > budget * 0.97) && size.Jump(), faster = speed.Jump(enough);
            const bool halves = !cut && speed.Pace() >= 2 * passes && is + carried + one > budget * 0.97;
            cut = cut || halves;
            r.changes += sized + faster + halves;
            continue;
        }

        if (read < 1.0)
            continue;

        load = now;
        costGame = costGame * 0.8 + game(clock) * 0.2;
        const auto m = meter.Read();
        const double since = read;
        read = 0.0;

        if (!m.valid)
            continue;

        Longest f { budget, costGame, carried, carried + (cut && pace >= 2 * passes ? one * 0.5 : one), m.uneven, load, m.slowMs };
        const bool late = f.Late() || (m.fps < 30.0 * 0.955 && load >= 80.0);
        lateFor = late ? lateFor + since : 0.0;

        if (!cut && pace >= 2 * passes)
        {
            if (lateFor >= 1.5)
                cut = true, lateFor = -3.0, ++r.changes;

            continue;
        }

        const int was = size.Level();
        auto ratio = [&](int l) { return part(l) / part(was); };
        const bool moved = sizes && size.Sample(since, load, 95.0, all / pace, m.fps, pace <= 4, ratio, late, was == 0 || !f.TooLong(ratio(was - 1)));
        r.changes += moved;

        if (!moved && !(sizes && !size.AtFloor() && (load > 95.0 || late)))
            r.changes += speed.Sample(since, late ? std::max(load, 95.5) : load, 95.0, 8, all, m.fps, passes, 4, f.TooLong());
    }

    r.pace = speed.Pace();
    return r;
}

int main()
{
    struct { const char* name; std::function<double(double)> game; int passes; bool sizes; } scenes[] = {
        { "13 to 19 ms, 2 passes", [](double t) { return t < 20.0 ? 13.0 : 19.0; }, 2, true },
        { "13 to 23 ms, 2 passes", [](double t) { return t < 20.0 ? 13.0 : 23.0; }, 2, true },
        { "13 to 23 ms, no sizes", [](double t) { return t < 20.0 ? 13.0 : 23.0; }, 2, false },
        { "13 to 24 ms, 3 passes", [](double t) { return t < 20.0 ? 13.0 : 24.0; }, 3, true },
        { "13 to 24, no sizes, 3", [](double t) { return t < 20.0 ? 13.0 : 24.0; }, 3, false },
        { "up and down every 15 s", [](double t) { return std::fmod(t, 30.0) < 15.0 ? 13.0 : 22.0; }, 2, true },
    };

    for (const auto& s : scenes)
    {
        const Run slow = Play(s.game, 80, 15, false, s.passes, s.sizes), fast = Play(s.game, 80, 15, true, s.passes, s.sizes);
        printf("%-24s lost %.2f s, late until %4.1f s after, %d changes  ->  %.2f s, %4.1f s, %d changes, x%d, asked %d times\n", s.name, slow.late, slow.until - 5.0, slow.changes, fast.late,
               fast.until - 5.0, fast.changes, fast.pace, fast.calls);
        CHECK(fast.late <= slow.late + 0.001);
    }

    // A stall now and then is the game's: nothing is done for it.
    const Run calm = Play([](double) { return 13.0; }, 120, 0, true, 2, true, 60.0);
    CHECK(calm.calls == 0 && calm.changes == 0);

    // A few frames are enough, and not one.
    Hurry h;
    int after = -1;
    for (int i = 0; i < 20 && after < 0; ++i)
        if (h.Frame(44.0, 33.3, 90.0))
            after = i;
    printf("it speaks up after %d frames of 44 ms\n", after + 1);
    CHECK(after >= 2 && after <= 4);
    Hurry one;
    CHECK(!one.Frame(240.0, 33.3, 90.0) && !one.Frame(60.0, 33.3, 90.0) && !one.Frame(33.0, 33.3, 90.0) && !one.Frame(33.6, 33.3, 90.0));
    Hurry turns;
    for (int i = 0; i < 200; ++i)
        CHECK(!turns.Frame(i % 2 == 0 ? 41.0 : 27.0, 33.3, 90.0));
    Hurry idle;
    for (int i = 0; i < 200; ++i)
        CHECK(!idle.Frame(50.0, 33.3, 40.0)); // the processor, then
    return Over("hurry");
}
