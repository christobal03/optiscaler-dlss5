// The game's exposure (dlssnr/DlssNr_Exposure.h): a real one is followed, however dark the room; anything else is dropped.
#include "check.h"
#include <dlssnr/DlssNr_Exposure.h>

using DlssNrExposure::Belief;

int main()
{
    // The Last of Us, as read in the game: from 2.83 to 49.6 in small steps, and a room darker still.
    {
        Belief b;

        for (float e = 2.83f; e < 200.0f; e *= 1.022f)
            CHECK(b.Read(1.0f / e));

        for (int i = 0; i < 5000; ++i)
            CHECK(b.Read(1.0f / 200.0f));

        // Out of the dark, and a cut from there to a street.
        for (float e = 200.0f; e > 49.6f; e /= 1.04f)
            CHECK(b.Read(1.0f / e));

        for (int i = 0; i < 300; ++i)
            CHECK(b.Read(1.0f / 2.83f));
    }

    // Resident Evil Requiem: high white points, 8 to 98.
    {
        Belief b;

        for (int i = 0; i < 2000; ++i)
            CHECK(b.Read(8.0f + 90.0f * (float) ((i / 60) % 2)));
    }

    // Control: 0.00025 one moment, 116 the next. Dropped, and what is gone on with is no absurd value.
    {
        Belief b;
        int n = 0;

        while (b.Read(1.0f / ((n / 10) % 2 ? 0.00025f : 116.0f)) && n < 1000)
            n++;

        CHECK(b.Lost() && n < 60);
        CHECK(b.Last() >= 0.002f && b.Last() <= 512.0f);
        CHECK(!b.Read(1.0f));
    }

    // The same swing without ever leaving the range.
    {
        Belief b;
        int n = 0;

        while (b.Read(n % 2 ? 0.01f : 400.0f) && n < 1000)
            n++;

        CHECK(b.Lost() && n < 60);
    }

    // Nothing usable from the start: nothing to go on with.
    {
        Belief b;
        b.Read(1e-7f), b.Read(1e-7f), b.Read(1e-7f);
        CHECK(b.Lost() && b.Last() == 0.0f);
    }

    return Over("exposure");
}
