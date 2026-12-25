#pragma once

// Asks Windows what the GPU was doing when it was lost (DRED: the last operations of every command list, and the texture
// behind a memory fault), and writes it to %LOCALAPPDATA%\\OptiScaler-DLSS5\\gpu-crash.txt at that very moment. The next
// "Copy report" includes it.
#include <d3d12.h>
#include <string>

namespace DlssNr::GpuTrace
{
// Before the game makes its device. Does nothing unless CrashTrace is on.
void Enable();
// Waits, on a thread of Windows' own, for this device to be lost. Once per device.
void Watch(ID3D12Device* device);
// Whether this game has lost the GPU before.
bool GameLostGpu();
// It loses it when the model has worked in its menu before a level is loaded.
bool IsSilentHill2();
// The last trace, as text; empty when there is none.
std::string Last();
// While tracing, names the work that follows in a command list.
void Mark(ID3D12GraphicsCommandList* list, const wchar_t* what);
} // namespace DlssNr::GpuTrace
