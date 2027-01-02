#pragma once

// From OptiScaler-DLSSNR-PreSR-Multipass by wilsjo2 (github.com/wilsjo2/OptiScaler-DLSSNR-PreSR-Multipass, GPL-3.0),
// as carried by ShyVortex's OptiScaler-NR-PreSR-MFG, whose runtime alias for RTX 30 it includes. Changed here: see the
// notes marked "this fork".


// Pass borrowing for multi-pass DLSS-NR.
//
// A later network pass skips the network blocks that an earlier pass of the same frame already ran at the same size,
// and takes that pass's tensor at the cut instead ("borrow pass 1's transformer", "borrow everything at 1/x size and
// below"). It works by intercepting the NR runtime's NvAPI CUDA kernel launches (D3D12 only):
//   - the first evaluation of a frame runs unchanged and is recorded as the template;
//   - an evaluation that produces a cut a later evaluation will borrow copies the handoff tensor into a snapshot
//     buffer owned by this module, right after the producing kernel;
//   - a borrowing evaluation checks every launch against the template, skips the cut's launches (returning
//     NVAPI_OK without launching), and copies the snapshot into its own consumer input before the consumer launch.
// Anything unexpected before skipping starts leaves that evaluation unchanged. Anything unexpected after skipping has
// started drops the remaining launches of that evaluation (a chained kernel must never wait on counters that a
// skipped kernel would have published) and latches borrowing off until Reset().
//
// Self-contained: Windows SDK, D3D12, NvAPI and Detours headers only, no precompiled header. Shared by OptiScaler
// (dlssnr/) and the standalone OptiScalerNR app (standalone/NrCapture).

#include <cstddef>
#include <cstdint>
#include <string>

struct ID3D12GraphicsCommandList;
struct ID3D12Object;

namespace NrPassBorrow
{

// Ordered shallowest to deepest; each cut's skipped range contains every shallower cut's range.
// Transformer: the ViT blocks between the two repacks. BelowN: every block at 1/N of the frame size and smaller.
enum class Cut : uint8_t
{
    None = 0,
    Transformer = 1,
    Below32 = 2,
    Below16 = 3,
    Below8 = 4,
    Below4 = 5,
    Below2 = 6,
};

// Map the per-pass tick-boxes to a cut. borrowBelow wins over borrowTransformer; level is 2, 4, 8, 16 or 32
// (other values clamp to the nearest). Neither ticked gives Cut::None.
Cut ChooseCut(bool borrowTransformer, bool borrowBelow, unsigned level);
const char* CutName(Cut cut); // "none", "transformer", "1/32 and below", ...

using LogFn = void (*)(int level, const char* message); // level: 0 info, 1 warning, 2 error
void SetLog(LogFn fn);

// OptiScaler: call from its existing nvapi_QueryInterface hook with the function pointer the real QueryInterface
// returned. Returns this module's wrapper for CreateCuFunction, DestroyCuFunction, DestroyCuModule and
// LaunchCuKernelChain; any other id, or a null original, comes back unchanged.
void* WrapInterface(uint32_t id, void* original);

// One frame's chain of NGX evaluations, all recorded on `list` by the calling thread.
// cuts[i] is the cut for the i-th network evaluation of the frame. Passes that re-apply instead of evaluating are not
// counted. cuts[0] must be Cut::None. evaluations may be 1 (nothing to borrow; the module stays transparent).
void BeginFrame(ID3D12GraphicsCommandList* list, const Cut* cuts, unsigned evaluations,
                bool includesNativePlan = false);
void BeginEvaluation(unsigned evaluation); // immediately before that evaluation's NGX evaluate call
enum class Outcome : uint8_t
{
    Native,   // ran unchanged (also when its cut was None, or borrowing was refused before skipping started)
    Borrowed, // skipped its cut and used the snapshot
    Dropped,  // failed after skipping started: its remaining launches were dropped; borrowing is now latched off
};
Outcome EndEvaluation(); // immediately after it
void EndFrame();

// Snapshot buffers are replaced when a cut's tensor grows (a resolution change) and when the device changes. Command
// lists recorded earlier may still refer to the old ones, so they must outlive those lists' GPU work.
// A host that tracks GPU completion calls this after each frame's evaluations (and may call it every frame): it hands
// over up to `capacity` such objects, one reference each, and returns how many (call again while it returns
// `capacity`). The host releases each once every command list recorded so far has finished on the GPU. After the
// first call this module never frees them itself. Without it they are freed a fixed number of borrowing frames later,
// which suits only a host that waits for the GPU each frame.
unsigned TakeRetired(ID3D12Object** objects, unsigned capacity);

// Clear the latched-off state and the recorded template (call when a borrow option changes or the NR features are
// recreated). Snapshot buffers are kept and released later, once the GPU can no longer be using them.
void Reset();

// Short user-facing status, e.g. "Borrowing: transformer (Model A, 310.9.16)", "Off: runtime not audited",
// "Off: hook not installed". Copies into buf (always terminated). Thread-safe.
void Status(char* buf, size_t size);

// this fork: whether anything stands in the way for good (a runtime whose kernels are others, a failure). While the
// runtime is still being looked at it does not. And the kernels of a first evaluation that was not recognised, one a line
// with the size of its parameters; empty when there is nothing new.
bool Refused();
std::string TakeUnknownSequence();

// this fork: called with every kernel the calling thread launches, just before it is. Changes nothing. nullptr ends it.
struct Seen
{
    const char* name;
    const void* params;
    unsigned int size;
    unsigned int grid[3];
    bool launched = true; // with half a pass, the others are only passed over
};
using WatchFn = void (*)(void* user, ID3D12GraphicsCommandList* list, const Seen& seen);
void Watch(WatchFn fn, void* user);

// this fork: the same for the one who reads what is skin (DlssNr_SkinRead.h), just before each kernel. It may put work of its own on the list.
void Tap(WatchFn fn, void* user);

// this fork: half a pass. Between the two calls only the kernels [from, to) of the evaluation are launched, the others are
// passed over. All they work on stays on the GPU, so an evaluation with the first of them and, on a later frame, one with the
// rest make a whole one. pass: 0 to 3, for the count of frames the model is given, which must not go twice as fast.
// EndHalf: how many kernels there were, launched or not.
void BeginHalf(unsigned pass, unsigned from, unsigned to);
unsigned EndHalf();

} // namespace NrPassBorrow
