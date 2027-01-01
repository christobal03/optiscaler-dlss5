// What each setting spares or takes (dlssnr/DlssNr_Gains.h), with what A Plague Tale gave on an RTX 3070 (01/01, 20:31).
#include "check.h"
#include <dlssnr/DlssNr_Gains.h>

using namespace DlssNrGains;

int main()
{
    Now n;
    n.passes = 21.9, n.carried = 4.2, n.ours = 6.8, n.count = 2, n.pace = 4;
    n.full = { 2560, 1440 }, n.work = n.model = { 1792, 1008 }, n.first = { 896, 504 }, n.small_ = n.could = 0.7f;
    const auto g = Work(n);
    printf("speed %.1f, size %.1f, passes %.1f, first %.1f, lighter %.1f\n", g.speed, g.size, g.passes, g.first, g.lighter);
    CHECK(g.valid && g.speed > 10.0 && g.speed < 21.9 && g.size > 2.0 && g.size < 8.0 && g.passes < -2.0 && g.passes > -5.5 && g.first > 0.5 && g.first < 4.0);
    // Measured: 2.7 of our effects, 3.2 of all of it.
    CHECK(g.lighter > 2.3 && g.lighter < 3.3 && g.lighterCould == 0.0 && g.periphery == 0.0 && g.firstCould == 0.0);

    // Without it, from what they take then.
    n.small_ = 1.0f, n.ours = 9.5;
    CHECK(std::abs(Work(n).lighterCould - g.lighter) < 0.3 && Work(n).lighter == 0.0);

    // One pass on every frame, whole: nothing to say but that.
    Now one;
    one.passes = 20.0, one.ours = 2.0, one.full = one.work = one.model = { 1920, 1080 };
    const auto o = Work(one);
    CHECK(o.valid && o.speed == 0.0 && o.size == 0.0 && o.passes == 0.0 && o.first == 0.0 && o.lighter == 0.0 && o.periphery == 0.0);
    CHECK(!Work(Now {}).valid);

    // Periphery: what it is packed to.
    one.model = { 1280, 1080 };
    CHECK(Work(one).periphery > 3.0);
    return Over("gains");
}
