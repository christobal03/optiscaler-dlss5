#pragma once

// The look of what is said over the game: a dark, rounded panel in the typeface of Windows, with the buttons drawn as they are on the
// gamepad or the keyboard. For the guides of DLSS 5 (dlssnr/DlssNr_Menu.cpp).

#include <imgui/imgui.h>
#include <imgui/imgui_internal.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace Panel
{
inline constexpr ImVec4 kWhite(0.96f, 0.97f, 0.98f, 1.0f), kSoft(0.74f, 0.77f, 0.81f, 1.0f), kFaint(0.60f, 0.63f, 0.68f, 1.0f), kGreen(0.44f, 0.83f, 0.42f, 1.0f),
    kOrange(1.0f, 0.72f, 0.30f, 1.0f);

// Windows' own, found once. nullptr where it is not there (Linux): the font of the menu then.
inline ImFont* Face(bool strong)
{
    static ImFont* faces[2] {};
    static bool tried = false;
    ImFontAtlas* const atlas = ImGui::GetIO().Fonts;

    // The menu was begun anew, and these are gone with the last one.
    if (!tried || (faces[0] != nullptr && !atlas->Fonts.contains(faces[0])))
    {
        tried = true;
        faces[0] = faces[1] = nullptr;
        wchar_t folder[MAX_PATH] {};
        GetWindowsDirectoryW(folder, MAX_PATH);
        const char* const files[2] = { "segoeui.ttf", "seguisb.ttf" };

        for (int i = 0; i < 2; ++i)
        {
            std::error_code error;
            const auto path = std::filesystem::path(folder) / "Fonts" / files[i];

            if (std::filesystem::exists(path, error))
                faces[i] = atlas->AddFontFromFileTTF(path.string().c_str(), 24.0f);
        }
    }

    return faces[strong ? 1 : 0] != nullptr ? faces[strong ? 1 : 0] : faces[0];
}

struct State
{
    float unit = 24.0f; // the height of a line of plain text
    float width = 0.0f; // of the text at most
    float left = 0.0f;
    bool ready = true;  // the answers are taken now
    bool pad = true;    // A, B, X and Y are those of a gamepad, and not letters
    float column = 0.0f; // where what a key does is written, one under the other
    float shown = 1.0f;
};
inline State g;

// What a colour is on the screen of the game: set by the menu, where the game is in HDR.
inline ImVec4 (*toned)(const ImVec4&) = nullptr;
inline ImVec4 Tone(const ImVec4& c) { return toned != nullptr ? toned(c) : c; }

inline ImU32 Colour(const ImVec4& c, float alpha = 1.0f) 
{
    const ImVec4 t = Tone(c);
    return ImGui::GetColorU32(ImVec4(t.x, t.y, t.z, t.w * alpha));
}

// y: 0 at the top, 0.5 in the middle, 1 at the bottom, or between them, where it hangs from its top or stands on its bottom. light: a line
// over the game, and not something to answer. Ends with End(), whatever comes back.
inline bool Begin(const char* id, float y, float widest, float unit, bool light = false, float alpha = 0.93f)
{
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    g.unit = unit;
    g.ready = true;
    g.column = 0.0f;
    const float hold = y < 0.4f ? 0.0f : y > 0.6f ? 1.0f : 0.5f;
    // In a narrow window more of it, for the lines not to break in twos.
    g.width = std::min(std::max(vp->WorkSize.x * widest, unit * 25.0f), vp->WorkSize.x * 0.94f);

    // It comes up softly, each time it was away.
    static ImGuiStorage since;
    ImGuiStorage* const store = &since;
    const ImGuiID key = ImHashStr(id);
    const float now = (float) ImGui::GetTime(), last = store->GetFloat(key, -10.0f), first = now - last > 0.25f ? now : store->GetFloat(key + 1, now);
    store->SetFloat(key, now), store->SetFloat(key + 1, first);
    g.shown = std::clamp((now - first) / 0.18f, 0.0f, 1.0f);

    const float pad = unit * (light ? 0.6f : 1.15f), round = unit * (light ? 0.55f : 0.8f);
    const float at = vp->WorkPos.y + vp->WorkSize.y * y + (1.0f - g.shown) * unit * (light ? 0.0f : hold < 0.5f ? -0.4f : 0.4f);
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, at), ImGuiCond_Always, ImVec2(0.5f, hold));
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, g.shown);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(pad, pad * 0.85f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, round);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(unit * 0.4f, unit * 0.32f));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, Tone(ImVec4(0.055f, 0.063f, 0.078f, alpha)));
    ImGui::PushStyleColor(ImGuiCol_Border, Tone(ImVec4(1.0f, 1.0f, 1.0f, 0.10f)));
    const bool open = ImGui::Begin(id, nullptr,
                                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing |
                                       ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoMove);
    g.left = ImGui::GetCursorScreenPos().x;

    // A shadow under it, on what is behind.
    if (!light)
    {
        const ImVec2 a = ImGui::GetWindowPos(), b(a.x + ImGui::GetWindowSize().x, a.y + ImGui::GetWindowSize().y);

        for (int i = 6; i > 0; --i)
        {
            const float o = unit * 0.13f * i;
            ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(a.x - o, a.y - o * 0.6f), ImVec2(b.x + o, b.y + o * 1.3f), IM_COL32(0, 0, 0, (int) (15 * g.shown)), round + o);
        }
    }

    ImGui::PushFont(Face(false), unit);
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + g.width);
    ImGui::PushStyleColor(ImGuiCol_Text, Tone(kWhite));
    ImGui::PushStyleColor(ImGuiCol_TextDisabled, Tone(kFaint));
    return open;
}

