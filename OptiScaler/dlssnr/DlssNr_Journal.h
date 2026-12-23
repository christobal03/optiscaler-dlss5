#pragma once

// What DLSS 5 was doing, kept where a crash cannot take it: a small file mapped into memory. Writing to it is a copy
// of a few bytes, and Windows still saves it when the game dies. It holds the last events (the model built, the cache
// started, the game loading) and the last frames. The next launch reads it back, and "Copy report" includes it.
// %LOCALAPPDATA%\OptiScaler-DLSS5\last-run.bin, nothing of the user's in it but the game's file name.

#include <windows.h>
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>

namespace DlssNr
{

class Journal
{
  public:
    void Event(const char* format, ...)
    {
        std::lock_guard<std::mutex> lock(_mutex);

        if (!Open())
            return;

        char text[kText];
        va_list args;
        va_start(args, format);
        vsnprintf(text, sizeof(text), format, args);
        va_end(args);
        Put(_file->events[_file->eventCount++ % kEvents], text);
        FlushViewOfFile(_file, sizeof(File)); // rare, and a computer that has to be switched off keeps them too
    }

    void Frame(const char* text)
    {
        std::lock_guard<std::mutex> lock(_mutex);

        if (Open())
            Put(_file->frames[_file->frameCount++ % kFrames], text);
    }

    // The two runs before this one, as text, the last first; empty when there was none.
    std::string Previous()
    {
        std::lock_guard<std::mutex> lock(_mutex);
        Open();
        return _previous;
    }

  private:
    static constexpr unsigned int kMagic = 0x4A354C44; // changes with the layout
    static constexpr unsigned int kEvents = 40;
    static constexpr unsigned int kFrames = 24;
    static constexpr unsigned int kText = 112;

    struct Entry
    {
        double at; // seconds since the run's first entry
        char text[kText];
    };

    struct File
    {
        unsigned int magic;
        unsigned int eventCount;
        unsigned int frameCount;
        char game[116];
        Entry events[kEvents];
        Entry frames[kFrames];
    };

    static double Now()
    {
        LARGE_INTEGER now, frequency;
        QueryPerformanceCounter(&now);
        QueryPerformanceFrequency(&frequency);
        return (double) now.QuadPart / (double) frequency.QuadPart;
    }

    void Put(Entry& entry, const char* text)
    {
        entry.at = Now() - _start;
        strncpy_s(entry.text, text, _TRUNCATE);
    }

    static void Read(std::string& out, const Entry* entries, unsigned int size, unsigned int count)
    {
        for (unsigned int i = count > size ? count - size : 0; i < count; ++i)
        {
            const Entry& e = entries[i % size];
            char line[kText + 32];
            snprintf(line, sizeof(line), "  %8.2f s  %.*s\n", e.at, (int) strnlen(e.text, kText), e.text);
            out += line;
        }
    }

    bool Open()
    {
        if (_tried)
            return _file != nullptr;

        _tried = true;
        _start = Now();

        wchar_t base[MAX_PATH] = {};
        const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);

        if (n == 0 || n >= MAX_PATH)
            return false;

        const auto folder = std::filesystem::path(base) / L"OptiScaler-DLSS5";
        std::error_code error;
        std::filesystem::create_directories(folder, error);

        HANDLE file = CreateFileW((folder / L"last-run.bin").c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ,
                                  nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);

        if (file == INVALID_HANDLE_VALUE)
            return false;

        HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READWRITE, 0, (DWORD) sizeof(File), nullptr);

        if (mapping != nullptr)
            _file = (File*) MapViewOfFile(mapping, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(File));

        // The view keeps the file open.
        if (mapping != nullptr)
            CloseHandle(mapping);

        CloseHandle(file);

        if (_file == nullptr)
            return false;

        if (_file->magic == kMagic && _file->eventCount + _file->frameCount > 0)
        {
            _previous = "Last run (" + std::string(_file->game, strnlen(_file->game, sizeof(_file->game))) + "), events:\n";
            Read(_previous, _file->events, kEvents, _file->eventCount);
            _previous += "Its last frames:\n";
            Read(_previous, _file->frames, kFrames, _file->frameCount);

            // Starting the game once more must not lose the run that crashed: the one before is kept as text.
            const auto older = folder / L"older-run.txt";
            std::string before;
            {
                std::ifstream in(older, std::ios::binary);
                before.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
            }
            {
                std::ofstream out(older, std::ios::binary | std::ios::trunc);
                out << _previous;
            }

            if (!before.empty() && before.size() < 32768)
                _previous += "\nAnd the one before it. " + before;
        }

        memset(_file, 0, sizeof(File));
        _file->magic = kMagic;

        char exe[MAX_PATH] = {};
        GetModuleFileNameA(nullptr, exe, MAX_PATH);
        const char* name = strrchr(exe, '\\');
        strncpy_s(_file->game, name != nullptr ? name + 1 : exe, _TRUNCATE);
        return true;
    }

    std::mutex _mutex;
    File* _file = nullptr;
    std::string _previous;
    double _start = 0.0;
    bool _tried = false;
};

} // namespace DlssNr
