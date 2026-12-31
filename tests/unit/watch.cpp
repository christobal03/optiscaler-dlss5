// What is done where the colours of DLSS 5 are wrong (dlssnr/DlssNr_Watch.h).
#include "check.h"
#include <dlssnr/DlssNr_Watch.h>
#include <algorithm>
#include <string>

using namespace DlssNrWatch;

// One letter a reading, six frames apart: g well, b sick. What was done: F forget, A anew, S stop.
static std::string Run(const std::string& what)
{
    Judge j;
    std::string done;

    for (const char c : what)
        switch (j.Take(c == 'b' ? Reading { 3000, 1500, 0 } : Reading { 3000, 20, 0 }, 6))
        {
        case Do::Forget: done += 'F'; break;
        case Do::Anew: done += 'A'; break;
        case Do::Stop: done += 'S'; break;
        default: done += '.';
        }

    return done;
}

int main()
{
    // One alone, a flash, is nothing.
    CHECK(Run("gggbggbgg") == ".........");
    CHECK(Run("ggbbggggggggg") == "...F.........");
    // It did not help: another model, and time for it.
    const auto still = Run(std::string(200, 'b'));
    CHECK(still.find('F') == 1 && still.find('A') < 12 && still.find('S') != std::string::npos);
    CHECK(std::count(still.begin(), still.end(), 'A') == 3);
    // Well for a long while in between: gently again.
    CHECK(Run("bb" + std::string(700, 'g') + "bb").back() == 'F');
    CHECK(Run("bb" + std::string(100, 'g') + "bb").back() == 'A');

    auto sick = [](uint32_t looked, uint32_t wrong, uint32_t broken) { return Reading { looked, wrong, broken }.Sick(); };
    CHECK(!sick(0, 0, 0) && !sick(100, 100, 0) && !sick(4000, 150, 0));
    CHECK(sick(4000, 250, 0) && sick(4000, 0, 1));
    return Over("watch");
}