inline void End()
{
    ImGui::PopStyleColor(2);
    ImGui::PopTextWrapPos();
    ImGui::PopFont();
    ImGui::End();
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(5);
}

inline void Words(const char* text, float size, const ImVec4& colour, bool strong = false)
{
    ImGui::PushFont(Face(strong), g.unit * size);
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + g.width);
    ImGui::PushStyleColor(ImGuiCol_Text, Tone(colour));
    ImGui::TextUnformatted(text);
    ImGui::PopStyleColor();
    ImGui::PopTextWrapPos();
    ImGui::PopFont();
}

inline void Title(const char* text) { Words(text, 1.45f, kWhite, true); }
inline void Plain(const char* text) { Words(text, 1.0f, kSoft); }
inline void Small(const char* text, const ImVec4& colour = kFaint) { Words(text, 0.8f, colour); }
inline void Gap(float lines = 0.35f) { ImGui::Dummy(ImVec2(1.0f, g.unit * lines)); }

// A thin line across, as wide as what is there already.
inline void Rule()
{
    Gap(0.15f);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float w = ImGui::GetWindowSize().x - 2.0f * ImGui::GetStyle().WindowPadding.x;
    ImGui::GetWindowDrawList()->AddRectFilled(p, ImVec2(p.x + w, p.y + 1.0f), Colour(kWhite, 0.12f));
    Gap(0.2f);
}

// ---- A button, as it is on the gamepad (A, B, X, Y in their colours, the others long) or the keyboard; "<", ">", "^", "v" are arrows.

inline void Arrow(ImDrawList* d, ImVec2 c, float r, char way, ImU32 colour)
{
    const ImVec2 t[4][3] = { { { -0.45f, 0.0f }, { 0.35f, -0.6f }, { 0.35f, 0.6f } }, { { 0.45f, 0.0f }, { -0.35f, 0.6f }, { -0.35f, -0.6f } },
                             { { 0.0f, -0.45f }, { 0.6f, 0.35f }, { -0.6f, 0.35f } }, { { 0.0f, 0.45f }, { -0.6f, -0.35f }, { 0.6f, -0.35f } } };
    const auto& k = t[way == '<' ? 0 : way == '>' ? 1 : way == '^' ? 2 : 3];
    d->AddTriangleFilled(ImVec2(c.x + k[0].x * r, c.y + k[0].y * r), ImVec2(c.x + k[1].x * r, c.y + k[1].y * r), ImVec2(c.x + k[2].x * r, c.y + k[2].y * r), colour);
}

inline float CapWidth(const char* key, float high)
{
    if (key[1] == 0)
        return high;

    ImGui::PushFont(Face(true), high * 0.56f);
    const float w = ImGui::CalcTextSize(key).x + high * 0.7f;
    ImGui::PopFont();
    return std::max(w, high);
}

