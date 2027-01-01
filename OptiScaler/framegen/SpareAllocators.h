#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

// A command allocator can't be recorded into again before the GPU is through with it. Waiting for that on the game's own thread can stop
// everything: where a game has put a wait into its queue, and would have sent what ends it a little later from the very same thread, the
// two wait for each other. So another allocator is taken instead, and this one comes back once the GPU is done with it.
template <typename Allocator> class SpareAllocators
{
  public:
    static constexpr size_t kMost = 12; // more than that in flight: something is wrong, and then it is waited for

    struct Spare
    {
        Allocator* allocator = nullptr;
        uint64_t value = 0; // of the fence, once the GPU is through with it
    };

    // allocator was last used up to value. What is in it afterwards can be reset. False: there is none, and it is as it was.
    template <typename Make> bool Free(Allocator*& allocator, uint64_t& value, uint64_t completed, Make&& make)
    {
        if (allocator == nullptr)
            return false;

        if (value == 0 || completed >= value)
            return true;

        for (auto& s : _spares)
        {
            if (completed < s.value)
                continue;

            const Spare taken = s;
            s = { allocator, value };
            allocator = taken.allocator;
            value = 0;
            return true;
        }

        if (_spares.size() >= kMost)
            return false;

        Allocator* made = make();

        if (made == nullptr)
            return false;

        _spares.push_back({ allocator, value });
        allocator = made;
        value = 0;
        return true;
    }

    template <typename Let> void Release(Let&& let)
    {
        for (auto& s : _spares)
            let(s.allocator);

        _spares.clear();
    }

    size_t Count() const { return _spares.size(); }

  private:
    std::vector<Spare> _spares;
};
