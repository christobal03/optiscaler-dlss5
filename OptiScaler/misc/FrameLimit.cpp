#include "pch.h"
#include "FrameLimit.h"

#include "Config.h"
#include "State.h"
#include <framegen/IFGFeature.h>
#include <framegen/flipmeter/FlipMeterFG_Dx12.h>
// #include "hooks/D3D11Hooks.h"

// https://learn.microsoft.com/en-us/windows/win32/sync/using-waitable-timer-objects
inline int FrameLimit::timer_sleep(int64_t hundred_ns)
{
    static HANDLE timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    LARGE_INTEGER due_time;

    due_time.QuadPart = -hundred_ns;

    if (!timer)
        return 1;

    if (!SetWaitableTimerEx(timer, &due_time, 0, NULL, NULL, NULL, 0))
        return 2;

    if (WaitForSingleObject(timer, 1000) != WAIT_OBJECT_0)
        return 3;

    return 0;
};

inline int FrameLimit::busywait_sleep(int64_t ns)
{
    auto current_time = Util::GetTimestamp();
    auto wait_until = current_time + ns;
    while (current_time < wait_until)
    {
        current_time = Util::GetTimestamp();
    }
    return 0;
}

inline int FrameLimit::combined_sleep(int64_t ns)
{
    constexpr int64_t busywait_threshold = 2'000'000; // 2ms
    int status {};
    auto current_time = Util::GetTimestamp();
    if (ns <= busywait_threshold)
        status = busywait_sleep(ns);
    else
        status = timer_sleep((ns - busywait_threshold) / 100);

    // Busy wait also covers a failed timer
    if (int64_t sleep_deviation = ns - (Util::GetTimestamp() - current_time); sleep_deviation > 0)
        busywait_sleep(sleep_deviation);

    return status;
}

float FrameLimit::targetFps()
{
    auto& state = State::Instance();
    auto fpsLimit = Config::Instance()->FramerateLimit.value_or_default();

    if (auto fg = state.currentFG; fg != nullptr && fg->IsActive() && !fg->IsPaused() &&
                                   state.activeFgOutput == FGOutput::XeFG && state.xefgDynamicCapFps > 0.0f &&
                                   (fpsLimit <= 0.0f || state.xefgDynamicCapFps < fpsLimit))
    {
        return state.xefgDynamicCapFps;
    }

    return fpsLimit;
}

void FrameLimit::sleep(bool fgActive)
{
    if (auto fpsCap = targetFps(); fpsCap > 0.0f)
    {
        uint64_t min_interval_us = std::clamp((uint64_t) (1'000'000 / fpsCap), 0ULL, 100'000'000ULL);

        // The limit counts presented frames, the real frames come once per batch. At the Flip Meter's constant frame
        // rate the presented frames are fixed and their count per real frame changes, the limit is the real frames'.
        const bool constantRate =
            State::Instance().activeFgOutput == FGOutput::FlipMeter && FlipMeterFG_Dx12::TargetFps() > 0.0f;

        if (fgActive && !constantRate)
        {
            auto fg = State::Instance().CurrentFG();
            min_interval_us *= fg != nullptr ? fg->GetInterpolatedFrameCount() + 1 : 2;
        }

        // By a clock, not by the frame before: after a late frame the ones that follow are where they would have been, and the rate stays
        // what was asked for. Counted from the frame before, every late one moved all the others, and against V-Sync that was a frame
        // shown twice every now and then.
        static uint64_t due = 0;
        const uint64_t interval = 1000 * min_interval_us;
        const uint64_t current_time = Util::GetTimestamp();

        if (current_time < due && due - current_time <= interval)
        {
            static bool errorLogged = false;

            if (auto res = combined_sleep(due - current_time); res && !errorLogged)
            {
                LOG_ERROR("Sleep command failed: {}", res);
                errorLogged = true;
            }
        }
        else if (current_time < due || current_time - due > interval)
        {
            // More than a frame behind, or another limit: from here.
            due = current_time;
        }

        due += interval;
    }
}
