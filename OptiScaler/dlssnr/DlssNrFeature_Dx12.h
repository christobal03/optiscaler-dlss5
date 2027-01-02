#pragma once

#include <d3d12.h>
#include <dlssnr/DlssNr_Auto.h>
#include <dlssnr/DlssNr_AutoSize.h>
#include <dlssnr/DlssNr_Even.h>
#include <dlssnr/DlssNr_Guard.h>
#include <dlssnr/DlssNr_Gains.h>
#include <dlssnr/DlssNr_Hurry.h>
#include <dlssnr/DlssNr_Held.h>
#include <dlssnr/DlssNr_Costs.h>
#include <dlssnr/DlssNr_Calibrate.h>
#include <dlssnr/DlssNr_LabLook.h>
#include <dlssnr/DlssNr_Choose.h>
#include <dlssnr/DlssNr_StyleQuest.h>
#include <dlssnr/DlssNr_Views.h>
#include <dlssnr/DlssNr_GpuLoad.h>
#include <string>

#include <optional>
#include <string>

#include <shaders/dlssnr/DlssNr_Common.h>
#include <nvsdk_ngx.h>

// DLSS 5 Neural Rendering, run over the upscaler's output.
//
// Neural Rendering is a post-process, not an upscaler and not a denoiser: it takes a finished frame plus
// depth and motion vectors and synthesises detail. NVIDIA ships no public integration for it, so it is
// driven directly through nvngx_dlssnr.dll as feature 18.
//
// OptiScaler is the right host for it because of one thing it knows that an external hook cannot: which
// NGX evaluate belongs to the upscaler and which to frame generation. Both are handed depth and motion
// vectors, so anything guessing from the parameter block alone attaches to both and runs the model twice
// per rendered frame. Here it is a lookup on the feature handle.
class Config;

