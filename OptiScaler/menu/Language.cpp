#include "pch.h"
#include "Language.h"

#include <atomic>
#include <string_view>
#include <unordered_map>

// Dear ImGui asks here, see imgui.cpp. Null: as it is written.
extern const char* (*GImTranslate)(const char* begin, const char* end);

namespace Lang
{
namespace
{
struct Pair
{
    const char* english;
    const char* other;
};

// Made by menu/lang/make.py from the .txt of the same name.
const Pair kFrench[] = {
#include "lang/fr.inl"
};
const Pair kGerman[] = {
#include "lang/de.inl"
};
const Pair kSpanish[] = {
#include "lang/es.inl"
};
const Pair kPortuguese[] = {
#include "lang/pt.inl"
};

std::atomic<int> g_language = English;

using Table = std::unordered_map<std::string_view, const char*>;

template <size_t N> Table Made(const Pair (&pairs)[N])
{
    Table t;
    t.reserve(N * 2);

    for (const Pair& p : pairs)
        t.emplace(p.english, p.other);

    return t;
}

// Each is built the first time it is asked for, and stays: the menu keeps pointers into nothing but the texts themselves.
const Table* TableOf(int language)
{
    switch (language)
    {
    case French:
    {
        static const Table t = Made(kFrench);
        return &t;
    }
    case German:
    {
        static const Table t = Made(kGerman);
        return &t;
    }
    case Spanish:
    {
        static const Table t = Made(kSpanish);
        return &t;
    }
    case Portuguese:
    {
        static const Table t = Made(kPortuguese);
        return &t;
    }
    default:
        return nullptr;
    }
}

const char* Find(const char* begin, const char* end)
{
    if (begin == nullptr)
        return nullptr;

    const Table* table = TableOf(g_language.load(std::memory_order_relaxed));

    if (table == nullptr)
        return nullptr;

    const std::string_view text = end != nullptr ? std::string_view(begin, (size_t) (end - begin)) : std::string_view(begin);

    if (text.size() < 2)
        return nullptr;

    const auto it = table->find(text);
    return it != table->end() ? it->second : nullptr;
}
} // namespace

const char* const kNames[Count] = { "English", "Fran\303\247ais", "Deutsch", "Espa\303\261ol",
                                     "Portugu\303\252s" };

void Set(int language)
{
    language = language > English && language < Count ? language : English;

    if (g_language.exchange(language) == language && (GImTranslate != nullptr) == (language != English))
        return;

    GImTranslate = language != English ? &Find : nullptr;
}

int OfWindows()
{
    switch (PRIMARYLANGID(GetUserDefaultUILanguage()))
    {
    case LANG_FRENCH: return French;
    case LANG_GERMAN: return German;
    case LANG_SPANISH: return Spanish;
    case LANG_PORTUGUESE: return Portuguese;
    default: return English;
    }
}

int Get() { return g_language.load(std::memory_order_relaxed); }

const char* T(const char* text)
{
    const char* other = Find(text, nullptr);
    return other != nullptr ? other : text;
}
} // namespace Lang
