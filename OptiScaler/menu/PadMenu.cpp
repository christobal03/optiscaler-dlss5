#include "pch.h"
#include "PadMenu.h"
#include "Language.h"
#include "Panel.h"

#include <Config.h>
#include <menu/input/input_system.h>
#include <imgui/imgui_internal.h>

#include <Xinput.h>
#include <bit>
#include <unordered_map>
#include <utility>

// [OptiScaler] in imgui_widgets.cpp: the slider that is steered to, each frame it is drawn. True: it was changed here.
extern bool (*GImGuiSliderSteered)(ImGuiID id, ImGuiDataType type, void* data, const char* label, const char* format);

namespace PadMenu
{
static XINPUT_GAMEPAD g_pad {};
static bool g_there = false;
static WORD g_was = 0;      // the buttons, a frame ago
static bool g_last = false; // the gamepad was used later than the keyboard and the mouse
static bool g_open = false;
static bool g_wantsClosed = false, g_wantsFocus = false;
static bool g_wantsSave = false; // as the button that saves, at the very end of every tab
static bool g_showFocus = false; // and it is seen where that is
static int g_tab = 0;
static bool g_aside = false;
static float g_hintsTop = 0.0f; // where the line with the buttons begins, as it was last drawn

static bool g_capturing = false;
static WORD g_captured = 0;
static double g_captureEnds = 0.0;
static int g_captureSays = 0;

// Of the slider that is steered to.
static struct
{
    ImGuiID id = 0;
    int frame = -10;
    std::string label, value;
} g_slider;

struct Before
{
    unsigned char bytes[8] {};
};
static std::unordered_map<ImGuiID, Before> g_before; // what each slider was at when it was steered to first, since the menu is open
static bool g_undo = false;
static bool g_tuning = false; // it was taken hold of by left or right alone, with the menu aside, and is let go of with them

// Left with nothing there leads to the tabs, and right from them back to where one was.
static struct
{
    ImGuiID id = 0, scope = 0, window = 0;
    ImGuiNavLayer layer = ImGuiNavLayer_Main;
    ImRect rect;
} g_left, g_back;
static int g_leftAt = -1; // the frame left was pressed on
static bool g_wantsTabs = false;

static bool Down(WORD b) { return (g_pad.wButtons & b) != 0; }
static bool Pressed(WORD b) { return Down(b) && (g_was & b) == 0; }

static bool OnSlider() { return g_slider.id != 0 && ImGui::GetCurrentContext() != nullptr && ImGui::GetFrameCount() - g_slider.frame <= 1; }

// Among the tabs on the left. What is right of them is not found from there by itself.
static bool OnTabs()
{
    const ImGuiWindow* w = ImGui::GetCurrentContext()->NavWindow;
    return w != nullptr && ImGui::GetIO().NavVisible && strstr(w->Name, "##MenuSidebar") != nullptr;
}

static bool Holding()
{
    const ImGuiContext& g = *ImGui::GetCurrentContext();
    return g.ActiveId != 0 && g.ActiveId == g_slider.id;
}

static void LeftPressed()
{
    const ImGuiContext& g = *ImGui::GetCurrentContext();

    if (g.NavWindow == nullptr || g.NavId == 0 || g.ActiveId != 0 || g.OpenPopupStack.Size > 0 || OnTabs())
        return;

    // An open part of the menu is closed with it, and that is all.
    if (g.NavWindow->StateStorage.GetInt(g.NavId, 0) != 0)
        return;

    g_left.id = g.NavId, g_left.scope = g.NavFocusScopeId, g_left.window = g.NavWindow->ID, g_left.layer = g.NavLayer;
    g_left.rect = g.NavWindow->NavRectRel[g.NavLayer];
    g_leftAt = g.FrameCount;
}

static bool Steered(ImGuiID id, ImGuiDataType type, void* data, const char* label, const char* format)
{
    const size_t size = ImGui::DataTypeGetInfo(type)->Size;

    if (size > sizeof(Before::bytes))
        return false;

    auto [at, isNew] = g_before.try_emplace(id);

    if (isNew)
        memcpy(at->second.bytes, data, size);

    bool changed = false;

    if (g_undo)
    {
        g_undo = false;

        if (memcmp(data, at->second.bytes, size) != 0)
        {
            memcpy(data, at->second.bytes, size);
            changed = true;

            // Those that wait for the end of a change are to hear of this one too.
            ImGuiContext& g = *ImGui::GetCurrentContext();
            g.DeactivatedItemData.ID = id;
            g.DeactivatedItemData.ElapseFrame = g.FrameCount;
            g.DeactivatedItemData.HasBeenEditedBefore = true;
        }
    }

    char value[64] {};
    ImGui::DataTypeFormatString(value, sizeof(value), type, data, format);
    const char* end = strstr(label, "##");
    g_slider.id = id, g_slider.frame = ImGui::GetFrameCount();
    g_slider.label = end != nullptr ? std::string(label, end) : std::string(label);
    g_slider.value = value;
    return changed;
}

bool Here() { return g_there; }

std::string Name(int buttons)
{
    static constexpr struct { WORD b; const char* name; } kNames[] = {
        { XINPUT_GAMEPAD_LEFT_SHOULDER, "LB" }, { XINPUT_GAMEPAD_RIGHT_SHOULDER, "RB" }, { XINPUT_GAMEPAD_LEFT_THUMB, "L3" },
        { XINPUT_GAMEPAD_RIGHT_THUMB, "R3" }, { XINPUT_GAMEPAD_BACK, "Select" }, { XINPUT_GAMEPAD_START, "Start" },
        { XINPUT_GAMEPAD_A, "A" }, { XINPUT_GAMEPAD_B, "B" }, { XINPUT_GAMEPAD_X, "X" }, { XINPUT_GAMEPAD_Y, "Y" },
        { XINPUT_GAMEPAD_DPAD_UP, "Up" }, { XINPUT_GAMEPAD_DPAD_DOWN, "Down" }, { XINPUT_GAMEPAD_DPAD_LEFT, "Left" }, { XINPUT_GAMEPAD_DPAD_RIGHT, "Right" } };
    std::string s;

    for (const auto& n : kNames)
        if ((buttons & n.b) != 0)
            s += (s.empty() ? "" : " + ") + std::string(Lang::T(n.name));

    return s;
}

void StartCapture() { g_capturing = true, g_captured = 0, g_captureEnds = ImGui::GetTime() + 10.0, g_captureSays = 0; }

int Captured()
{
    const int says = g_captureSays;
    g_captureSays = 0;
    return says;
}

bool Tick(bool menuOpen)
{
    if (GImGuiSliderSteered == nullptr)
        GImGuiSliderSteered = Steered;

    DWORD foreground = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &foreground);
    XINPUT_GAMEPAD pad {};
    g_there = OptiInput::ReadGamepad(pad);

