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

// Made by menu/lang/make.py from fr.txt.
const Pair kFrench[] = {
#include "lang/fr.inl"
};

std::atomic<int> g_language = English;

const std::unordered_map<std::string_view, const char*>& French_()
{
    static const auto table = []
    {
        std::unordered_map<std::string_view, const char*> t;
        t.reserve(std::size(kFrench) * 2);

        for (const Pair& p : kFrench)
            t.emplace(p.english, p.other);

        return t;
    }();
    return table;
}

const char* Find(const char* begin, const char* end)
{
    if (begin == nullptr || g_language.load(std::memory_order_relaxed) != French)
        return nullptr;

    const std::string_view text = end != nullptr ? std::string_view(begin, (size_t) (end - begin)) : std::string_view(begin);

    if (text.size() < 2)
        return nullptr;

    const auto& table = French_();
    const auto it = table.find(text);
    return it != table.end() ? it->second : nullptr;
}
} // namespace

const char* const kNames[Count] = { "English", "Fran\303\247ais" };

void Set(int language)
{
    language = language > English && language < Count ? language : English;

    if (g_language.exchange(language) == language && (GImTranslate != nullptr) == (language != English))
        return;

    GImTranslate = language != English ? &Find : nullptr;
}

int Get() { return g_language.load(std::memory_order_relaxed); }

const char* T(const char* text)
{
    const char* other = Find(text, nullptr);
    return other != nullptr ? other : text;
}
} // namespace Lang
