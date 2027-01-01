// What a setting would do before it is on (dlssnr/DlssNr_TooHeavy.h).
#include "check.h"
#include <dlssnr/DlssNr_TooHeavy.h>

using namespace DlssNrTooHeavy;

int main()
{
    Here h;
    h.cost = DlssNrChoose::Cost::From(16.1, 5.7, { 2560, 1440 }); // an RTX 3070
    h.game = 14.0, h.wanted = 30.0, h.memory = 1.5;
    h.now = { 1, 100, 100, 4 };

    // Three passes at 100 % on every frame: sixteen frames a second.
    const auto a = Look(h, { 3, 100, 100, 1 });
    CHECK(a.heavy && a.model > 46 && a.model < 50 && a.fps > 15 && a.fps < 17 && a.needs > 0.7 && a.needs < 1.1 && !a.full);
    CHECK(a.other && a.insteadFps >= 30.0 && a.instead.passes >= 1);
    printf("instead: %d passes, %d/%d %%, x%d, %.0f fps\n", a.instead.passes, a.instead.first, a.instead.size, a.instead.pace, a.insteadFps);

    // What goes is not talked about.
    CHECK(!Look(h, { 1, 100, 100, 4 }).heavy && !Look(h, { 1, 70, 70, 1 }).heavy);
    // Nor is what is lighter than now, however heavy.
    h.now = { 3, 100, 100, 1 };
    CHECK(!Look(h, { 2, 100, 100, 1 }).heavy);
    // No room for it.
    h.now = { 1, 100, 100, 8 }, h.memory = 0.2;
    CHECK(Look(h, { 3, 100, 100, 8 }).full);
    // Nothing is known: nothing is said.
    CHECK(!Look({}, { 3, 100, 100, 1 }).heavy);

    for (double game : { 2.0, 8.0, 14.0, 22.0, 31.0, 40.0 })
        for (double memory : { -1.0, 0.0, 0.5, 3.0 })
            for (double wanted : { 30.0, 60.0 })
                for (int passes = 1; passes <= 3; ++passes)
                    for (int size = 50; size <= 100; size += 5)
                        for (int pace : { 1, 2, 3, 4, 6, 8 })
                        {
                            Here o = h;
                            o.game = game, o.memory = memory, o.wanted = wanted, o.now = { 1, 70, 70, 4 };
                            const Set s { passes, size, size, pace };
                            const auto r = Look(o, s);
                            CHECK(r.fps > 0.0 && r.model > 0.0);

                            if (r.other)
                                CHECK(r.heavy && r.insteadFps >= wanted && !(r.instead == s) && r.instead.passes <= passes && r.instead.size <= size && r.instead.pace >= pace &&
                                      r.instead.first <= r.instead.size);
                        }

    return Over("tooheavy");
}
