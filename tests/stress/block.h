// The parameter block of NVIDIA's NGX, for the stand-ins of tests/stress. The slots are written out one by one in the order
// Visual C++ gives overloaded virtual functions (the last one declared comes first), so that any compiler makes the same table.
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <map>
#include <mutex>
#include <string>
#include <cstring>
#include <cstdarg>
#include <cstdio>

struct Block
{
    virtual void SetPointer(const char* n, void* v) { Put(n, (unsigned long long) v, (double) (unsigned long long) v); }
    virtual void SetD3D12(const char* n, void* v) { SetPointer(n, v); }
    virtual void SetD3D11(const char* n, void* v) { SetPointer(n, v); }
    virtual void SetInt(const char* n, int v) { Put(n, (unsigned long long) (long long) v, v); }
    virtual void SetUInt(const char* n, unsigned int v) { Put(n, v, v); }
    virtual void SetDouble(const char* n, double v) { Put(n, (unsigned long long) (long long) v, v); }
    virtual void SetFloat(const char* n, float v) { Put(n, (unsigned long long) (long long) v, v); }
    virtual void SetULL(const char* n, unsigned long long v) { Put(n, v, (double) v); }

    virtual int GetPointer(const char* n, void** v) const { return Take(n, [&](const Value& s) { *v = (void*) s.whole; }); }
    virtual int GetD3D12(const char* n, void** v) const { return GetPointer(n, v); }
    virtual int GetD3D11(const char* n, void** v) const { return GetPointer(n, v); }
    virtual int GetInt(const char* n, int* v) const { return Take(n, [&](const Value& s) { *v = (int) s.whole; }); }
    virtual int GetUInt(const char* n, unsigned int* v) const { return Take(n, [&](const Value& s) { *v = (unsigned int) s.whole; }); }
    virtual int GetDouble(const char* n, double* v) const { return Take(n, [&](const Value& s) { *v = s.real; }); }
    virtual int GetFloat(const char* n, float* v) const { return Take(n, [&](const Value& s) { *v = (float) s.real; }); }
    virtual int GetULL(const char* n, unsigned long long* v) const { return Take(n, [&](const Value& s) { *v = s.whole; }); }

    virtual void Reset() { std::lock_guard<std::mutex> lock(_mutex); _values.clear(); }

  private:
    struct Value
    {
        unsigned long long whole;
        double real;
    };

    void Put(const char* n, unsigned long long whole, double real)
    {
        std::lock_guard<std::mutex> lock(_mutex);
        _values[n] = { whole, real };
    }

    template <typename F> int Take(const char* n, F&& give) const
    {
        std::lock_guard<std::mutex> lock(_mutex);
        const auto it = _values.find(n);

        if (it == _values.end())
            return (int) 0xBAD00010; // NVSDK_NGX_Result_FAIL_UnsupportedParameter

        give(it->second);
        return 1;
    }

    mutable std::mutex _mutex;
    std::map<std::string, Value> _values;
};

// What is wrong is written down in one file, for the test to read at the end.
inline void Fault(const char* format, ...)
{
    static std::mutex mutex;
    std::lock_guard<std::mutex> lock(mutex);
    char text[512];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);

    if (FILE* f = fopen("faults.txt", "a"); f != nullptr)
    {
        fprintf(f, "%s\n", text);
        fclose(f);
    }
}
