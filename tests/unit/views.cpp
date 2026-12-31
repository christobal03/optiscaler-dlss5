#include "check.h"
#include <dlssnr/DlssNr_Views.h>
#include <random>

using namespace DlssNrViews;

int main()
{
    const double dt = 1.0 / 60;

    { // one picture, then DLSS made again by the game now and then: always at work
        Views v;
        double t = 1;

        for (int i = 0; i < 600; ++i, t += dt)
            CHECK(v.Look(1 + i / 100, 2560, 1440, t) == Verdict::Work);
    }

    { // a smaller picture before it on every frame, from the first one: the large one is found and kept
        Views v;
        double t = 1;
        int made = 0, small = 0;

        for (int i = 0; i < 600; ++i, t += dt)
        {
            small += v.Look(1, 960, 540, t) == Verdict::Work;
            made += v.Look(2, 2560, 1440, t) == Verdict::Work;
            CHECK(i < 1 || v.Small(t));
        }

        CHECK(small == 1);
        CHECK(made == 600);
    }

    { // three smaller ones a frame
        Views v;
        double t = 1;

        for (int i = 0; i < 600; ++i, t += dt)
        {
            CHECK(v.Look(2, 2560, 1440, t) == Verdict::Work);

            for (int s = 0; s < 3; ++s)
                CHECK(v.Look(3 + s, 640 + 10 * s, 360, t) == Verdict::Small);
        }
    }

    { // the window made smaller: taken for the new size within half a second
        Views v;
        double t = 1;

        for (int i = 0; i < 100; ++i, t += dt)
            v.Look(1, 2560, 1440, t);

        int off = 0;

        for (int i = 0; i < 100; ++i, t += dt)
            off += v.Look(2, 1920, 1080, t) != Verdict::Work;

        CHECK(off * dt < 0.5);
        CHECK(!v.Small(t + 1));

        // and larger again: at once
        CHECK(v.Look(3, 3840, 2160, t) == Verdict::Work);
    }

    { // a split screen of two or four: none of them, soon, and again when it is over
        for (int players : { 2, 4 })
        {
            Views v;
            double t = 1;
            int worked = 0;

            for (int i = 0; i < 300; ++i, t += dt)
                for (int p = 0; p < players; ++p)
                    worked += v.Look(10 + p, 1280, 1440, t) == Verdict::Work;

            CHECK(worked <= 13);
            CHECK(v.Shared());
            int off = 0;

            for (int i = 0; i < 300; ++i, t += dt)
                off += v.Look(10, 1280, 1440, t) != Verdict::Work;

            CHECK(off <= 20);
            CHECK(!v.Shared());
        }
    }

    { // a handle that is not known never counts as several
        Views v;

        for (int i = 0; i < 100; ++i)
            CHECK(v.Look(0, 1280, 720, i * dt) == Verdict::Work);

        CHECK(v.Look(5, 0, 0, 3) == Verdict::Small);
    }

    { // whatever comes: never two sizes at work within a frame of each other for long
        std::mt19937 r(7);

        for (int game = 0; game < 2000; ++game)
        {
            Views v;
            double t = 1;
            const int sizes = 1 + (int) (r() % 4);
            int changes = 0, last = -1;

            for (int i = 0; i < 200; ++i, t += dt)
                for (int s = 0; s < sizes; ++s)
                    if (v.Look(1 + s, 300 + 200 * s, 300, t) == Verdict::Work && last != s)
                        ++changes, last = s;

            CHECK(changes <= sizes);
        }
    }

    return Over("views");
}
