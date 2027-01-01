#pragma once

// Frames that come late although the graphics card has time to spare on average: the ones with a pass on them are longer than a frame may
// be, and the others are short. A Plague Tale, 01/01: 27 and 41 ms in turn, at 88 % of load, and Auto thought all was well.
// Pure logic, as DlssNr_Auto.h.

namespace DlssNrAuto
{
struct Longest
{
    double budget = 0.0;   // ms a frame may take; 0: nothing holds the frame rate
    double game = -1.0;    // ms, the game alone; below 0: not known
    double carried = 0.0;  // ms of DLSS 5 on a frame without a pass
    double longest = 0.0;  // and on the one that takes longest
    int uneven = 0;        // FrameMeter
    double load = -1.0;    // percent
    double slow = 0.0;     // ms, the long frames as they came

    // part: what the pass on it would cost against now.
    double At(double part) const { return game + carried + (longest > carried ? longest - carried : 0.0) * part; }
    bool Known() const { return budget > 0.0 && game >= 0.0 && longest > 0.0; }
    // Would not fit. Not known is not too long.
    bool TooLong(double part = 1.0) const { return Known() && At(part) > budget * 0.97; }
    // All the passes on one frame, ms of them together: too long?
    bool Piled(double passes) const { return Known() && game + carried + passes > budget * 0.97; }
    // And it shows, and it is ours: with frames that fit, what comes late is the game's, the disk's or the processor's.
    bool Late() const { return (uneven >= 1 || slow > budget * 1.08) && load >= 70.0 && TooLong(); }
};
} // namespace DlssNrAuto
