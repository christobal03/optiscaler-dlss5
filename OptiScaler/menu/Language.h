#pragma once

// The language of the menu. Everything is written in English in the code; a table per language (menu/lang) gives the other text for
// it, whole sentence for whole sentence. What is not in the table stays in English.
//
// Most of it goes by itself: Dear ImGui asks the table for every text it is about to measure or draw (GImTranslate, imgui.cpp), so
// that the names the menu goes by inside stay the English ones. T is for what is put together before it gets there.
namespace Lang
{
enum : int
{
    English = 0,
    French = 1,
    German = 2,
    Spanish = 3,
    Portuguese = 4,
    Count
};

void Set(int language);
int Get();

// The one of Windows, English where there is no table for it.
int OfWindows();

// The same text when there is no other for it. With its %d and %s, in the same order.
const char* T(const char* text);

// Names of the languages, each in its own.
extern const char* const kNames[Count];
} // namespace Lang
