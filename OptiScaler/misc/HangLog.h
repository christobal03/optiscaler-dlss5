#pragma once

#include <Windows.h>
#include <TlHelp32.h>

#include <memory>
#include <thread>
#include <vector>

// Something that may never come back: when it takes more than a few seconds, where every thread of the game stands is written
// to the log, as module+offset. One line per thread, once per call. Costs a sleeping thread while it lasts.
class HangLog
{
  public:
    HangLog(const char* what, DWORD milliseconds) : _done(CreateEventW(nullptr, TRUE, FALSE, nullptr), CloseHandle)
    {
        std::thread(
            [done = _done, what, milliseconds, caller = GetCurrentThreadId()]
            {
                if (done != nullptr && WaitForSingleObject(done.get(), milliseconds) == WAIT_TIMEOUT)
                    Write(what, caller);
            })
            .detach();
    }

    ~HangLog()
    {
        if (_done != nullptr)
            SetEvent(_done.get());
    }

    HangLog(const HangLog&) = delete;
    HangLog& operator=(const HangLog&) = delete;

  private:
    static constexpr int kDeep = 40;

    static int Walk(HANDLE thread, DWORD64 (&at)[kDeep])
    {
        // Nothing may be allocated here: the thread that was stopped can hold the heap.
        alignas(16) CONTEXT c {};
        c.ContextFlags = CONTEXT_FULL;
        int n = 0;

        if (SuspendThread(thread) == (DWORD) -1)
            return 0;

        if (GetThreadContext(thread, &c))
            n = Unwind(c, at);

        ResumeThread(thread);
        return n;
    }

    static int Unwind(CONTEXT& c, DWORD64 (&at)[kDeep])
    {
        int n = 0;

        __try
        {
            while (n < kDeep && c.Rip != 0)
            {
                at[n++] = c.Rip;
                DWORD64 base = 0, frame = 0;
                void* data = nullptr;

                if (auto* f = RtlLookupFunctionEntry(c.Rip, &base, nullptr); f != nullptr)
                    RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c.Rip, f, &c, &data, &frame, nullptr);
                else
                {
                    c.Rip = *(DWORD64*) c.Rsp;
                    c.Rsp += 8;
                }
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
        }

        return n;
    }

    // Not in the constructor: its name has braces, which the log would take for something to fill in.
    static void Write(const char* what, DWORD caller)
    {
        LOG_WARN("{} does not come back (thread {}): where the threads are", what, caller);

        std::vector<DWORD> ids;
        THREADENTRY32 e {};
        e.dwSize = sizeof(e);
        const HANDLE all = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);

        if (all == INVALID_HANDLE_VALUE)
            return;

        for (BOOL more = Thread32First(all, &e); more; more = Thread32Next(all, &e))
            if (e.th32OwnerProcessID == GetCurrentProcessId() && e.th32ThreadID != GetCurrentThreadId())
                ids.push_back(e.th32ThreadID);

        CloseHandle(all);

        for (const DWORD id : ids)
        {
            const HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, id);

            if (thread == nullptr)
                continue;

            DWORD64 at[kDeep] {};
            const int n = Walk(thread, at);
            CloseHandle(thread);
            std::string line;

            for (int i = 0; i < n; ++i)
            {
                HMODULE module = nullptr;
                char path[MAX_PATH] {};
                GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR) at[i], &module);

                if (module != nullptr)
                    GetModuleFileNameA(module, path, MAX_PATH);

                const char* name = strrchr(path, '\\');
                line += std::format(" {}+{:X}", module == nullptr ? "?" : name != nullptr ? name + 1 : path, at[i] - (DWORD64) module);
            }

            LOG_WARN("thread {}:{}", id, line);
        }
    }

    std::shared_ptr<void> _done;
};
