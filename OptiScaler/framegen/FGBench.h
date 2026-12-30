#pragma once

#include <d3d12.h>
#include <dxgi.h>

// Measures a frame generation, so that several can be compared in the same game: the frame rate the game draws and the one on the
// screen, how evenly they come, the time from the start of a frame in the game to that frame on the screen, what the GPU does, and
// how good the made-up pictures are (FGJudge.h). Small grey pictures of a few seconds are kept in memory and looked at afterwards on
// a thread of its own. Each result is a line of dlssnr-framegen-compare.txt, beside OptiScaler, and of the table in the menu.
// Nothing runs, and nothing is hooked, but while one is measured. Direct3D 12.
class IFGFeature_Dx12;

namespace FGBench
{
// From the game's Present, with OptiScaler's own frame generation at work: the frame it drew, and when its next one begins.
void GameFrame(IDXGISwapChain* swapChain, ID3D12CommandQueue* queue);
void GameFrameDone();

// The upscaler ran for a new frame.
void Drawn();

// The frame generation leaves alone whatever differs between the game's frame and the one without its interface. Something that changes
// the colours of the whole screen in between, such as ReShade's effects, makes all of it interface: each frame is shown twice and
// none is made up. A small copy of both is compared twice a second for the first while; when nearly all of it differs, the one without
// the interface is no longer used until the game is started again. The box in the menu shows it, and can turn it back on.
void WatchHudless(IDXGISwapChain* swapChain, ID3D12CommandQueue* queue, IFGFeature_Dx12* fg);
bool HudlessOff(); // it did that

// Around every Present that reaches the screen.
void Shown(IDXGISwapChain* swapChain, ID3D12CommandQueue* queue);
void ShownDone(IDXGISwapChain* swapChain, UINT syncInterval);

// The box in the menu, and the seconds until it begins, to be written over the game. -1: nothing to write.
void Draw();
int Countdown();
} // namespace FGBench
