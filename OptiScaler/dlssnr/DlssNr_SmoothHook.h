#pragma once

// Measure smoothness (Test tools): what the rest of OptiScaler tells it, and what the menu asks. See DlssNr_Smooth.h.

#include <dxgi.h>
#include <string>

namespace DlssNr
{

struct SmoothStatus
{
    bool waiting = false;
    bool running = false;
    bool writing = false;
    double seconds = 0.0; // until it starts, or until it ends
    bool justStarted = false;
    bool justSaid = false;
    std::string said;
    std::string text; // the last report
};

void StartSmooth(double delay, double minutes, const std::string& notes);
void StopSmooth();
bool SmoothRunning();
SmoothStatus GetSmoothStatus();
std::string ReportNow();                  // the DLSS 5 report, as Copy report has it (DlssNr_Menu.cpp)
void SmoothFrame();                       // a frame of the game's, on its render thread
void SmoothShown(const void* swapChain, bool synced); // a frame handed to the screen, on any thread
void SmoothScreen(IDXGISwapChain* swapChain);          // and right after: what the screen has shown so far

} // namespace DlssNr