namespace DlssNr
{
// The model runs immediately after the game's upscaler, before the interface is drawn. It is shown a
// display-referred proxy of that frame -- the sort of picture it was trained on -- and its answer is
// composed back over the untouched original.
// Runs the model over Output on the same command list, immediately after the upscaler has written it.
// Called only for upscaler evaluates -- never for frame generation, which is the whole point.
//
// Safe to call every frame; it builds what it needs on first use and disables itself for the session if
// anything fails, rather than retrying into a crash.
// timingQueue is the queue this command list will be executed on, when the caller knows it.
// State::currentCommandQueue only exists once a D3D12 swapchain has been created, which a Vulkan
// game never does -- so without this the pass runs and never reports what it cost.
void EvaluateAfterUpscale(ID3D12GraphicsCommandList* cmdList, NVSDK_NGX_Parameter* params,
                          ID3D12CommandQueue* timingQueue = nullptr);

// Pre-SR placement (DlssNrPreSr): called just before the game's DLSS Super Resolution evaluate. Runs the
// pass on a copy of the game's render-resolution colour and swaps that copy into the parameter block,
// so the upscaler upscales the enhanced frame. True when it swapped; EndBeforeUpscale must then be
// called with the same block once the upscaler has been evaluated, to put the game's own colour back.
// EvaluateAfterUpscale is still called after the upscaler as usual and knows not to run the model again.
bool EvaluateBeforeUpscale(ID3D12GraphicsCommandList* cmdList, NVSDK_NGX_Parameter* params,
                           ID3D12CommandQueue* timingQueue = nullptr);
void EndBeforeUpscale(NVSDK_NGX_Parameter* params);

// Which of the pictures a game draws in a frame it works on (DlssNr_Views.h). Asked once for each picture that comes out of an
// upscaler, before the calls above, which are only for the one that is Work. handle: the game's own number for it.
DlssNrViews::Verdict LookAtPicture(unsigned int handle, NVSDK_NGX_Parameter* params);
DlssNrViews::Verdict LookAtPicture(unsigned int handle, unsigned int width, unsigned int height);
bool LeavesAlone();        // several pictures of the same size: it is off for all of them
const char* PictureNote(); // for the menu; empty when there is nothing to say

// The game shuts NVIDIA's NGX down: what was had from it is not to be used again.
void GameStopsNgx();

// It stopped, and will be tried again by itself.
bool TriesAgain();

// Hot-swap comparison: what Neural Rendering runs as, live, without touching any setting. Cycled by the
// comparison key (DlssNrCompareKey) or chosen in the menu.
enum class CompareMode : int
{
    Yours = 0,   // the saved settings
    Vanilla = 1, // as OptiScaler ships it: the model every frame, full size, after the upscaler
    Off = 2
};

CompareMode GetCompareMode();
void SetCompareMode(CompareMode mode);

// A preset changes many things at once -- where the model runs, its size, the cache's switches -- and they land over
// several frames (rebuilds, the first answer at the new size). A history that took a frame from the middle of that
// can hold it: users saw a faint frozen picture over the game after the x8 preset until they clicked it again.
// This flushes every temporal history once the switch has settled (12 and 60 frames on): the edit cache, the
// model's own history, and the upscaler's (ConsumeUpscalerReset).
void RequestSettleReset();

// True once after a settle reset: the caller sets the upscaler's reset flag on this evaluation.
bool ConsumeUpscalerReset();
void CycleCompareMode();
const char* CompareModeName(CompareMode mode);
double SecondsSinceCompareSwitch();

// What is running right now, for the line on screen and the menu.
struct LiveStats
{
    bool valid = false;
    bool enabled = false;
    bool preSr = false;
    bool cache = false;
    bool benchmark = false;
    const char* mode = "";
    CompareMode compare = CompareMode::Yours;
    double renderedFps = 0.0; // frames the game renders per second -- frame generation excluded
    double nrMs = 0.0;        // the pass on the GPU, averaged
    unsigned int modelWidth = 0;
    unsigned int modelHeight = 0;
    unsigned int passes = 1;  // model passes run on the last frame the model ran
    unsigned int style = 0;   // 0 default, 1 natural, 2 cinematic
};

LiveStats GetLiveStats();

// The line on screen, drawn by the menu every frame it is wanted.
bool OverlayWanted();
void RenderOverlay(float alpha);



// Frame generation titles tag their UI layer through Streamline; a copy of it makes the HUD mask
// exact at the finished frame. Called at tag time.




// The settings panel, drawn inside OptiScaler's menu.
void RenderMenu(::Config* config, float menuResScale);
void RenderPeripheryMenu(::Config* config, float menuResScale);
void RenderLabMenu(::Config* config, float menuResScale);
void LabKeys(bool menuOpen); // every frame
bool LabLooking();           // at its pictures, on the whole screen

// Auto (keep the GPU's load under a limit) and what the frames look like, for the menu and the line on screen.
struct AutoStatus
{
    bool active = false;   // Auto is driving Speed
    bool starting = false; // safe start: Speed waits for the game to settle
    bool inMenu = false;   // and for it to load a level first
    int pace = 1;          // the Speed it chose
    int size = 0;          // percent, what DLSS 5 works at just now when it chooses that by itself; 0: it does not
    int works = 0;         // the same, whether it is by itself or not; 0: before the upscaler
    int passes = 0;        // how many run just now
    int fewer = 0;         // passes fewer than are set, for want of video memory
    bool smaller = false;  // and made for the smallest size, for the same
    double load = -1.0;    // GPU load, percent; negative when unknown
    double expected = 0.0; // the load expected with Speed one step lower; 0 at Speed 1
    int slower = 1;        // that step
    DlssNrAuto::FrameMeter::Reading frames;
    GpuLoad::Memory memory;
    std::string gpuName;
    double modelFrameMs = 0.0; // the pass on frames the model runs on, GPU, averaged; 0 until Speed is above 1
    double otherFrameMs = 0.0; // and on the others
    bool otherFrameOld = false; // there have been none for a while: every frame has a pass
    bool spread = false;       // Spread passes is at work: each pass on a frame of its own
    double firstPassMs = 0.0;
    double secondPassMs = 0.0; // the last one
    double middlePassMs = 0.0; // 0 unless there are three
    unsigned int firstSmall[2] {}; // the size the first pass works at, when it is a smaller one
    unsigned int guide[2] {};  // the depth the game hands over, and its motion vectors: width and height in use
    unsigned int motion[2] {};
    DlssNrAuto::State state = DlssNrAuto::State::Measuring;
};

AutoStatus GetAutoStatus();

// What DLSS 5 and its settings cost, for the menu and the line on screen (DlssNr_Costs.h).
struct CostStatus
{
    bool valid = false;
    double mean = 0.0;    // ms a frame on the GPU, DLSS 5 alone
    double longest = 0.0; // and on the frames that take longest
    double game = 0.0;    // what the game itself takes, from the GPU's load; negative when unknown
    double heavy = 0.0;   // the same where it took much, in the last minutes (DlssNrChoose::Heavy)
    double budget = 0.0;  // how long a frame may take; 0 when nothing holds the frame rate
    bool even = false;    // the frames really do come evenly, and as many as they should
    bool Over() const { return budget > 0.0 && game >= 0.0 && game + longest > budget * 1.02; }
    // One that takes longer than it has is only felt where the ones after it do not make up for it: whether they do is seen, not reckoned.
    bool TooLong() const { return Over() && !even; }

