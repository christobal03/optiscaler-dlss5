// The command allocators of frame generation: one the GPU still has is never recorded into, and never waited for while another can be had.
#include "framegen/SpareAllocators.h"
#include "check.h"
#include <algorithm>
#include <memory>
#include <random>

struct Fake
{
    uint64_t busyUntil = 0;
};

int main()
{
    std::vector<std::unique_ptr<Fake>> all;
    bool none = false;
    auto make = [&]() -> Fake* { if (none) return nullptr; all.push_back(std::make_unique<Fake>()); return all.back().get(); };

    {
        // Silent Hill 2, 1 January: the last list sent is the one asked for again, and the queue stands still.
        SpareAllocators<Fake> spares;
        Fake* a = make();
        uint64_t value = 1436;
        a->busyUntil = 1436;
        Fake* const before = a;
        CHECK(spares.Free(a, value, 1435, make));
        CHECK(a != nullptr && a != before);
        CHECK(value == 0);
        CHECK(spares.Count() == 1);

        // Through with it: it comes back.
        value = 1437;
        CHECK(spares.Free(a, value, 1436, make));
        CHECK(a == before);
        CHECK(spares.Count() == 1);

        // Nothing in flight: the same one.
        value = 1438;
        CHECK(spares.Free(a, value, 1438, make));
        CHECK(a == before && value == 1438);
    }

    {
        // No other to be had: said, and nothing is lost.
        SpareAllocators<Fake> spares;
        Fake* a = make();
        uint64_t value = 5;
        Fake* const before = a;
        none = true;
        CHECK(!spares.Free(a, value, 4, make));
        CHECK(a == before && value == 5);
        none = false;

        // A queue that never goes on: not without end.
        size_t n = 0;

        while (n < 100 && spares.Free(a, value, 4, make))
            value = 6 + n++;

        CHECK(n == SpareAllocators<Fake>::kMost);
        int let = 0;
        spares.Release([&](Fake*) { ++let; });
        CHECK(let == (int) SpareAllocators<Fake>::kMost && spares.Count() == 0);
    }

    // Four slots, a GPU up to nine lists behind: none is ever recorded into while it is in use.
    std::mt19937 random(7);
    SpareAllocators<Fake> spares;
    Fake* slots[4] = { make(), make(), make(), make() };
    uint64_t values[4] = {}, sent = 0, completed = 0;

    for (int i = 0; i < 20000; ++i)
    {
        const int s = (int) (random() % 4);
        completed = std::max(completed, sent > random() % 10 ? sent - random() % std::min<uint64_t>(sent, 10) : 0);
        CHECK(spares.Free(slots[s], values[s], completed, make));
        CHECK(slots[s]->busyUntil <= completed);
        values[s] = ++sent;
        slots[s]->busyUntil = sent;
    }

    CHECK(spares.Count() <= 10);
    return Over("spares");
}
