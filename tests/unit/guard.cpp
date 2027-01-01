// The frames that are wanted, and a video memory that is over (dlssnr/DlssNr_Guard.h).
#include "check.h"
#include <dlssnr/DlssNr_Guard.h>

using namespace DlssNrAuto;

int main()
{
    // What is asked for counts once it was there.
    Target t;
    for (int i = 0; i < 10; ++i)
        t.Sample(1, 26, 60, 0);
    CHECK(t.Budget() == 0.0 && !t.Behind(26));
    for (int i = 0; i < 4; ++i)
        t.Sample(1, 30, 30, 33.3);
    CHECK(std::fabs(t.Budget() - 33.33) < 0.1 && !t.Behind(29.4) && t.Behind(26));
    // Held at 20 for a while, as a screen of 60 does: still behind.
    for (int i = 0; i < 60; ++i)
        t.Sample(1, 20, 30, 50);
    CHECK(t.Behind(20));
    // For good: then that is how the game is.
    for (int i = 0; i < 400; ++i)
        t.Sample(1, 20, 0, 50);
    CHECK(!t.Behind(20));
    // Nothing asked for: as the game holds itself.
    Target n;
    for (int i = 0; i < 5; ++i)
        n.Sample(1, 60, 0, 16.67);
    CHECK(n.Behind(50) && !n.Behind(59));

    // A Plague Tale, 17:34: a minute at 15 ms, a third pass, and 0.2 GB too much.
    Choke c;
    for (int i = 0; i < 60; ++i)
        CHECK(!c.Sample(1, 6.90, 6.97, 0.07, 15.0 + (i % 3), false));
    int after = -1;
    const double ms[] = { 16, 24, 31, 37.6, 40.7, 42, 45, 45.5 };
    for (int i = 0; i < 8 && after < 0; ++i)
        if (c.Sample(1, i < 2 ? 7.23 : 7.17, 7.01, 0, ms[i], i > 0))
            after = i;
    printf("something is given back after %d s\n", after);
    CHECK(after >= 2 && after <= 4);
    // And not again at once.
    for (int i = 0; i < 5; ++i)
        CHECK(!c.Sample(1, 7.0, 7.01, 0, 40, true));
    // A heavy scene with memory to spare is not that; nor a full memory that hurts nobody.
    Choke h;
    for (int i = 0; i < 200; ++i)
        CHECK(!h.Sample(1, i > 100 ? 5.0 : 5.0, 7.0, 2.0, i > 100 ? 40 : 15, i > 100));
    Choke f;
    for (int i = 0; i < 200; ++i)
        CHECK(!f.Sample(1, 7.1, 7.0, 0.0, 15, false));

    // Over from the very start: nothing to compare with, and it is given back all the same.
    Choke u;
    int first = -1;
    for (int i = 0; i < 20 && first < 0; ++i)
        if (u.Sample(1, 7.3, 7.0, 0.0, 45, true))
            first = i;
    CHECK(first >= 3 && first <= 6);

    // A little over, 24 ms for 15: nothing is taken while Speed can still go up, and it is where it cannot.
    Choke w;
    for (int i = 0; i < 60; ++i)
        CHECK(!w.Sample(1, 6.9, 7.0, 0.1, 15, false));
    for (int i = 0; i < 20; ++i)
        CHECK(!w.Sample(1, 7.08, 6.9, 0.0, 24, true, false));
    Choke v;
    for (int i = 0; i < 60; ++i)
        CHECK(!v.Sample(1, 6.9, 7.0, 0.1, 15, false));
    int gone = -1;
    for (int i = 0; i < 20 && gone < 0; ++i)
        if (v.Sample(1, 7.08, 6.9, 0.0, 24, true, true))
            gone = i;
    CHECK(gone == 4);
    // With memory to spare a heavy scene is left alone, and one that is fast enough as well.
    Choke x;
    for (int i = 0; i < 80; ++i)
        CHECK(!x.Sample(1, 5.0, 7.0, 2.0, i < 40 ? 15 : 24, i >= 40, true));
    Choke q;
    for (int i = 0; i < 80; ++i)
        CHECK(!q.Sample(1, 7.08, 6.9, 0.0, i < 40 ? 15 : 24, false, true));

    // What goes, in order.
    Shed s;
    CHECK(s.Next(3, true) && s.passes == 1 && !s.small_);
    CHECK(s.Next(3, true) && s.passes == 1 && s.small_);
    CHECK(s.Next(3, true) && s.passes == 2);
    CHECK(!s.Next(3, true));
    CHECK(!s.Back(0.5, 0.5) && s.Any() && s.Back(1.5, 0.5) && !s.Any() && s.times == 1);
    Shed one;
    CHECK(!one.Next(1, false) && one.Next(1, true) && !one.Next(1, true));
    return Over("guard");
}
