// What a game held with, to begin there after a loading (dlssnr/DlssNr_Held.h).
#include "check.h"
#include <dlssnr/DlssNr_Auto.h>
#include <dlssnr/DlssNr_AutoSize.h>
#include <dlssnr/DlssNr_Held.h>

using namespace DlssNrAuto;

int main()
{
    Held h;
    auto run = [&](double seconds, int pace, int size) { for (double t = 0.0; t < seconds; t += 1.0) h.Sample(1.0, pace, size); };
    CHECK(!h.Known());
    run(20, 2, 0);
    CHECK(!h.Known());
    run(20, 2, 0);
    CHECK(h.Known() && h.Now() == (Held::What { 2, 0 }));
    // A short while of more: it is not for that.
    run(8, 6, 2);
    CHECK(h.Now() == (Held::What { 2, 0 }));
    // Half of the time it was needed: then it is.
    run(40, 4, 2);
    CHECK(h.Now() == (Held::What { 4, 2 }));
    // And light again for long: forgotten.
    run(400, 2, 0);
    CHECK(h.Now() == (Held::What { 2, 0 }));
    h.Start();
    CHECK(!h.Known());

    // It begins there, never under what it runs at, and comes back from it as from anywhere.
    Controller c;
    c.Start(2, 4);
    CHECK(!c.Begin(2) && !c.Begin(1) && c.Begin(4) && c.Pace() == 4);
    int after = 0;

    while (c.Pace() == 4 && after < 60)
        c.Sample(1.0, 50.0, 95.0, 4, 8.0, 60.0, 2, 2), ++after;

    CHECK(c.Pace() == 2 || c.Pace() == 3);
    CHECK(after <= 8);
    printf("light after a loading: back after %d s\n", after);
    SizeController s;
    s.SetFloor(1);
    CHECK(!s.Begin(0) && s.Begin(2) && s.Level() == 1 && !s.Begin(1));
    return Over("held");
}