    std::string change;   // the last setting that was changed, before and after
    bool changeNew = false;
    bool looking = false; // that is being measured

    bool measuring = false;
    bool calibrating = false;
    std::string chosen, verdict; // what Calibrate has put on, until it is undone
    int calibrated = 0;          // how many times it came to its end
    bool good = false;           // the last time with a game that is smooth
    std::string problem;         // why it did not start, or stopped by itself
    unsigned int width = 0, height = 0; // of the picture DLSS 5 is given
    bool undo = false;           // the settings from before it can come back
    bool pictureChosen = false;    // against what was chosen by eye in DLSS 5 Lab, on every frame
    double picture = -1.0;         // how much of the picture differs from DLSS 5 at its best, percent; -1 not known
    double pictureNoise = 0.0;     // give or take so much
    bool pictureReckoned = false;  // worked out by Calibrate, not measured with these very settings
    int step = 0, steps = 0;
    std::string doing;
    std::vector<DlssNrCosts::Row> rows;
    DlssNrCosts::Window yours;
    std::string advice;
    double pictureYours = -1.0, pictureSpread = 0.0; // how much of yours differs from DLSS 5 at its best, percent; -1 not known
    DlssNrCosts::Verdict share; // whether passes that share are worth it
    std::string said; // how the last measure ended
    bool saidNew = false;
};

// Frames a second the game is to draw itself, as it was asked for; 0: it was not.
void SetWanted(double drawn);
CostStatus GetCosts();
// What each setting spares or takes just now.
DlssNrGains::Gains GetGains();
// A full GPU, and fewer frames drawn than frame generation needs for the rate that was asked for: what moves trembles.
bool FrameGenStarved(double& draws, double& wanted);

// Of the screen the game is on, a second; 0 when it is not known.
double ScreenRate();
// Tries the settings one after the other, about a minute, and puts yours back. False: DLSS 5 is not running.
// notes: written with its pictures, when it takes any.
// Calibrate: tries every setting, works out which of them hold that frame rate with something in reserve and change the picture
// the least, puts them on and saves them. fps: frames the game draws, before frame generation. UndoCalibration brings back the
// settings from before it.
bool StartCalibration(int passes, double fps, const std::string& notes = {});
bool Calibrating(); // or DLSS 5 Lab
int AfterLooking(); // it is over: 0 the menu is as it was before, 1 all is well and one plays, 2 the menu opens

// DLSS 5 Lab: the model alone, from the whole size down to half of it, on the same half second of the game. model: whose it is, for the
// results.
struct LabStatus
{
    bool on = false;
    std::string said;           // how it ended, or why it did not begin
    std::vector<DlssNrLab::Step> pictures;
    int shown = -1;             // which of them is on the screen
    bool style = false;                      // StartLabStyle is at it, and the moment is kept
    bool live = false;                       // what was chosen is on, while playing
    bool liveReady = false;                  // nothing of it is being built any more
    DlssNrChoose::Cost cost;                 // of one pass, and the room there is for it
    DlssNrChoose::Room room;
    bool noFit = false;                      // the last time DLSS 5 fitted at no size, or at a single one
    std::vector<DlssNrChoose::Combo> combos; // what of them is there to choose from
    std::vector<DlssNrLab::Run> runs; // the newest first
};

bool StartLab(int passes, int which, int other, const std::string& model); // DlssNrLab::Steps
// Pictures to choose from, of what fits: pace, the highest Speed wanted; fps, the frames the game is to draw itself. only: those, at
// another place.
bool StartLabChoose(int pace, double fps, bool thorough, const std::vector<DlssNrChoose::Combo>& only);
// This one in the game itself, at that Speed; again for another Speed. Your own settings come back with EndLabLive.
bool LabLive(const DlssNrChoose::Combo& c, int pace);
// CostStatus::heavy starts anew: from a place one is asked to go to because it is heavy.
void HeavyAnew();
void EndLabLive();
// The same moment with every look that is wanted, the most urgent first, at the sizes that are given: they are made one after the other
// while others are looked at. Wanted anew at any time; what is not wanted any more makes room. All of it is over with EndLabStyle.
// Whether the skin can be treated apart from the rest (DlssNr_Skin_Dx12.h), as of the last frame.
enum SkinState
{
    SkinState_Off,       // nothing is set for it
    SkinState_On,
    SkinState_Waits,     // for the model to run
    SkinState_Periphery, // not together with it
    SkinState_Unknown,   // another network than the ones that are known
    SkinState_Size,      // not at this one
    SkinState_Not
};
SkinState GetSkinState();

bool StartLabStyle(const DlssNrChoose::Combo& sizes, const std::vector<DlssNrStyle::Look>& wants);
void WantLabStyle(const std::vector<DlssNrStyle::Look>& wants);
void EndLabStyle();
bool LabStyleThere(const DlssNrStyle::Look& look);
void ShowLabStyle(const DlssNrStyle::Look& look); // the game itself where there is no picture of it
double LabStyleDiffers(const DlssNrStyle::Look& a, const DlssNrStyle::Look& b); // DlssNrLab::Differs
void LeaveOutLab(const std::string& folder, bool out);
LabStatus GetLab();
void LabAt(int place); // whose pictures are looked at: 0 of the first place, 1 of the one after it
double LabUnlike(int picture, int other); // on how much of it two of them are of another look, percent; -1 not known
void ZoomLab(int times, float x, float y); // of what is shown, around that place of it
void ShowLab(int picture); // of LabStatus::pictures; -1: the game
void LetGoLab();
void UndoCalibration();
bool StartMeasure(const std::string& notes = {});
void CancelMeasure();
// The game made or let go one of its own DLSS features (super resolution, frame generation): it is loading or has
// changed its settings. Safe start begins again.
void NoteGameFeature(bool made, unsigned int feature);
// The game's depth direction, looked at instead of believed (DlssNr_DepthSense_Dx12.h). ApplyKnownDepth comes before an
// upscaler reads its flags; DepthFix is 0, 1 (put right to reversed) or 2 (to normal); UndoDepthFix leaves this game alone.
void ApplyKnownDepth();
bool DepthSenseWanted();
void DepthSeen(bool reversed, bool told);
int DepthFix();
void UndoDepthFix();
// What DLSS 5 did in the run before this one, up to its last frame (DlssNr_Journal.h).
std::string LastRun();
// Switches Auto off and puts the user's settings back at once.
void StopAuto(::Config* config);
// Puts the user's settings back for a change by hand; Auto goes on from there on the next frame.
void PauseAuto(::Config* config);
// Next speed / Trails-Stability step, for the hotkeys. Returns what to show on screen.
std::string CyclePace(::Config* config);
std::string CycleTrail(::Config* config);

// The last setting that was changed, between what it was and what it is now. Watch: every frame. Flip: the key, returns
// what to show on screen.
void WatchFlip(::Config* config);
// What was just saved by itself goes to the profile in use too (DlssNr_Menu.cpp). Not with any lock of Auto held.
void ProfileKeeps(::Config* config);
// The same, just before: what it was done for is written down, so that the menu sees when that has changed.
void CalibrateDone(::Config* config);
std::string FlipLast(::Config* config);
std::string FlipName(); // empty when nothing was changed

// Passes that share their work (SharePasses).
struct ShareStatus
{
    bool wanted = false;  // asked for, with two passes or three
    bool working = false; // the later passes took it from the first, on the last frame that had them
    bool refused = false; // it cannot be: they run as without it
    std::string text;
};

ShareStatus GetShareStatus();

// Passes cut in two (CutPasses).
struct CutStatus
{
    bool wanted = false;  // asked for, with two passes or three
    bool working = false; // the last answer came of two halves
    bool refused = false; // it cannot be: they run whole
    std::string text;     // what each half takes
};

CutStatus GetCutStatus();

// Clears the session failure latch, so a failure caused by transient thrash does not cost a restart.
void RetryAfterFailure();


// Asks the model whether it will work on Direct3D 11 at all, once, and logs the answer.
//
// The bridge exists because of a claim nobody tested: "the model refuses on DX11, it answers
// FeatureNotSupported". Nothing in this project has ever called the snippet's own D3D11 entry points
// -- it exports ten of them, implemented in ngx_d3d11.cpp and sharing CreateFeatureCommon and
// EvaluateFeatureCommon with the D3D12 path. Nothing is created and nothing changes; it resolves the
// entry points and initialises on the game's own device, which is where a refusal would appear.
void ProbeD3D11(void* d3d11Device);

// What scale this game's buffer is on, measured from the untouched copy of each frame.
//
// A suggestion only. Nothing applies it: the menu shows it and the user takes it or does not, which
// keeps the number visible and adjustable rather than a value that moved on its own. Confidence is
// how settled recent readings are -- 1 means they agree, 0 means the scene is changing under the
// measurement and no single value would serve.
struct CalibrationReading
{
    float suggestion = 0.0f;