    if (!g_there || foreground != GetCurrentProcessId())
        pad = {};

    g_was = g_pad.wButtons;
    g_pad = pad;

    if (menuOpen != g_open)
    {
        g_open = menuOpen;
        g_before.clear();
        g_slider.id = 0;
        g_undo = g_tuning = g_aside = g_capturing = false;
        g_wantsClosed = false, g_tab = 0;
        g_leftAt = -1, g_wantsTabs = false, g_back.id = 0;
        g_wantsFocus = menuOpen, g_showFocus = g_last;
    }

    if (g_pad.wButtons != 0)
        g_last = true;
    else if (!g_there)
        g_last = false;

    const int asked = Config::Instance()->MenuPadButtons.value_or_default();
    const WORD chord = asked > 0 ? (WORD) asked : 0;
    OptiInput::KeepFromGame(chord);

    if (g_capturing || chord == 0 || std::popcount(chord) < 2)
        return false;

    if ((g_pad.wButtons & chord) != chord || (g_was & chord) == chord)
        return false;

    // Neither the one that opens it nor the one that closes it is for the game.
    OptiInput::KeepFromGameUntilUp();
    return true;
}

void Feed(ImGuiIO& io)
{
    if (!g_there)
        return;

    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    io.ConfigNavMoveSetMousePos = false;

    if (g_capturing)
    {
        // The buttons are what is asked for, not orders.
        g_captured |= g_pad.wButtons;

        if (g_captured != 0 && g_pad.wButtons == 0)
        {
            g_capturing = false;
            g_captureSays = std::popcount(g_captured) >= 2 ? g_captured : -1;
        }
        else if (ImGui::GetTime() > g_captureEnds)
            g_capturing = false, g_captureSays = -1;

        return;
    }

    ImGuiContext& g = *ImGui::GetCurrentContext();
    const auto stick = [](SHORT v) { return v > 12000 ? 1 : v < -12000 ? -1 : 0; };
    const int sx = stick(g_pad.sThumbLX), sy = stick(g_pad.sThumbLY);
    // One way at a time: a stick is never straight.
    const bool across = std::abs((int) g_pad.sThumbLX) > std::abs((int) g_pad.sThumbLY);
    bool left = Down(XINPUT_GAMEPAD_DPAD_LEFT) || (across && sx < 0), right = Down(XINPUT_GAMEPAD_DPAD_RIGHT) || (across && sx > 0);
    const bool up = Down(XINPUT_GAMEPAD_DPAD_UP) || (!across && sy > 0), down = Down(XINPUT_GAMEPAD_DPAD_DOWN) || (!across && sy < 0);

    const bool popup = g.OpenPopupStack.Size > 0;
    g_aside = Down(XINPUT_GAMEPAD_X) && !popup && !io.WantTextInput;

    // A slider is moved once it was chosen, like everything else: left and right only walk by it. With the menu aside there is
    // nothing to walk through, and they take hold of it by themselves.
    if (OnSlider() && !popup)
    {
        const bool held = Holding();

        if ((left || right) && (g_aside || g_tuning))
        {
            if (!held && g.ActiveId == 0)
            {
                g.NavInputSource = ImGuiInputSource_Gamepad;
                g.NavNextActivateId = g_slider.id;
                g.NavNextActivateFlags = ImGuiActivateFlags_PreferTweak;
                g_tuning = true;
            }

            if (!held)
                left = right = false;
        }
        else if (g_tuning)
        {
            if (held)
                ImGui::ClearActiveID();

            g_tuning = false;
        }

        if (Pressed(XINPUT_GAMEPAD_Y))
        {
            if (held)
                ImGui::ClearActiveID();

            g_undo = true;
        }
    }
    else
        g_tuning = g_undo = false;

    static bool wasLeft = false;

    if (left && !wasLeft && !g_aside)
        LeftPressed();

    wasLeft = left;

    if (right && OnTabs() && !popup)
        right = false, g_wantsFocus = g_showFocus = true;

    const bool calm = !g_aside; // while it is aside only the slider is moved: nobody sees where one would be going
    io.AddKeyEvent(ImGuiKey_GamepadDpadLeft, left && (calm || Holding()));
    io.AddKeyEvent(ImGuiKey_GamepadDpadRight, right && (calm || Holding()));
    io.AddKeyEvent(ImGuiKey_GamepadDpadUp, up && calm);
    io.AddKeyEvent(ImGuiKey_GamepadDpadDown, down && calm);
    io.AddKeyEvent(ImGuiKey_GamepadFaceDown, Down(XINPUT_GAMEPAD_A) && calm);
    // Slower and faster, of a slider.
    io.AddKeyEvent(ImGuiKey_GamepadL1, g_pad.bLeftTrigger > 100);
    io.AddKeyEvent(ImGuiKey_GamepadR1, g_pad.bRightTrigger > 100);

    // Its right stick is what ImGui calls the left one: to scroll.
    const auto part = [&](SHORT v, int way) { const float f = way * v / 32767.0f; return calm && f > 0.25f ? std::min(f, 1.0f) : 0.0f; };
    io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickUp, part(g_pad.sThumbRY, 1) > 0.0f, part(g_pad.sThumbRY, 1));
    io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickDown, part(g_pad.sThumbRY, -1) > 0.0f, part(g_pad.sThumbRY, -1));

    // Back: out of a list, a text or a slider first, then out of the menu.
    static bool backOut = false;

    if (Pressed(XINPUT_GAMEPAD_B) && calm)
    {
        backOut = popup || g.ActiveId != 0 || io.WantTextInput;

        if (!backOut)
            g_wantsClosed = true;
    }

    io.AddKeyEvent(ImGuiKey_GamepadFaceRight, Down(XINPUT_GAMEPAD_B) && backOut);

    // Not with others: that is how the menu is closed.
    if (Pressed(XINPUT_GAMEPAD_BACK) && calm && !popup && std::popcount((unsigned int) g_pad.wButtons) == 1)
    {
        if (g.ActiveId != 0)
            ImGui::ClearActiveID();

        g_tuning = false;
        g_wantsSave = true;
    }

    // When let go of, and only one of them: both together are the beginning of the buttons that close it.
    static WORD shoulders = 0;
    constexpr WORD kBoth = XINPUT_GAMEPAD_LEFT_SHOULDER | XINPUT_GAMEPAD_RIGHT_SHOULDER;
    shoulders |= g_pad.wButtons & kBoth;

    if ((g_pad.wButtons & kBoth) == 0 && shoulders != 0)
    {
        if (calm && !popup && shoulders != kBoth)
            g_tab = shoulders == XINPUT_GAMEPAD_LEFT_SHOULDER ? -1 : 1;

        shoulders = 0;
    }
}

