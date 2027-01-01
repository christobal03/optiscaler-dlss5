// The size the model works at (dlssnr/DlssNr_Sizes.h).
#include "check.h"
#include <dlssnr/DlssNr_Sizes.h>

using namespace DlssNrSizes;

int main()
{
    // As the model itself answered.
    struct { Size given, padded; } seen[] = {
        { { 1280, 720 }, { 1344, 768 } },   { { 1280, 728 }, { 1280, 768 } },   { { 1188, 720 }, { 1280, 768 } },   { { 1196, 720 }, { 1216, 768 } },
        { { 1409, 720 }, { 1664, 768 } },   { { 1484, 720 }, { 1600, 768 } },   { { 1280, 648 }, { 1280, 768 } },   { { 1280, 656 }, { 1280, 704 } },
        { { 1280, 904 }, { 1344, 1024 } },  { { 1280, 1080 }, { 1280, 1152 } }, { { 2560, 1440 }, { 2560, 1472 } }, { { 2304, 1296 }, { 2304, 1344 } },
        { { 1792, 1008 }, { 1856, 1024 } }, { { 1920, 1080 }, { 1920, 1152 } }, { { 3840, 2160 }, { 3840, 2176 } }, { { 1570, 884 }, { 1664, 896 } },
        { { 720, 1280 }, { 832, 1280 } },   { { 400, 225 }, { 448, 320 } },     { { 256, 144 }, { 320, 320 } }
    };

    for (const auto& s : seen)
        CHECK(Padded(s.given) == s.padded);

    // Kingdom Come, 30/12, one pass at every size of the picture in 2560x1440: 100 to 50 %.
    const double lab[] = { 16.145, 15.289, 13.877, 12.393, 10.551, 10.080, 8.452, 7.788, 6.699, 6.352, 5.692 };

    for (int i = 0; i < 11; ++i)
    {
        const float s = 1.0f - 0.05f * (float) i;
        CHECK(std::abs(Cost({ (unsigned int) (2560 * s + 0.5f), (unsigned int) (1440 * s + 0.5f) }) - lab[i]) < 0.55);
    }

    double spared = 0.0;
    int n = 0, held = 0;

    for (const Size picture : { Size { 2560, 1440 }, Size { 1920, 1080 }, Size { 3840, 2160 }, Size { 3440, 1440 }, Size { 1280, 800 }, Size { 1080, 1920 }, Size { 853, 480 } })
    {
        CHECK(Of(picture, 1.0f) == picture);
        CHECK((Of(picture, 1.5f) == Size { (unsigned int) (picture.w * 1.5f + 0.5f), (unsigned int) (picture.h * 1.5f + 0.5f) }));

        for (int p = 25; p < 100; ++p)
        {
            const float s = (float) p / 100.0f;
            const Size plain { (unsigned int) (picture.w * s + 0.5f), (unsigned int) (picture.h * s + 0.5f) }, f = Of(picture, s);

            // Never dearer, never far from it, never more than there is, and its shape is kept.
            CHECK(Cost(f) <= Cost(plain) + 1e-9);
            CHECK(f.w <= picture.w && f.h <= picture.h);
            CHECK(f.w >= plain.w * 0.98 && f.h >= plain.h * 0.98 && f.w <= plain.w * 1.035 && f.h <= plain.h * 1.035);
            CHECK(std::abs((double) f.w * plain.h / ((double) f.h * plain.w) - 1.0) <= 0.0101);
            held += Holds(picture, f);
            spared += 1.0 - Cost(f) / Cost(plain), ++n;
        }
    }

    CHECK(spared / n > 0.02 && held > n * 0.99);
    printf("spared on average %.1f %%\n", 100.0 * spared / n);

    // Narrower, and yet it takes more room.
    CHECK(!Holds({ 1280, 728 }, { 1280, 720 }));
    CHECK(Holds({ 1280, 720 }, { 1280, 720 }) && !Holds({ 1280, 720 }, { 720, 1280 }) && !Holds({ 1280, 720 }, { 1296, 720 }) && !Holds({ 0, 0 }, { 64, 64 }) && !Holds({ 64, 64 }, { 0, 0 }));
    return Over("sizes");
}