    // How much recent readings agree. This is steadiness, not correctness: a frozen frame agrees with
    // itself perfectly, so a loading screen scores full marks for a number that means nothing. Read it
    // together with usable.
    float steadiness = 0.0f;

    unsigned long long samples = 0;

    // Whether the scene is worth measuring at all. False when the frame is already tone mapped -- the
    // divisor does nothing there and the reading would be a meaningless 0.9 -- or when too little of
    // the picture is lit to say where the top of the range is. A dark cave gives a small number very
    // steadily, which is the trap this exists to close.
    bool usable = false;
    const char* why = "";
};

CalibrationReading Calibration();

// Whether the model is loaded and running, for the overlay.
bool IsRunning();

// Why it is not, if it is not. Empty while it is running or has not been tried yet.
const char* FailureReason();

// What the game offers by way of exposure. Observed every frame whether or not the setting is on, so
// the menu can say whether turning it on would do anything here.
struct ExposureStatus
{
    unsigned long long seenFrames = 0;   // evaluates observed; 0 means nothing has run yet
    bool offeredNow = false;             // a texture on the most recent frame
    bool everOffered = false;            // a texture on any frame so far
    float exposure = 0.0f;               // last value read back, 0 if none
    float preExposure = 1.0f;
    bool unreliable = false;             // it swung too far to be an exposure, and is being ignored
    bool autoFollowing = false;          // Automatic is following it (AutoFollowsGameExposure)
};

ExposureStatus GameExposureStatus();

// The white point the exposure meter has settled on, or 0 if it has not taken a reading yet. For the
// overlay, so the number in use is visible rather than inferred.

// What the pass last cost on the GPU, in milliseconds, or nothing if it has not been measured yet.
std::optional<double> LastGpuTime();

// The automatic white point (source 3): the smoothed value in use, and the last raw reading. 0 until
// the first reading has come back.
float AutoWhitePoint();
float AutoWhiteMeasured();

// What the white point meter last settled on, or 0 when it is not running. For the menu.


// Writes a run of consecutive frames, each as the upscaler produced it and again after the model's edit.
// The pair is a control: same frames, same run, one variable.
void RequestCapture(unsigned int frames);
bool CaptureInProgress();

// The temporal edit cache, for the menu. D3D12 only.
struct CacheStatus
{
    bool exists = false;       // created at all (it is, the first time it is switched on)
    bool historyValid = false; // holding an edit to carry
    unsigned long long refreshes = 0;
    unsigned long long cached = 0;
    unsigned int framesSinceRefresh = 0;
    float lastRejected = 0.0f;
    float cumulativeRejected = 0.0f;
    const char* lastRefreshReason = "";
    int regime = 1; // 0 still, 1 moving, 2 fast
    unsigned int dumpWritten = 0;
    bool dumpActive = false;

