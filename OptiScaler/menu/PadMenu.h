#pragma once

#include <imgui/imgui.h>
#include <string>

// The menu with a gamepad: opened and closed by a few buttons at once, walked through, and put aside while a slider is moved, so
// that what it does to the game's picture is seen. ImGui knows how to be steered with a gamepad; which button does what is
// decided here, and it is given them here (its own reading of the gamepad is off, imgui_impl_win32.cpp).
namespace PadMenu
{
// Once a frame, before anything is made of the keys. True: the buttons for the menu were pressed.
bool Tick(bool menuOpen);

// Right before and right after ImGui::NewFrame, with the menu open.
void Feed(ImGuiIO& io);
void After();

// B with nothing left to go back from.
bool WantsClosed();

// The tab to go to: -1 the one before, 1 the next one, 0 none. Said once.
int TabStep();

// In the window of what is steered: goes to the first thing in it, after a tab was changed or the menu opened with the gamepad.
void FocusHere();
// Right after the tab that is shown, in the list of them: where left leads to when nothing else is left of where one was.
void ThisTab();
// Select: as the button that saves. Said once.
bool WantsSave();
// Just now, in a window of ours: on what it stands there.
bool PressedY();
// The "(?)" beside an option: something to go to, left and right, and not only for the mouse. ImGui::IsItemHovered() right after it says
// whether it is to be read.
void Mark(const void* of);
// A tab was taken from the list of them: on to what is in it, if that was not done with the mouse.
void TabChosen();

// Held: the menu is not to be seen.
bool Aside();

// After the menu, before the end of the frame: what each button does, or the one line that is left while the menu is aside.
void Draw(float scale, float textSize);

// Where that begins: the menu ends above it. 0: not drawn yet.
float HintsTop();

// Closed another way than by the gamepad.
void Closed();

// ---- the buttons themselves ----
bool Here(); // a gamepad is plugged in
std::string Name(int buttons);

// Asked for new ones: until they are let go of. 0: not yet, -1: given up.
void StartCapture();
int Captured();
} // namespace PadMenu