void After()
{
    const ImGuiIO& io = ImGui::GetIO();

    if (io.MouseDelta.x != 0.0f || io.MouseDelta.y != 0.0f || ImGui::IsMouseDown(0) || io.InputQueueCharacters.Size > 0)
        g_last = false;

    for (ImGuiKey key = ImGuiKey_Tab; key < ImGuiKey_GamepadStart && g_last; key = (ImGuiKey) (key + 1))
        if (ImGui::IsKeyPressed(key, false))
            g_last = false;

    // Two frames later: led nowhere, or to whichever tab was at that height.
    if (g_leftAt >= 0 && ImGui::GetFrameCount() - g_leftAt >= 2)
    {
        g_leftAt = -1;

        if (OnTabs() || ImGui::GetCurrentContext()->NavId == g_left.id)
            g_wantsTabs = true, g_back = g_left;
    }

    // The same with the arrow keys. With the menu aside, the press that asked for it was made before the slider was taken hold of: it
    // is made again.
    static int stage = 0, way = 0;
    ImGuiContext& g = *ImGui::GetCurrentContext();
    const int pressed = ImGui::IsKeyPressed(ImGuiKey_LeftArrow, false) ? -1 : ImGui::IsKeyPressed(ImGuiKey_RightArrow, false) ? 1 : 0;

    if (pressed > 0 && OnTabs())
    {
        ImGui::NavMoveRequestCancel();
        g_wantsFocus = g_showFocus = true;
    }
    else if (pressed < 0 && !g_aside)
        LeftPressed();
    else if (stage == 0 && pressed != 0 && g_aside && OnSlider() && g.ActiveId == 0 && !io.WantTextInput && g.OpenPopupStack.Size == 0)
    {
        ImGui::NavMoveRequestCancel();
        g.NavInputSource = ImGuiInputSource_Keyboard;
        g.NavNextActivateId = g_slider.id;
        g.NavNextActivateFlags = ImGuiActivateFlags_PreferTweak;
        way = pressed, stage = 1;
        ImGui::GetIO().AddKeyEvent(way < 0 ? ImGuiKey_LeftArrow : ImGuiKey_RightArrow, false);
    }
    else if (stage == 1)
    {
        ImGui::GetIO().AddKeyEvent(way < 0 ? ImGuiKey_LeftArrow : ImGuiKey_RightArrow, true);
        stage = 2;
    }
    else if (stage >= 2)
    {
        // Two frames at least, for the press to be seen.
        if (++stage > 4 && !OptiInput::KeyDown(way < 0 ? VK_LEFT : VK_RIGHT))
        {
            ImGui::GetIO().AddKeyEvent(way < 0 ? ImGuiKey_LeftArrow : ImGuiKey_RightArrow, false);

            if (g.ActiveId != 0 && g.ActiveId == g_slider.id)
                ImGui::ClearActiveID();

            stage = 0;
        }
    }

    if (!g_last && !g_capturing)
        g_aside = !io.WantTextInput && ImGui::GetCurrentContext()->OpenPopupStack.Size == 0 && ImGui::IsKeyDown(ImGuiKey_H);
}