    // The whole pass's cost averaged over recent frames, cache on or off.
    double averageMs = 0.0;

    // Anti-ghosting, and the cadence it follows.
    unsigned int ghostFlags = 0;  // DlssNrCacheGhostFlag, as running
    unsigned int intervalNow = 1; // frames between model runs right now
    float printRejected = 0.0f;   // the last frame's share rejected by the fingerprint
    float speed = 0.0f;           // camera motion, pixels per frame
    unsigned int budgetFloor = 0; // the shortest interval the GPU budget allows (0: no budget)
    double costRefresh = 0.0;     // the pass on a frame the model runs, ms
    double costCached = 0.0;      // the pass on a cached frame, ms

    // CacheAsync: the model in the background.
    bool asyncOn = false;              // on this frame
    double asyncModelMs = 0.0;         // the model's time on our compute queue, ms (0 until measured)
    unsigned long long asyncLanded = 0; // answers laid down so far
    const char* asyncWhy = "";         // why it is not running, when it is asked for

    // The pulse probe (ShowStats): the regional step of the edit on screen, in stops, by frame since the model
    // ran (index 0 is the frame it ran on), over the last measured stretch.
    static constexpr int kPulsePhases = 16;
    float pulseStep[kPulsePhases] = {};
    unsigned int pulsePhases = 0;

