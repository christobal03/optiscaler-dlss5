#pragma once

// What is read about once a second and can keep whoever asks waiting: the GPU's load and video memory, from the driver, and
// the files that ask for a test beside OptiScaler, from the disk. It was the game's own render thread that asked, in the
// middle of a frame. A thread of its own does now, and the frame takes the last answer, a second old at most.

#include "DlssNr_GpuLoad.h"
#include "DlssNr_VideoMemory.h"

#include <atomic>
#include <deque>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>

namespace DlssNr
{

class SideReader
{
  public:
    struct Readings
    {
        double load = -1.0; // percent, negative when unknown
        GpuLoad::Memory memory;
        std::string name;
        double refresh = 0.0; // of the screen the game is on, a second
    };

    // The last answer. The first call starts the thread, and gets nothing yet.
    static Readings Get()
    {
        Start();

        // The game's thread never waits for the reader's, which the game itself may keep off the processor: then the answer before.
        static thread_local Readings kept;

        if (std::unique_lock<std::mutex> lock(State().mutex, std::try_to_lock); lock.owns_lock())
            kept = State().last;

        return kept;
    }

    // Whether a file asking for something may be there: then it is worth looking. files: their folder, once.
    static bool FileWaiting(const std::filesystem::path& folder)
    {
        if (std::unique_lock<std::mutex> lock(State().mutex, std::try_to_lock); lock.owns_lock() && State().folder.empty())
            State().folder = folder;

        Start();
        return State().waiting.exchange(false);
    }

  private:
    struct Shared
    {
        std::mutex mutex;
        Readings last;
        std::filesystem::path folder;
        std::atomic<bool> waiting = false;
        std::atomic<bool> started = false;
    };

    // Never destroyed: the thread may outlast the statics when the game closes.
    static Shared& State()
    {
        static Shared* shared = new Shared();
        return *shared;
    }

    static void Start()
    {
        if (!State().started.exchange(true))
            std::thread(Run).detach();
    }

    static void Run()
    {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        GpuLoad gpu;
        VideoMemory video;
        std::deque<GpuLoad::Memory> before; // a second each
        bool wasShort = false;
        double refresh = 0.0;
        unsigned int count = 0;
        static const wchar_t* const kFiles[] = { L"dlssnr-capture.trigger", L"dlssnr-tileprobe.trigger",
                                                 L"dlssnr-asyncprobe.trigger", L"dlssnr-cachedump.trigger",
                                                 L"dlssnr-cacheobserve.trigger", L"dlssnr-set.txt",
                                                 L"dlssnr-benchmark.trigger" };

        for (;;)
        {
            Readings now;
            now.load = gpu.Read();
            now.memory = gpu.ReadMemory();
            const auto use = video.Read();
            now.memory.given = use.given, now.memory.taken = use.taken, now.memory.outside = use.outside;

            if (!before.empty() && now.memory.evictions >= before.front().evictions)
                now.memory.movedTimes = now.memory.evictions - before.front().evictions,
                now.memory.movedGb = std::max(now.memory.evictedGb - before.front().evictedGb, 0.0);

            before.push_back(now.memory);

            if (before.size() > 6)
                before.pop_front();

            // On its way in and out: what it takes for it to be felt is learnt from these.
            if (now.memory.Short() != wasShort)
            {
                wasShort = !wasShort;
                LOG_INFO("Video memory {}: {:.2f} of {:.2f} GB; this game {:.2f} of the {:.2f} it is given, {:.2f} outside; moved out in 5 s: {} times, {:.2f} GB",
                         wasShort ? "too short" : "no longer too short", now.memory.usedGb, now.memory.totalGb, now.memory.taken, now.memory.given,
                         now.memory.outside, now.memory.movedTimes, now.memory.movedGb);
            }

            now.name = gpu.Name();
            now.refresh = refresh;

            if (count++ % 8 == 0)
            {
                MONITORINFOEXW info {};
                info.cbSize = sizeof(info);
                DEVMODEW mode {};
                mode.dmSize = sizeof(mode);

                if (GetMonitorInfoW(MonitorFromWindow(GetForegroundWindow(), MONITOR_DEFAULTTOPRIMARY), &info) &&
                    EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode) && mode.dmDisplayFrequency > 1)
                    now.refresh = refresh = (double) mode.dmDisplayFrequency;
            }

            std::filesystem::path folder;
            {
                std::lock_guard<std::mutex> lock(State().mutex);
                State().last = now;
                folder = State().folder;
            }

            if (!folder.empty())
            {
                for (const wchar_t* file : kFiles)
                {
                    std::error_code error;

                    if (std::filesystem::exists(folder / file, error))
                    {
                        State().waiting = true;
                        break;
                    }
                }
            }

            // The load four times as often: a scene that has just become heavy is seen that much sooner (DlssNr_Hurry.h).
            for (int i = 0; i < 4; ++i)
            {
                Sleep(250);

                if (i == 3)
                    break;

                const double load = gpu.Read();
                std::lock_guard<std::mutex> lock(State().mutex);
                State().last.load = load;
            }
        }
    }
};

} // namespace DlssNr
