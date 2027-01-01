// Frames that come late at a load that looks fine (dlssnr/DlssNr_Even.h), with Auto and the size by itself: a graphics card of arithmetic,
// with the costs of A Plague Tale on an RTX 3070 (01/01, 15:10: 27 and 41 ms in turn at 88 %).
#include "check.h"
#include <dlssnr/DlssNr_Auto.h>
#include <dlssnr/DlssNr_AutoSize.h>
#include <dlssnr/DlssNr_Even.h>
#include <dlssnr/DlssNr_Sizes.h>
#include <functional>
#include <vector>

using namespace DlssNrAuto;

struct Run
{
    double late = 0.0;     // of the frames, percent, after the first ten seconds
    double size = 0.0;     // on average
    int changes = 0, pace = 0;
    bool cut = false;
};

static Run Play(const std::function<double(double)>& game, double seconds, bool knows, bool sizes)
{
    constexpr double budget = 1000.0 / 30.0, carried = 7.6;
    const DlssNrSizes::Size picture { 2560, 1440 };
    const double whole = DlssNrSizes::Cost(picture);
    auto part = [&](int level) { return DlssNrSizes::Cost(DlssNrSizes::Of(picture, SizeController::kPart[level])) / whole; };
    Controller speed;
    SizeController size;
    FrameMeter meter;
    speed.Start(4, 8);
    Run r;
    double clock = 0.0, read = 0.0, busy = 0.0, over = 0.0, lateFor = 0.0, sizeSum = 0.0, all = 0.0;
    int turn = 0, count = 0, lates = 0;

    while (clock < seconds)
    {
        const double k = part(size.Level());
        // The first pass on the smaller picture, and the second one: each on a frame of its own, or in halves on two.
        const double passes[2] = { 6.5 * k, 11.2 * k };
        const int pace = speed.Pace(), step = turn++ % pace;
        double work = game(clock) + carried;

        if (r.cut && pace >= 4)
            work += step == 0 ? passes[1] * 0.5 : step == pace - 1 ? passes[1] * 0.5 : step == pace / 2 - 1 || step == pace / 2 ? passes[0] * 0.5 : 0.0;
        else
            work += step == 0 ? passes[1] : step == pace / 2 ? passes[0] : 0.0;

        // What is late is made up for by the next, as far as it goes.
        const double ms = std::max(budget - over, work);
        over = std::max(over + ms - budget, 0.0) * 0.5;
        meter.Add(ms * 0.001, step == 0);
        busy += work, clock += ms * 0.001, read += ms * 0.001;

        if (clock > 10.0)
            ++count, lates += ms > budget * 1.1, sizeSum += SizeController::kPart[size.Level()];

        if (read < 1.0)
            continue;

        const auto m = meter.Read();
        const double load = std::min(busy / (read * 10.0), 100.0);
        Longest f { budget, game(clock), carried, carried + (r.cut && pace >= 4 ? passes[1] * 0.5 : passes[1]), m.valid ? m.uneven : 0, load, m.valid ? m.slowMs : 0.0 };
        const bool late = knows && f.Late();
        lateFor = late ? lateFor + read : 0.0;
        const double span = read;
        read = busy = 0.0;

        if (!m.valid)
            continue;

        if (lateFor >= 1.5 && !r.cut && pace >= 4)
        {
            r.cut = true, lateFor = -3.0, ++r.changes;
            continue;
        }

        const bool still = late && (r.cut || pace < 4); // cutting them comes first
        bool moved = false;
        const int was = size.Level();
        auto ratio = [&](int l) { return part(l) / part(was); };

        if (sizes)
            moved = size.Sample(span, load, 95.0, (passes[0] + passes[1]) / pace, m.fps, pace <= 4, ratio, still, was == 0 || !f.TooLong(ratio(was - 1)));

        r.changes += moved;

        if (!moved && !(sizes && !size.AtFloor() && (load > 95.0 || still)))
            r.changes += speed.Sample(span, still ? std::max(load, 95.5) : load, 95.0, 8, passes[0] + passes[1], m.fps, 2, 4, knows && f.TooLong());
    }

    r.late = 100.0 * lates / std::max(count, 1);
    r.size = 100.0 * sizeSum / std::max(count, 1);
    r.pace = speed.Pace();
    return r;
}

int main()
{
    struct { const char* name; std::function<double(double)> game; } scenes[] = {
        { "as in the report, 18.2 ms", [](double) { return 18.2; } },
        { "heavier, 20.5 ms", [](double) { return 20.5; } },
        { "light, 12 ms", [](double) { return 12.0; } },
        { "14 to 21 ms and back", [](double t) { return std::fmod(t, 60.0) < 30.0 ? 14.0 : 21.0; } },
        { "heavy for a while, 24 ms", [](double t) { return t > 60.0 && t < 90.0 ? 24.0 : 15.0; } },
    };

    for (const auto& s : scenes)
    {
        const Run before = Play(s.game, 240, false, false), speed = Play(s.game, 240, true, false), all = Play(s.game, 240, true, true);
        printf("%-28s late: before %4.1f %%, now %4.1f %%, with the size %4.1f %% (size %.0f %% on average, x%d, %d changes)\n", s.name, before.late, speed.late, all.late, all.size, all.pace,
               all.changes);
        CHECK(speed.late <= before.late + 0.5 && all.late <= before.late + 0.5 && all.late < 3.0 && all.changes < 30);
    }

    // What fits is left alone, whatever comes late: that is not ours.
    CHECK(!(Longest { 33.3, 12.0, 7.6, 18.8, 2, 90.0 }).Late());
    CHECK((Longest { 33.3, 18.2, 7.6, 18.1, 1, 88.0 }).Late());
    CHECK(!(Longest { 0.0, 18.2, 7.6, 18.1, 1, 88.0 }).Late() && !(Longest { 33.3, -1.0, 7.6, 18.1, 1, 88.0 }).Late());
    CHECK(SizeController::FloorFor(1.0f) == 2 && SizeController::FloorFor(0.7f) == 1 - (0.7f * 0.85f < 0.495f) && SizeController::FloorFor(0.5f) == 0);
    // A Plague Tale, 01/01, 22:09: three passes at x3, 11.7 ms at most and 22.4 together, went down to x2 and back up five times.
    CHECK((Longest { 33.3, 12.6, 4.6, 11.7, 0, 68.0 }).Piled(22.4) && !(Longest { 33.3, 12.6, 4.6, 11.7, 0, 68.0 }).TooLong() && !(Longest { 33.3, 9.0, 4.6, 11.7, 0, 68.0 }).Piled(17.0));
    return Over("even");
}
