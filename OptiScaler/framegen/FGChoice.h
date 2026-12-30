#pragma once

// Finds a frame generation that works in this game, one start of the game per try: what generates the frames is set up when the game
// starts, so nothing can be tried live.
//
// The try that is going on is kept in dlssnr-framegen.txt, beside OptiScaler. A game that closes twice before the frames were seen
// to come gets the next one at its next start; one where they do not come within a minute and a half of play gets it as well. When
// none is left, the settings from before are back. Direct3D 12.
class Config;

namespace FGChoice
{
// Before the frame generation of this start is read from the settings.
void AtStart(Config* config);

// Every frame, with the menu closed or not.
void Tick(Config* config, bool menuOpen);

// The frame generations this game comes with, by its files (looked for once, on a thread) and by what it has done so far. False is
// not a no: one can be inside the game's own file, or have OptiScaler's beside it.
struct Own
{
    bool dlssg = false, fsr = false, xefg = false;
};
Own GameHas();

// The file each needs is there, loaded or not (Direct3D 12).
bool FsrThere();
bool XeFGThere();

// One of OptiScaler's makes frames right now.
bool AtWork();

// The box in the menu.
void Draw(Config* config);
} // namespace FGChoice