    // GPU time of the cache's own passes (ms, -1 when not measured: only while ShowStats is on).
    static constexpr int kStages = 7;
    double stageMs[kStages] = { -1.0, -1.0, -1.0, -1.0, -1.0, -1.0, -1.0 };
    const char* stageName[kStages] = {};
};

CacheStatus GetCacheStatus();

// FGSync: the frame time to hand frame generation, averaged over the edit cache's cycle when the option is on.
float SyncFrameTime(float ms);

// Writes CacheDumpFrames consecutive frames (frame, model's frame, motion, depth) for
// tools/dlssnr_cache/measure_reprojection.py. The model runs on every one of them.
void RequestCacheDump();

// The menu's test tools: records what is shown after a countdown, into a new folder of dlssnr-recordings beside OptiScaler.
struct RecordingStatus
{
    double wait = 0.0; // seconds until it starts, 0 when none is waiting
    bool forMotion = false; // the countdown is over, it starts when the view moves
    bool running = false;
    std::string said; // how the last one ended
    bool justSaid = false; // and that was a moment ago
};

// Film what I see: the area of the menu, for some seconds, as it is shown and as the game gave it. Starts one, or ends it.
struct FilmStatus
{
    bool waiting = false; // asked for, not begun
    bool filming = false;
    bool saving = false;
    double seconds = 0.0; // so far
    double fps = 60.0;
    std::string said;
    bool justSaid = false;
};

void ToggleFilm(const std::string& notes);
FilmStatus GetFilmStatus();
double FilmLongest(unsigned int width, unsigned int height, double fps); // seconds, for the area as it is set
void FilmNow(::Config* config);                                          // the key (DlssNr_Menu.cpp)

// The white point in use, and what the game's own exposure gives before it is kept above 0.01. 0: the game gives none.
struct WhiteReading
{
    float used = 0.0f;
    float game = 0.0f;
};
WhiteReading GameWhite();

// The key: a reference recording, at once.
void RecordReferenceNow(::Config* config);
// Hunt for defects: references by themselves while one plays. HuntTaken: how many so far, -1 when there is no hunt.
void StartHunt(const std::string& notes);
void StopHunt();
int HuntTaken();
int HuntMost();
// The same for Measure smoothness: starts it, or ends it early.
void MeasureSmoothnessNow(::Config* config);

// reference: 60 frames with the model on every one and as many passes as set, each one kept, at half the size.
void StartRecording(double delay, const std::string& notes, unsigned int frames, bool onMotion, bool reference = false);
RecordingStatus GetRecordingStatus();

// Silent Hill 2 (Safe start on): neither DLSS 5 nor frame generation works in its menu, nor in the first seconds of a level.
// Called before every upscaled frame, whether DLSS 5 is on or off.
void LevelHoldTick();
bool HeldForLevel();

// The A/B benchmark: Neural Rendering off (optional), as OptiScaler ships it, with the user's settings
// and (optional) those settings before the upscaler, on the same scene one after the other. Rendered
// frames only -- frame generation is excluded on purpose. Each phase ends with a capture: a picture and
// a flicker figure. The page goes to dlssnr-benchmark/<date>/rapport.html beside OptiScaler, and
// dlssnr-benchmark.html always opens the latest.
// off, vanilla, yours, yours at the other placement, yours in styles Default / Natural / Cinematic,
// yours with the other pass count (2 if yours run one, else 1)
constexpr int kBenchmarkPhases = 8;

struct BenchmarkResult
{
    bool valid = false;
    double fps = 0.0;
    double low1 = 0.0;    // 1% low
    double frameMs = 0.0;
    double nrMs = 0.0;    // the Neural Rendering pass on the GPU, averaged
    unsigned int frames = 0;

