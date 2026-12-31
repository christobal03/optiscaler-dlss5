// The smallest thing that can say what is wrong and count it.
#pragma once
#include <cstdio>

inline int g_wrong = 0, g_checks = 0;

#define CHECK(x) do { ++g_checks; if (!(x)) { ++g_wrong; std::printf("WRONG %s:%d  %s\n", __FILE__, __LINE__, #x); } } while (0)

inline int Over(const char* what)
{
    std::printf("%s: %d checks, %d wrong\n", what, g_checks, g_wrong);
    return g_wrong == 0 ? 0 : 1;
}