bool WantsClosed()
{
    const bool wants = g_wantsClosed;
    g_wantsClosed = false;

    if (wants)
        OptiInput::KeepFromGameUntilUp();

    return wants;
}

int TabStep()
{
    const int step = g_tab;
    g_tab = 0;

    if (step != 0)
        g_back.id = 0, g_wantsFocus = g_showFocus = true;

    return step;
}

void FocusHere()
{
    if (!g_wantsFocus)
        return;

    g_wantsFocus = false;
    ImGuiWindow* window = ImGui::GetCurrentWindow();

    if (ImGuiWindow* back = g_back.id != 0 ? ImGui::FindWindowByID(g_back.window) : nullptr; back != nullptr && back->WasActive)
    {
        ImGui::FocusWindow(back);
        ImGui::SetNavID(g_back.id, g_back.layer, g_back.scope, g_back.rect);
    }
    else
    {
        ImGui::FocusWindow(window);
        ImGui::NavInitWindow(window, true);
    }

    g_back.id = 0;
    ImGui::SetNavCursorVisible(g_showFocus);
}

void ThisTab()
{
    if (!g_wantsTabs)
        return;

    g_wantsTabs = false;
    ImGuiContext& g = *ImGui::GetCurrentContext();
    ImGui::FocusWindow(g.CurrentWindow);
    ImGui::SetNavID(g.LastItemData.ID, ImGuiNavLayer_Main, g.CurrentFocusScopeId, ImGui::WindowRectAbsToRel(g.CurrentWindow, g.LastItemData.Rect));
    ImGui::SetNavCursorVisible(true);
}