inline void Cap(const char* key, ImVec2 at, float high, float alpha)
{
    auto* d = ImGui::GetWindowDrawList();
    const float w = CapWidth(key, high);
    const bool one = key[1] == 0;
    const bool arrow = one && strchr("<>^v", key[0]) != nullptr;
    const char* const letters = "ABXY";
    const char* const letter = one && g.pad ? strchr(letters, key[0]) : nullptr;
    static const ImVec4 kPad[4] = { { 0.36f, 0.72f, 0.30f, 1.0f }, { 0.84f, 0.27f, 0.25f, 1.0f }, { 0.23f, 0.50f, 0.86f, 1.0f }, { 0.90f, 0.70f, 0.16f, 1.0f } };
    const ImVec2 mid(at.x + w * 0.5f, at.y + high * 0.5f);

    if (letter != nullptr)
        d->AddCircleFilled(mid, high * 0.5f, Colour(kPad[letter - letters], alpha), 32);
    else
    {
        d->AddRectFilled(at, ImVec2(at.x + w, at.y + high), Colour(ImVec4(0.26f, 0.29f, 0.34f, 1.0f), alpha), high * 0.28f);
        d->AddRect(at, ImVec2(at.x + w, at.y + high), Colour(ImVec4(1.0f, 1.0f, 1.0f, 0.16f), alpha), high * 0.28f);
    }

    if (arrow)
        Arrow(d, mid, high * 0.3f, key[0], Colour(kWhite, alpha));
    else
    {
        ImGui::PushFont(Face(true), high * (letter != nullptr ? 0.66f : 0.56f));
        const ImVec2 s = ImGui::CalcTextSize(key);
        d->AddText(ImVec2(mid.x - s.x * 0.5f, mid.y - s.y * 0.52f), Colour(kWhite, alpha), key);
        ImGui::PopFont();
    }
}

inline std::vector<std::string> Split(const std::string& keys)
{
    std::vector<std::string> each;

    for (size_t i = 0; i < keys.size();)
    {
        const size_t j = std::min(keys.find('|', i), keys.size());

        if (j > i)
            each.push_back(keys.substr(i, j - i));

        i = j + 1;
    }

    return each;
}

inline float CapsWidth(const std::string& keys, float high)
{
    float w = 0.0f;

    for (const auto& one : Split(keys))
        w += CapWidth(one.c_str(), high) + high * 0.18f;

    return w;
}

// Keys, a | between two of them, and what they do. beside: on the line of the one before, where there is room.
inline void Key(const std::string& keys, const char* does, bool beside, bool main = false, float size = 1.0f)
{
    const float high = g.unit * 1.32f * size, gap = high * 0.3f, alpha = g.ready ? 1.0f : 0.38f;
    const auto each = Split(keys);
    float w = CapsWidth(keys, high);
    const float text = g.column > 0.0f ? std::max(g.column, w) : w;
    w = text;

    ImGui::PushFont(Face(main), g.unit * size);
    w += gap + ImGui::CalcTextSize(does).x;
    ImGui::PopFont();

    if (beside && ImGui::GetItemRectMax().x + high * 1.1f + w < g.left + g.width)
        ImGui::SameLine(0.0f, high * 1.1f);

    ImVec2 at = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(w, high));

    const float from = at.x;

    for (const auto& one : each)
    {
        Cap(one.c_str(), at, high, alpha);
        at.x += CapWidth(one.c_str(), high) + gap * 0.6f;
    }

    at.x = from + text;

    ImGui::PushFont(Face(main), g.unit * size);
    ImGui::GetWindowDrawList()->AddText(ImVec2(at.x + gap * 0.4f, at.y + (high - ImGui::GetTextLineHeight()) * 0.5f), Colour(main ? kWhite : kSoft, alpha), does);
    ImGui::PopFont();
}

struct Press
{
    std::string keys;
    const char* does; // translated
    bool main = false;
};

// One under the other, what they do in a column.
inline void List(const std::vector<Press>& all, float size = 1.0f)
{
    const float high = g.unit * 1.32f * size;

    for (const auto& one : all)
        g.column = std::max(g.column, CapsWidth(one.keys, high));

    for (const auto& one : all)
        Key(one.keys, one.does, false, one.main, size);

    g.column = 0.0f;
}

// All on one line, smaller where they do not fit.
inline void Row(const std::vector<Press>& all, float size = 1.0f)
{
    const float high = g.unit * 1.32f * size;
    float w = 0.0f;

    for (const auto& one : all)
    {
        ImGui::PushFont(Face(one.main), g.unit * size);
        w += CapsWidth(one.keys, high) + high * 0.3f + ImGui::CalcTextSize(one.does).x + high * 1.1f;
        ImGui::PopFont();
    }

    const float fit = std::min(1.0f, g.width / std::max(w, 1.0f));

    for (size_t i = 0; i < all.size(); ++i)
        Key(all[i].keys, all[i].does, i > 0, all[i].main, size * fit);
}