    bool flickerValid = false;
    float flickerMean = 0.0f; // mean frame-to-frame brightness change, percent
    float flickerP95 = 0.0f;
    bool picture = false;
    unsigned int shotWidth = 0;
    unsigned int shotHeight = 0;

    // Frame pacing: how much the frame time changes from one frame to the next (a model run one frame in
    // two shows here, not in the average), mean and 99th percentile, ms.
    double pacingMs = 0.0;
    double pacingP99 = 0.0;

    // Where the pass actually ran during the phase: 0 nowhere, 1 after the upscaler, 2 before it. Pre-SR
    // falls back to after the upscaler when the game calls Ray Reconstruction rather than Super Resolution.
    int placement = 0;
    bool preSrFellBack = false;

    // The edit cache during the phase: the share of frames the model ran (-1 without the cache) and the
    // share of the frame without a believed edit at the end (-1 without the cache).
    float modelShare = -1.0f;
    float rejected = -1.0f;
};

struct BenchmarkStatus
{
    bool active = false;
    int phase = 0;
    int step = 0;
    int steps = 0;
    bool capturing = false;
    float phaseProgress = 0.0f;
    bool warmingUp = false;
    BenchmarkResult results[kBenchmarkPhases];
    std::string report; // the page of the last finished run, empty until there is one
};

void StartBenchmark(bool includeOff, bool includeOtherPlacement, bool captures, bool includeStyles = false,
                    bool includePasses = false);
void CancelBenchmark();
BenchmarkStatus GetBenchmarkStatus();
const char* BenchmarkPhaseName(int phase);

void Shutdown();
} // namespace DlssNr