void Mark(const void* of)
{
    ImGuiWindow* window = ImGui::GetCurrentWindow();

    if (window->SkipItems)
        return;

    constexpr const char* kMark = "(?)";
    const ImGuiID id = window->GetID(of);
    const ImVec2 pos(window->DC.CursorPos.x, window->DC.CursorPos.y + window->DC.CurrLineTextBaseOffset), size = ImGui::CalcTextSize(kMark);
    const ImRect box(pos, ImVec2(pos.x + size.x, pos.y + size.y));
    ImGui::ItemSize(size, 0.0f);
    // What cannot be changed just now can be read about all the same.
    ImGui::PushItemFlag(ImGuiItemFlags_Disabled, false);

    if (ImGui::ItemAdd(box, id))
    {
        ImGui::ItemHoverable(box, id, ImGui::GetCurrentContext()->LastItemData.ItemFlags);
        ImGui::RenderNavCursor(box, id);
        ImGui::GetWindowDrawList()->AddText(pos, ImGui::GetColorU32(ImGuiCol_TextDisabled), kMark);
    }

    ImGui::PopItemFlag();
}

bool WantsSave() { return std::exchange(g_wantsSave, false); }

bool PressedY() { return g_open && !g_aside && Pressed(XINPUT_GAMEPAD_Y); }

void TabChosen()
{
    g_back.id = 0;

    if (ImGui::GetIO().NavVisible)
        g_wantsFocus = g_showFocus = true;
}

bool Aside() { return g_open && g_aside; }

void Closed() { g_aside = false; }

float HintsTop() { return g_hintsTop; }

void Draw(float scale, float textSize)
{
    if (Aside())
        for (ImGuiWindow* w : ImGui::GetCurrentContext()->Windows)
            if (w->Active && w->ParentWindow == nullptr && (strstr(w->Name, "###OptiScalerMenu") != nullptr || (w->Flags & (ImGuiWindowFlags_Tooltip | ImGuiWindowFlags_Popup)) != 0))
                w->Hidden = true;

    Panel::g.pad = g_last;

    if (Panel::Begin("OptiPadHints", 0.993f, 0.96f, textSize, true, Aside() ? 0.6f : 0.9f))
    {
        ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());

        if (!Aside())
            g_hintsTop = ImGui::GetWindowPos().y;

        std::vector<Panel::Press> keys;
        auto say = [&](const std::string& what, const char* does) { keys.push_back({ what, Lang::T(does) }); };

        if (Aside())
        {
            if (OnSlider())
            {
                Panel::Words((std::string(Lang::T(g_slider.label.c_str())) + " : " + g_slider.value).c_str(), 1.0f, Panel::kWhite, true);
                ImGui::SameLine(0.0f, 18.0f * scale);
                say("<|>", "change it");
            }

            say(g_last ? "X" : "H", "let go: the menu is back");
        }
        else if (g_last)
        {
            const bool slider = OnSlider(), held = slider && Holding();
            say(held ? "<|>" : "<|>|^|v", held ? "change it" : "move");
            say("A", held ? "done" : slider ? "change it" : "choose");

            if (slider)
            {
                say("X", "held: see the game while changing it");
                say("Y", "as it was");

                if (held)
                    say("LT", "finer");
            }
            else
                say("X", "held: see the game");

            if (!held)
            {
                say("LB|RB", "tabs");
                say("Select", "save");
                say("B", "back, close");
            }
        }
        else
        {
            if (OnSlider() && ImGui::GetIO().NavVisible)
                say(Lang::T("Space"), Holding() ? "done" : "change it");

            say("H", OnSlider() ? "held: see the game while changing it, with the left and right keys" : "held: see the game");

            if (g_there)
                say(Name(Config::Instance()->MenuPadButtons.value_or_default()), "this menu with the gamepad");
        }

        Panel::Row(keys);
    }

    Panel::End();
}
} // namespace PadMenu