// How far it is, in lines of text.
inline void Bar(float part, float wide)
{
    auto* d = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float w = g.unit * wide, h = g.unit * 0.34f;
    d->AddRectFilled(p, ImVec2(p.x + w, p.y + h), Colour(kWhite, 0.12f), h * 0.5f);

    if (part > 0.0f)
        d->AddRectFilled(p, ImVec2(p.x + std::max(w * std::min(part, 1.0f), h), p.y + h), Colour(kGreen), h * 0.5f);

    ImGui::Dummy(ImVec2(w, h));
}

// A number between two arrows, in the middle.
inline void Choose(const char* value, const char* unit, bool lower, bool higher)
{
    const float high = g.unit * 3.1f;
    // A word takes more room than a number.
    const float size = g.unit * (value[0] >= '0' && value[0] <= '9' ? 2.9f : 2.2f);
    ImGui::PushFont(Face(true), size);
    const ImVec2 s = ImGui::CalcTextSize(value);
    ImGui::PopFont();
    const float aside = std::max(g.unit * 4.4f, s.x * 0.5f + g.unit * 1.8f);
    const float w = std::max(ImGui::GetWindowSize().x - 2.0f * ImGui::GetStyle().WindowPadding.x, std::max(g.unit * 13.0f, 2.0f * (aside + g.unit)));
    const ImVec2 at = ImGui::GetCursorScreenPos(), mid(at.x + w * 0.5f, at.y + high * 0.5f);
    auto* d = ImGui::GetWindowDrawList();

    for (int i = 0; i < 2; ++i)
    {
        const bool can = i == 0 ? lower : higher;
        const ImVec2 c(mid.x + (i == 0 ? -1.0f : 1.0f) * aside, mid.y);
        d->AddCircleFilled(c, g.unit * 0.95f, Colour(kWhite, can ? 0.12f : 0.04f), 32);
        Arrow(d, c, g.unit * 0.48f, i == 0 ? '<' : '>', Colour(kWhite, can ? 0.95f : 0.18f));
    }

    ImGui::PushFont(Face(true), size);
    d->AddText(ImVec2(mid.x - s.x * 0.5f, mid.y - s.y * 0.54f), Colour(kGreen), value);
    ImGui::PopFont();
    ImGui::Dummy(ImVec2(w, high));
    ImGui::PushFont(Face(false), g.unit * 0.9f);
    const ImVec2 u = ImGui::CalcTextSize(unit);
    d->AddText(ImVec2(mid.x - u.x * 0.5f, at.y + high), Colour(kFaint), unit);
    ImGui::PopFont();
    ImGui::Dummy(ImVec2(std::max(w, u.x), u.y));
}

// How far one is in a few questions.
inline void Steps(int at, int of)
{
    auto* d = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float w = g.unit * 1.5f, h = std::max(g.unit * 0.14f, 2.0f);

    for (int i = 0; i < of; ++i)
        d->AddRectFilled(ImVec2(p.x + i * (w + h * 2.0f), p.y), ImVec2(p.x + i * (w + h * 2.0f) + w, p.y + h), Colour(i <= at ? kGreen : kWhite, i <= at ? 1.0f : 0.14f), h);

    ImGui::Dummy(ImVec2(of * (w + h * 2.0f), h));
}

inline void Box(bool on, const char* key, const char* what)
{
    const float side = g.unit * 0.85f;
    const ImVec2 at = ImGui::GetCursorScreenPos();
    auto* d = ImGui::GetWindowDrawList();
    d->AddRectFilled(at, ImVec2(at.x + side, at.y + side), Colour(on ? kGreen : kWhite, on ? 0.9f : 0.08f), side * 0.25f);
    d->AddRect(at, ImVec2(at.x + side, at.y + side), Colour(kWhite, on ? 0.0f : 0.25f), side * 0.25f);

    if (on)
        ImGui::RenderCheckMark(d, ImVec2(at.x + side * 0.22f, at.y + side * 0.22f), IM_COL32(15, 20, 15, 255), side * 0.58f);

    ImGui::Dummy(ImVec2(side, side));
    ImGui::SameLine(0.0f, side * 0.5f);
    Key(key, what, false, false, 0.78f);
}
} // namespace Panel
