#include "pch.h"
#include <menu/Language.h>
#include "DlssNrFeature_Vk.h"
#include "DlssNr_ModelFile.h"
#include "DlssNr_SmoothHook.h"
#include "DlssNr_Upright.h"
#include "DlssNr_Fits.h"
#include "DlssNr_TooHeavy.h"
#include "DlssNr_Profiles.h"
#include <State.h>
#include <dlssnr/DlssNr_GpuTrace.h>

#include "DlssNr.h"
#include "DlssNr_ExposureScan.h"


#include <Config.h>
#include <menu/menu_common.h>
#include <menu/Panel.h>
#include <menu/PadMenu.h>
#include <upscalers/UpscalerInstances.h>
#include <misc/Vrr.h>
#include <menu/input/input_system.h>
#include <hooks/Streamline_Hooks.h>
#include <hudfix/Stages_Vk.h>
#include <framegen/synced/FGMeter.h>
#include <framegen/FGBench.h>

#include <imgui/imgui.h>
#include <imgui/imgui_internal.h>
#include <imgui/ImGuiNotify.hpp>

#include <shellapi.h>

#include <string>
#include <unordered_map>
#include <algorithm>
#include <cmath>
#include <shaders/dlssnr/DlssNr_Periphery_Dx12.h>
#include <shaders/dlssnr/DlssNr_Effects.h>
#include <cstdio>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <optional>
#include <mutex>
#include <BuildInfo.h>

namespace DlssNr
{
static void MaxPaceCombo(Config* config);


// The "(?)" marker every control carries, matching the rest of the menu.
static void HelpMarker(const char* tip)
{
    ImGui::SameLine();
    PadMenu::Mark(tip);

    if (ImGui::IsItemHovered())
    {
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 40.0f);
        ImGui::TextUnformatted(tip);
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}

// A slider that only writes its value when the handle is released.
//
// Some controls -- intensity, the structure and tone strengths -- are read by the model once, when
// the feature is built, so changing one rebuilds the whole feature. Writing on every pixel of a drag
// meant a rebuild per frame, felt as the picture hitching while you scrub. The slider still tracks
// live under the cursor; only the commit that triggers the rebuild waits for release. Cheap controls
// that are just shader constants (detail, colour, paper white) do not use this -- they can afford to
// apply live.
static bool DeferredSlider(const char* label, CustomOptional<float>* opt, float mn, float mx,
                           float def, const char* fmt = "%.2f")
{
    static std::unordered_map<std::string, float> pending;

    auto it = pending.find(label);
    float value = it != pending.end() ? it->second : opt->value_or_default();
    bool changed = false;

    if (ImGui::SliderFloat(label, &value, mn, mx, fmt))
        pending[label] = value;

    if (ImGui::IsItemDeactivatedAfterEdit())
    {
        auto committed = pending.find(label);

        if (committed != pending.end())
        {
            *opt = std::clamp(committed->second, mn, mx);
            pending.erase(committed);
            changed = true;
        }
    }

    ImGui::SameLine();

    const std::string resetId = std::string("Reset##") + label;
    // Only where there is something to put back.
    if (std::fabs(value - def) > 0.005f && ImGui::SmallButton(resetId.c_str()))
    {
        *opt = def;
        pending.erase(std::string(label));   // drop any in-flight drag so the reset actually sticks
        changed = true;
    }

    return changed;
}

// A folded group, closed until opened: the essentials sit above, everything here is optional.
static bool BeginGroup(const char* label)
{
    ImGui::Spacing();
    return ImGui::TreeNodeEx(label, ImGuiTreeNodeFlags_Framed | ImGuiTreeNodeFlags_SpanAvailWidth);
}

// Shown in a group whose settings belong to the edit cache while it is off.
static bool CacheNeeded(Config* config)
{
    if (config->DlssNrCacheEnabled.value_or_default())
        return false;

    ImGui::TextDisabled("These belong to the edit cache -- turn it on under Quick setup (any preset does).");
    return true;
}

// On or off, and what it is doing: the first thing anyone looks for.
// "3 passes", in the language of the menu.
static std::string PassesText(int passes)
{
    char text[64];
    snprintf(text, sizeof(text), Lang::T(passes == 1 ? "%d pass" : "%d passes"), passes);
    return text;
}

static int TutorStep();
static double DrawnWanted(Config* config);

// The next thing to press glows gently, as the next tab of the tutorial does: one at a time, the one that matters most. Right after it is
// drawn, and in every frame that it is wanted.
enum class Next { LastStep, UseStyle, ForScreen, Backend, Enable, Calibrate, Faces, Save };

static void CallsFor(Next what)
{
    // Scrolled away it would call for nothing, and keep the others from it.
    if (!ImGui::IsItemVisible())
        return;

    static int frame = -1;
    static Next best = Next::Save, last = Next::Save;
    static bool any = false;

    if (const int now = ImGui::GetFrameCount(); now != frame)
    {
        any = frame == now - 1;
        last = best, best = Next::Save, frame = now;
    }

    best = std::min(best, what);

    if (!Config::Instance()->MenuBlink.value_or_default() || (any && what > last) || what > best)
        return;

    const float glow = 0.5f - 0.5f * std::cos((float) ImGui::GetTime() * 3.2f);
    const ImVec2 low = ImGui::GetItemRectMin(), high = ImGui::GetItemRectMax();
    auto* const list = ImGui::GetWindowDrawList();
    const float round = ImGui::GetStyle().FrameRounding;
    list->AddRectFilled(low, high, ImGui::GetColorU32(ImVec4(0.45f, 0.95f, 0.5f, 0.05f + 0.20f * glow)), round);
    list->AddRect(ImVec2(low.x - 1.0f, low.y - 1.0f), ImVec2(high.x + 1.0f, high.y + 1.0f), ImGui::GetColorU32(ImVec4(0.45f, 0.95f, 0.5f, 0.25f + 0.65f * glow)), round,
                  0, 2.0f);
}

void CallsForScreen() { CallsFor(Next::ForScreen); }

static void SectionStatus(Config* config)
{
    bool enabled = config->DlssNrEnabled.value_or_default();
    if (ImGui::Checkbox("Enable Neural Rendering", &enabled))
        config->DlssNrEnabled = enabled;

    // For who is new here. Who knows it and turned it off is left alone.
    if (!enabled && TutorStep() == 0)
        CallsFor(Next::Enable);

    HelpMarker("DLSS 5 is NVIDIA's artificial intelligence that redraws every picture of the game: more realistic light, skin and materials.\n\n"
               "Two files with nearly the same name have to be next to OptiScaler:\n"
               "  nvngx_dlssnr.dll       NVIDIA's own (~165 MB): you have to get it yourself\n"
               "  nvngx.dll_dlssnr.dll   the link between the two (~13 KB): it comes with OptiScaler\n"
               "NVIDIA does not support this use officially.");

    // The toggle can be bound to a key, and nobody would think to look for it under Keybinds
    // unless told. Dimmed, because it is a note rather than a setting.
    ImGui::TextDisabled("Can be toggled with a key -- bind it under Keybinds, \"Neural Rendering\".");

    // Either backend. The two keep separate state, and on a native Vulkan game the D3D12 side
    // is never touched -- so asking only that one reports "waiting for the upscaler" over a pass
    // that is demonstrably running.
    const bool vulkan = DlssNr::IsRunningVk();

    // Turning the pass off does not release the model, so the feature handle stays alive and
    // IsRunning keeps answering yes. Reporting a cost from that was wrong in the way that matters
    // most: the toggle is how anyone A/Bs this, so the one moment the number is read is the one
    // moment it describes the frame before last.
    if (!enabled)
    {
        ImGui::TextDisabled("Off. The model stays loaded, so turning this back on is immediate.");
    }
    else if (DlssNr::LeavesAlone())
    {
        // PictureNote says it, below.
    }
    else if (!DlssNr::IsRunning() && !vulkan)
    {
        const char* reason = DlssNr::FailureReason();

        if (reason[0] == 0)
            reason = DlssNr::FailureReasonVk();

        if (reason[0] != 0)
        {
            if (DlssNr::TriesAgain())
                ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "Off for a moment: %s. It will be tried again.", Lang::T(reason));
            else
                ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.35f, 1.0f), "Off for this session: %s.", Lang::T(reason));

            ImGui::SameLine();

            if (ImGui::SmallButton("Retry"))
            {
                DlssNr::RetryAfterFailure();
                DlssNr::RetryAfterFailureVk();
            }
        }
        else if (enabled)
            ImGui::TextWrapped("%s", Lang::T("Waiting for the game itself: in a menu or while it loads, that is normal. If it stays so while you play, turn on DLSS, FSR or XeSS in the game's options."));
    }
    else
    {
        // The cost belongs here rather than only in the upscaler's breakdown: that tooltip needs
        // OptiScaler's own upscaler to have run, and with native DLSS passing through there is
        // nothing in it to hang this off.
        // Either backend's timer. They measure the same thing by different means, and only one
        // of them is running.
        const auto ms = vulkan ? DlssNr::LastGpuTimeVk() : DlssNr::LastGpuTime();

        // With "Apply the model" off the pass STILL RUNS (so Hold-frame A/B can toggle its edit on
        // a frozen frame) -- it only outputs the clean frame. So the cost is real, and saying so
        // stops the reading looking like a bug. Enable Neural Rendering off is what zeroes it.
        const char* runSuffix =
            !config->DlssNrApplyModel.value_or_default() ? "  (model running, edit hidden)" : "";

        if (ms.has_value())
            ImGui::TextColored(ImVec4(0.4f, 0.9f, 0.5f, 1.0f), "Running%s - %.2f ms per frame%s",
                               vulkan ? Lang::T(" natively on Vulkan") : "", ms.value(), runSuffix);
        else if (vulkan)
            // Measured but not yet read: the first few frames are still in the query ring.
            ImGui::TextColored(ImVec4(0.4f, 0.9f, 0.5f, 1.0f), "Running natively on Vulkan - %llu frames%s",
                               DlssNr::FramesVk(), runSuffix);
        else
            ImGui::TextColored(ImVec4(0.4f, 0.9f, 0.5f, 1.0f), "Running.%s", runSuffix);

        ImGui::SameLine();
        PadMenu::Mark("cost");
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("The whole pass: the staging copies and the resolve as well as the"
                              "\nmodel. Timing only the model would flatter the number."
                              "\n\nCompare it against the frame time at the bottom of this window to"
                              "\nsee what it is costing you.");

        // What it runs at just now, which may be less than what is set.
        if (const auto now = DlssNr::GetAutoStatus(); !vulkan && now.passes > 0)
        {
            std::string text = std::format("{} x{:.0f}  |  {}", Lang::T("Speed"), std::max(now.frames.valid ? std::round(now.frames.pace) : (double) now.pace, 1.0), PassesText(now.passes));
            ImGui::TextUnformatted(text.c_str());

            if (now.works > 0)
            {
                ImGui::SameLine();
                ImGui::Text(" |  size %d%%", now.works);
            }
        }
    }
}

static const char* g_tabWanted = nullptr;
const char* TabWanted() { return std::exchange(g_tabWanted, nullptr); }

static int TutorStep();

// The way through it, for who opens this for the first time. Green: done.
static void SectionSteps()
{
    const int step = TutorStep();
    auto done = [&](bool is, auto&& draw)
    {
        if (is)
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.45f, 0.95f, 0.5f, 1.0f));

        draw();

        if (is)
            ImGui::PopStyleColor();
    };
    ImGui::Spacing();
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("First time in this game? Do these three steps, in order:");

    done(step >= 1, [] { if (ImGui::Button("1. Help me choose")) g_tabWanted = "DLSS 5 Lab"; });

    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    done(step >= 1, [] { ImGui::TextUnformatted("2. Calibrate"); });
    ImGui::SameLine();

    done(step >= 2, [] { if (ImGui::Button("3. Choose the style")) g_tabWanted = "DLSS 5 Style"; });

    HelpMarker("1. You are shown pictures of your own game, and you say which ones you like better. That sets how strong DLSS 5 is.\n"
               "2. Your graphics card is tested, so that the game stays smooth with that choice.\n"
               "3. The look, to your taste: colours, contrast, skin.\n\n"
               "What is green has been done. Each step can be done alone, and again whenever you like.");
}

// ---- Speed and Trails/Stability -----------------------------------------------------------------

static const float kPaces[] = { 1.0f, 2.0f, 3.0f, 4.0f, 6.0f, 8.0f };
static constexpr int kPaceCount = (int) std::size(kPaces);
static const char* kPaceNames[] = { "x1", "x2", "x3", "x4", "x6", "x8" };

// Index into kPaces, or -1 when the settings are not one of them.
static int PaceIndex(Config* config)
{
    if (!config->DlssNrCacheEnabled.value_or_default())
        return 0;

    const float pace = config->DlssNrPace.value_or_default();

    for (int i = 1; i < kPaceCount; ++i)
        if (fabsf(pace - kPaces[i]) < 0.01f)
            return i;

    return -1;
}

static void ApplyPace(Config* config, int index)
{
    index = std::clamp(index, 0, kPaceCount - 1);
    config->DlssNrPace = kPaces[index];
    config->DlssNrCacheEnabled = index > 0;

    if (index > 0)
    {
        config->DlssNrCacheInterval = (uint32_t) ceilf(kPaces[index]);
        config->DlssNrCacheAdaptive = false;
        config->DlssNrCacheBudgetMs = 0.0f;
        config->DlssNrCacheAsync = false;
    }

    DlssNr::RequestSettleReset();
}

struct TrailStep
{
    float detail, colour, print, temporal, light, halfLife, antiFlicker;
    bool smooth, aging, guided, antiPop;
    uint32_t history;
};

// 1 = fewest trails, 5 = steadiest. 3 is the fork's own defaults.
static const TrailStep kTrailSteps[5] = {
    { 0.75f, 0.25f, 0.10f, 0.0f, 0.0f, 3.0f, 0.0f, false, true, true, false, 2u },
    { 0.85f, 0.35f, 0.17f, 0.25f, 0.5f, 6.0f, 0.3f, false, true, true, true, 1u },
    { 1.0f, 0.5f, 0.25f, 0.5f, 0.95f, 8.0f, 0.5f, true, false, false, true, 1u },
    { 1.0f, 0.8f, 0.4f, 0.65f, 0.95f, 8.0f, 0.4f, true, false, false, true, 1u },
    { 1.0f, 1.2f, 0.6f, 0.8f, 0.95f, 8.0f, 0.3f, true, false, false, true, 1u },
};

static void ApplyTrailStep(Config* config, int step)
{
    const auto& s = kTrailSteps[std::clamp(step, 1, 5) - 1];
    config->DlssNrCacheHighDecay = s.detail;
    config->DlssNrCacheColourTolerance = s.colour;
    config->DlssNrCacheFingerprint = true;
    config->DlssNrCacheContext = true;
    config->DlssNrCacheFingerprintTolerance = s.print;
    config->DlssNrCacheSurfaceFill = true;
    config->DlssNrCacheTemporal = s.temporal;
    config->DlssNrCacheLowTemporal = s.light;
    config->DlssNrCacheStabilize = s.antiFlicker;
    config->DlssNrCacheCrossfade = s.smooth;
    config->DlssNrCacheSoftRefresh = s.smooth;
    config->DlssNrCacheAging = s.aging;
    config->DlssNrCacheAgeHalfLife = s.halfLife;
    config->DlssNrCacheAgeNeutral = false;
    config->DlssNrCacheGuided = s.guided;
    config->DlssNrCacheGuidedStrength = 1.0f;
    config->DlssNrCacheAntiPop = s.antiPop;
    config->DlssNrCacheModelHistory = s.history;
    DlssNr::RequestSettleReset();
}

// 1..5, or 0 for custom settings.
static int TrailStepNow(Config* config)
{
    auto same = [](float a, float b) { return fabsf(a - b) < 0.005f; };

    for (int i = 0; i < 5; ++i)
    {
        const auto& s = kTrailSteps[i];

        if (same(config->DlssNrCacheHighDecay.value_or_default(), s.detail) &&
            same(config->DlssNrCacheColourTolerance.value_or_default(), s.colour) &&
            same(config->DlssNrCacheFingerprintTolerance.value_or_default(), s.print) &&
            same(config->DlssNrCacheTemporal.value_or_default(), s.temporal) &&
            same(config->DlssNrCacheLowTemporal.value_or_default(), s.light) &&
            same(config->DlssNrCacheStabilize.value_or_default(), s.antiFlicker) &&
            config->DlssNrCacheCrossfade.value_or_default() == s.smooth &&
            config->DlssNrCacheSoftRefresh.value_or_default() == s.smooth &&
            config->DlssNrCacheAging.value_or_default() == s.aging &&
            (!s.aging || same(config->DlssNrCacheAgeHalfLife.value_or_default(), s.halfLife)) &&
            config->DlssNrCacheGuided.value_or_default() == s.guided &&
            config->DlssNrCacheAntiPop.value_or_default() == s.antiPop &&
            config->DlssNrCacheModelHistory.value_or_default() == s.history)
            return i + 1;
    }

    return 0;
}

// ---- What it costs -------------------------------------------------------------------------------------------------------

static const ImVec4 kSaves(0.45f, 0.9f, 0.5f, 1.0f), kCosts(1.0f, 0.68f, 0.5f, 1.0f), kPlain(0.7f, 0.7f, 0.7f, 1.0f);

// Read once a frame of the menu: it is asked for beside every setting.
static const CostStatus& Costs()
{
    static CostStatus costs;
    static int at = -1;

    if (const int frame = ImGui::GetFrameCount(); frame != at)
    {
        costs = DlssNr::GetCosts();
        at = frame;
        // The effects are timed as long as somebody looks.
        DlssNrEffects::gpuClock.wanted = true;
    }

    return costs;
}

// Beside a setting: what its effect takes right now.
static void CostTag(double ms)
{
    if (!Costs().valid || ms < 0.05)
        return;

    ImGui::SameLine();
    ImGui::TextColored(kCosts, "+%.1f ms", ms);
}

static const DlssNrGains::Gains& Gains()
{
    static DlssNrGains::Gains gains;
    static int at = -1;

    if (const int frame = ImGui::GetFrameCount(); frame != at)
    {
        // It is read, and not watched: twice a second is enough, and it does not dance.
        static double since = -1.0;

        if (const double now = ImGui::GetTime(); since < 0.0 || now > since + 0.5 || now < since)
        {
            const auto read = DlssNr::GetGains();
            since = now;

            if (!read.valid || !gains.valid)
                gains = read;
            else
                for (double DlssNrGains::Gains::* m : { &DlssNrGains::Gains::speed, &DlssNrGains::Gains::size, &DlssNrGains::Gains::passes, &DlssNrGains::Gains::first, &DlssNrGains::Gains::firstCould,
                                                        &DlssNrGains::Gains::lighter, &DlssNrGains::Gains::lighterCould, &DlssNrGains::Gains::periphery })
                    gains.*m = (gains.*m > 0.0) == (read.*m > 0.0) && read.*m != 0.0 ? gains.*m * 0.6 + read.*m * 0.4 : read.*m;
        }

        at = frame;
        DlssNrEffects::gpuClock.wanted = true;
    }

    return gains;
}

// Beside a setting: what it spares (above 0, green) or takes (below, orange), as worked out. on: it is at work; else what it would spare, in grey.
static void GainTag(double ms, bool on = true)
{
    if (!Gains().valid || std::fabs(ms) < 0.05)
        return;

    ImGui::SameLine();

    if (!on)
        ImGui::TextColored(kPlain, "would save about %.1f ms", ms);
    else if (ms > 0.0)
        ImGui::TextColored(kSaves, "saves about %.1f ms", ms);
    else
        ImGui::TextColored(kCosts, "takes about %.1f ms", -ms);
}

// Beside a setting: what the last measure found, with it against without it. True: it did find something.
static bool MeasuredTag(DlssNrCosts::What what, int now = -1)
{
    for (const auto& r : Costs().rows)
    {
        // Measured at another strength: it says nothing of this one.
        if (r.what != what || (now > 0 && now != r.with_))
            continue;

        // One of the others: said once it is the one chosen.
        if (what == DlssNrCosts::What::Periphery && now <= 0)
            return false;

        const double d = r.with - r.without;
        ImGui::SameLine();

        if (std::fabs(d) < 0.1)
            ImGui::TextColored(kPlain, "no difference");
        else if ((r.on || what == DlssNrCosts::What::Periphery) && now != 0)
            ImGui::TextColored(d < 0.0 ? kSaves : kCosts, d < 0.0 ? "saves %.1f ms" : "+%.1f ms", std::fabs(d));
        else
            ImGui::TextColored(kPlain, r.what != DlssNrCosts::What::Share ? (d < 0.0 ? "would save %.1f ms" : "would cost %.1f ms")
                                       : d < 0.0                          ? "Shared, it would save %.1f ms"
                                                                          : "Shared, it would cost %.1f ms",
                               std::fabs(d));

        return true;
    }

    return false;
}

// Whether the longest frames fit in the time the frame rate leaves them.
static void FrameGauge()
{
    const auto& c = Costs();

    if (!c.valid || c.game < 0.0)
        return;

    const double longest = c.game + c.longest;
    char text[128];

    if (c.budget <= 0.0)
    {
        ImGui::TextDisabled("Longest frame: about %.0f ms (game %.0f + DLSS 5 %.0f). No limit holds the frame rate.", longest, c.game, c.longest);
        return;
    }

    snprintf(text, sizeof(text), Lang::T("%.0f of %.1f ms"), longest, c.budget);
    ImGui::PushStyleColor(ImGuiCol_PlotHistogram, c.TooLong() ? ImVec4(0.8f, 0.4f, 0.2f, 1.0f) : ImVec4(0.25f, 0.6f, 0.35f, 1.0f));
    ImGui::ProgressBar((float) std::min(longest / c.budget, 1.0), ImVec2(ImGui::GetFontSize() * 13.0f, 0.0f), text);
    ImGui::PopStyleColor();
    ImGui::SameLine();
    ImGui::TextColored(c.TooLong() ? kCosts : kSaves, c.TooLong() ? "Longest frame: too long" : c.Over() ? "Longest frame: made up for by the others" : "Longest frame: fits");
    HelpMarker("What the GPU has to do on the heaviest frames, the game's part (from the GPU's load, so roughly) and DLSS 5's, against"
               "\nthe time each frame has at your frame rate. A frame that takes longer only matters when the light ones after it do not"
               "\nmake up for it: whether they do is measured. When they do not, frames come late even though the average is fine, and"
               "\nthe picture is less smooth. A higher Speed does not shorten them, it only makes them rarer: Periphery,"
               "\nthe first pass at two thirds or one pass less do.");
}

static void ChangeLine()
{
    const auto& c = Costs();

    if (c.measuring)
        return;

    if (c.looking)
        ImGui::TextDisabled("Measuring what that changed...");
    else if (!c.change.empty())
        ImGui::TextColored(c.changeNew ? kSaves : kPlain, "%s", c.change.c_str());
}

// The last setting that was changed, there and back.
static void FlipLine(Config* config)
{
    const std::string name = DlssNr::FlipName();

    if (name.empty())
        return;

    ImGui::TextDisabled("Last changed: %s", name.c_str());
    ImGui::SameLine();

    if (ImGui::SmallButton("Before / after"))
        DlssNr::FlipLast(config);

    HelpMarker("Goes back and forth between the last setting you changed and what it was before. The key at the bottom of this"
               "\npage does the same without the menu, so that you can look at the same place in the game with one and the other.");
}

// Why what stands above is grey: in words of its own, without a "(?)" to be opened. nullptr: it is not.
static void WhyGrey(const char* why)
{
    if (why == nullptr)
        return;

    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.75f, 0.3f, 1.0f));
    ImGui::TextWrapped("%s", Lang::T(why));
    ImGui::PopStyleColor();
}

// The same for all that needs DLSS 5 at work.
static const char* WhyIdle(const CostStatus& c)
{
    return c.measuring ? "Wait for the test to end." : !Config::Instance()->DlssNrEnabled.value_or_default() ? "DLSS 5 is off: turn it on first." :
           !c.valid ? "DLSS 5 is not at work yet: go into the game, play for a few seconds, then come back here." : nullptr;
}

// What Calibrate goes by, as it is asked for now. Speed is not in it: that is what it looks for.
static std::string CalibrateAsked(const Config& c, unsigned int width, unsigned int height)
{
    // The passes in use, not those Calibrate is to take: the menu brings these two together a frame later, and that is no wish.
    const int passes = std::clamp((int) c.DlssNrPasses.value_or_default(), 1, 3);
    return std::format("{} {} {} {} {} {} {} {} {}x{}", passes, c.DlssNrCalibrateScale.value_or_default(), passes > 1 ? c.DlssNrCalibrateFirst.value_or_default() : 100,
                       c.DlssNrCalibrateScreenFps.value_or_default(), c.DlssNrCalibrateFrameGen.value_or_default(), (int) lroundf(c.DlssNrAutoMaxLoad.value_or_default()),
                       c.DlssNrMaxPace.value_or_default(), c.DlssNrLighter.value_or_default() ? 1 : 0, width, height);
}

// At its end: this is what it was done for.
void CalibrateDone(::Config* config)
{
    const auto c = GetCosts();
    config->DlssNrCalibratedFor = CalibrateAsked(*config, c.width, c.height);
}

// Something it goes by is not as it was then. Where it was never written down, since the game was started.
static bool CalibrateAgain(const Config& c, const CostStatus& costs)
{
    static std::string begun;
    const auto now = CalibrateAsked(c, costs.width, costs.height);
    std::string was = c.DlssNrCalibratedFor.value_or_default();

    if (was.empty())
    {
        // The picture is there a little later than the menu.
        if (begun.empty() && costs.width > 0)
            begun = now;

        was = begun;
    }

    const auto wishes = [](const std::string& s) { return s.substr(0, s.rfind(' ')); };
    return !was.empty() && (wishes(was) != wishes(now) || (costs.width > 0 && !was.ends_with(" 0x0") && was != now));
}

static const char* const kNotVulkan = "Not in Vulkan games.";
static const char* const kNotBefore = "Not while DLSS 5 works before the upscaler (pre-SR).";

static void MeasureButton()
{
    const auto& c = Costs();

    if (c.measuring)
    {
        char text[192];
        snprintf(text, sizeof(text), Lang::T("%d of %d: %s"), c.step, c.steps, Lang::T(c.doing.c_str()));
        ImGui::ProgressBar((float) c.step / (float) std::max(c.steps, 1), ImVec2(ImGui::GetFontSize() * 20.0f, 0.0f), text);
        ImGui::SameLine();

        if (ImGui::SmallButton("Stop##measure"))
            DlssNr::CancelMeasure();

        return;
    }

    ImGui::BeginDisabled(!c.valid);

    if (ImGui::Button("Measure my settings"))
        DlssNr::StartMeasure(DlssNr::ReportNow());

    ImGui::EndDisabled();
    ImGui::SameLine();
    Config* config = Config::Instance();
    bool pictures = config->DlssNrMeasurePictures.value_or_default();

    if (ImGui::Checkbox("and take pictures", &pictures))
        config->DlssNrMeasurePictures = pictures;

    const char* const why = WhyIdle(c);

    HelpMarker("Stand still where the game is heavy. For about two minutes the settings are tried one after the other, each against"
               "\nyours: every mode of Periphery, a smaller first pass, a model at 95 and 90%, sharing between passes, one pass less, Clean outlines and every Speed. The picture changes"
               "\nand may stop for a moment meanwhile. Then everything is as it was, and nothing is saved."
               "\nThe menu may be closed. The results also go to dlssnr-recordings, costs.txt."
               "\nAnd take pictures: a few frames of each setting are kept as well, and of DLSS 5 at its best (every pass on every frame, nothing"
               "\nsaved), in dlssnr-recordings, measure-01.nrclip: what a setting does to the picture can then be compared. Several hundred MB."
               "\nWith a frame limit the GPU slows itself down when it has less to do: the real gain can be a little larger.");
    WhyGrey(why);

    if (c.saidNew)
        ImGui::TextDisabled("%s", c.said.c_str());
}

static void SectionCosts()
{
    if (!ImGui::TreeNodeEx("What it costs", ImGuiTreeNodeFlags_DefaultOpen))
        return;

    const auto& c = Costs();

    if (!c.valid)
        ImGui::TextDisabled("Nothing measured yet.");
    else
        ImGui::Text("DLSS 5: %.1f ms a frame on average, %.1f on the longest", c.mean, c.longest);

    FrameGauge();
    ChangeLine();
    FlipLine(Config::Instance());
    MeasureButton();

    const bool pictures = c.pictureYours >= 0.0;

    if (!c.rows.empty() && ImGui::BeginTable("##costs", pictures ? 6 : 5, ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingFixedFit))
    {
        ImGui::TableSetupColumn("ms a frame");
        ImGui::TableSetupColumn("without");
        ImGui::TableSetupColumn("with");
        ImGui::TableSetupColumn("difference");
        ImGui::TableSetupColumn("longest frame");

        if (pictures)
            ImGui::TableSetupColumn("picture");

        ImGui::TableHeadersRow();

        for (const auto& r : c.rows)
        {
            const bool speed = r.what == DlssNrCosts::What::Speed;
            const double d = r.with - r.without, l = r.longWith - r.longWithout;
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::Text(speed || r.on ? "%s" : "%s (off)", Lang::T(r.name.c_str()));
            ImGui::TableNextColumn();
            ImGui::Text(speed ? "yours %.1f" : "%.1f", r.without);
            ImGui::TableNextColumn();
            ImGui::Text("%.1f", r.with);
            ImGui::TableNextColumn();
            ImGui::TextColored(std::fabs(d) < 0.1 ? kPlain : d < 0.0 ? kSaves : kCosts, "%+.1f", d);
            ImGui::TableNextColumn();
            ImGui::TextColored(std::fabs(l) < 0.2 ? kPlain : l < 0.0 ? kSaves : kCosts, "%+.1f", l);

            if (std::fabs(r.memory) >= 0.05)
            {
                ImGui::SameLine();
                ImGui::TextDisabled("%+.1f GB", r.memory);
            }

            if (pictures && r.pictureWith >= 0.0)
            {
                // Less than yours differs from itself says nothing.
                const double p = r.pictureWith - r.pictureWithout;
                ImGui::TableNextColumn();
                ImGui::TextColored(std::fabs(p) <= std::max(c.pictureSpread, 2.0) ? kPlain : p < 0.0 ? kSaves : kCosts, "%.0f%% -> %.0f%%",
                                   r.pictureWithout, r.pictureWith);
            }
        }

        ImGui::EndTable();
    }

    if (pictures)
    {
        ImGui::TextDisabled("Picture: yours differs from DLSS 5 at its best on %.0f%% of it.", c.pictureYours);
        HelpMarker("How much of the picture is at least a tenth lighter or darker than with every pass on every frame and nothing saved."
                   "\nWithout -> with the setting. Different is not always worse: it is mostly another mood, not lost detail."
                   "\nGrey: no more than two pictures of your own settings differ from each other."
                   "\nNot said of Speed: its trails only show while something moves.");
    }

    if (!c.advice.empty())
        ImGui::TextWrapped("%s", c.advice.c_str());

    if (!c.share.text.empty())
        ImGui::TextWrapped("Shared passes: %s", c.share.text.c_str());

    if (ImGui::TreeNode("The corrections, now"))
    {
        using namespace DlssNrEffects;
        static constexpr struct { const char* name; Cost what; } kLines[] = {
            { "Clean outlines", Cost_Outline }, { "Smoothing (Trails <> Stability)", Cost_Smooth },
            { "New scenery filled", Cost_Fill }, { "People who turn", Cost_Turn },
            { "Passes on frames of their own", Cost_Spread }, { "First pass followed", Cost_Listen },
            { "Moving lights and shadows", Cost_Light }, { "The answer carried", Cost_Carry }, { "The answer laid on", Cost_Apply } };
        double all = 0.0;

        for (const auto& l : kLines)
        {
            const double ms = gpuClock.ms[l.what].load();
            all += ms;
            ImGui::Text("%5.2f ms  %s", ms, l.name);
        }

        ImGui::Text("%5.2f ms  together, on average a frame", all);
        ImGui::TreePop();
    }

    ImGui::TreePop();
}

std::string CyclePace(Config* config)
{
    const int next = (PaceIndex(config) + 1) % kPaceCount;
    const bool wasAuto = config->DlssNrAuto.value_or_default();

    // Speed by hand: your other settings come back first.
    if (wasAuto)
        DlssNr::StopAuto(config);

    ApplyPace(config, next);
    return std::string(wasAuto ? "By hand now. " : "") + "Speed " + kPaceNames[next];
}

std::string CycleTrail(Config* config)
{
    const int next = TrailStepNow(config) % 5 + 1;
    ApplyTrailStep(config, next);
    return "Step " + std::to_string(next) + " of 5" + (PaceIndex(config) == 0 ? " (no effect at speed 1)" : "");
}

// "smooth", or the long and the short frames when they differ enough to be felt.
static std::string EvennessText(const DlssNrAuto::FrameMeter::Reading& frames, double load)
{
    // Even frames, but as many as the GPU can make and no more: under the frame rate wanted, and it is felt.
    if (frames.uneven == 0)
        return Lang::T(load >= 98.0 ? "GPU full" : "smooth");

    char text[96];
    snprintf(text, sizeof(text), "%s (%.0f / %.0f ms)", Lang::T(frames.uneven == 1 ? "slightly uneven" : "choppy"),
             frames.slowMs, frames.fastMs);
    return text;
}

// What most people never need to move.
static void SectionAdvanced(Config* config)
{
    // Always on, and only the file can switch them off, to find out where a defect comes from.
    CustomOptional<bool>* const always[] = { &config->DlssNrSpreadPasses, &config->DlssNrFollowFirstPass,
                                             &config->DlssNrCleanTurns, &config->DlssNrFillNewScenery };
    const bool allOn = std::all_of(std::begin(always), std::end(always), [](auto* o) { return o->value_or_default(); });

    if (!allOn)
    {
        ImGui::TextDisabled("Some corrections are off in OptiScaler.ini.");
        ImGui::SameLine();

        if (ImGui::SmallButton("Turn them on"))
            for (auto* o : always)
                *o = true;
    }

    if (!ImGui::TreeNode("Advanced##simple"))
        return;

    int step = TrailStepNow(config);
    char label[48];
    snprintf(label, sizeof(label), step == 0 ? "Custom" : "%d / 5", step);
    int value = step == 0 ? 3 : step;
    // With Auto on, Speed comes and goes: the step stays adjustable.
    const bool idle = !config->DlssNrAuto.value_or_default() && PaceIndex(config) == 0;

    ImGui::BeginDisabled(idle);

    if (ImGui::SliderInt("Trails <> Stability", &value, 1, 5, label, ImGuiSliderFlags_NoInput))
        ApplyTrailStep(config, value);

    HelpMarker("Left: fewer trails, more flicker. Right: steadier, more trails. 3 suits most games."
               "\nNothing to do at x1.");
    ImGui::EndDisabled();
    CostTag(DlssNrEffects::gpuClock.ms[DlssNrEffects::Cost_Smooth].load());
    WhyGrey(idle ? "Nothing to set here while Speed is x1." : nullptr);

    int detect = (int) lroundf(config->DlssNrOutlineDetection.value_or_default() * 100.0f);

    if (ImGui::SliderInt("Outline detection", &detect, 0, 100, detect == 0 ? "Basic" : "%d%%"))
        config->DlssNrOutlineDetection = detect / 100.0f;

    HelpMarker("What Clean outlines, and the corrections on people who turn, take for a person. Tick Show affected areas and"
               "\nset it so that the pink goes around people down to their legs, and their feet when they walk, without spreading"
               "\nover the ground. Basic: only what stands far in front of the scenery. Too high: stones and grass as well.");

    bool show = config->DlssNrCleanOutlinesShow.value_or_default();

    if (ImGui::Checkbox("Show affected areas", &show))
        config->DlssNrCleanOutlinesShow = show;

    // Vulkan games on the bridge only.
    if (const auto upright = DlssNr::uprightStatus.load(); upright != DlssNr::UprightStatus::None)
    {
        bool on = DlssNr::UprightAsked();

        if (ImGui::Checkbox("Turn the picture the right way up", &on))
            config->DlssNrUpright = on;

        HelpMarker("Some Vulkan games draw upside down and turn the picture over at the very end, so DLSS 5 sees people"
                   "\nstanding on their heads. On in Detroit: Become Human. Compare the faces with and without; in a game that"
                   "\ndraws the right way up it does the opposite.");

        if (upright == DlssNr::UprightStatus::Impossible)
            ImGui::TextDisabled("Not possible here.");
    }

    ImGui::TreePop();
}

// Frames on the screen for each one the game draws, as far as OptiScaler can tell: its own frame generation, the game's DLSS-G or
// the game's FSR (FidelityFX 3.1 and later). 1: none found.
static int FrameGenFound()
{
    auto& state = State::Instance();

    if (auto* fg = state.currentFG; fg != nullptr && fg->IsActive() && !fg->IsPaused())
    {
        const auto config = Config::Instance();
        const int made = state.activeFgOutput == FGOutput::DLSSG  ? (int) config->FGDLSSGInterpolationCount.value_or_default()
                         : state.activeFgOutput == FGOutput::XeFG ? (int) config->FGXeFGInterpolationCount.value_or_default()
                                                                  : 1;
        return std::clamp(std::max(made, state.DlssgDetectedInterpolationCount()), 1, 5) + 1;
    }

    // AMD's in the game makes one frame, no more.
    return std::max(std::clamp(state.DlssgDetectedInterpolationCount(), 0, 5) + 1, state.FfxGameFg() ? 2 : 1);
}

// Frame generation needs the frames it goes between on time. With a GPU that is full and a game that draws fewer than were asked for,
// the screen repeats one now and then, and everything that moves trembles.
bool FrameGenStarved(double& draws, double& wanted)
{
    const Config* config = Config::Instance();
    const int asked = config->DlssNrCalibrateScreenFps.value_or_default();
    const int chosen = config->DlssNrCalibrateFrameGen.value_or_default();
    const int found = FrameGenFound(), times = found > 1 ? found : chosen > 1 ? chosen : 1;
    const DlssNr::AutoStatus now = DlssNr::GetAutoStatus();

    if (times < 2 || asked <= 0 || !now.frames.valid || now.load < 97.0)
        return false;

    draws = now.frames.fps, wanted = (double) asked / times;
    return draws < wanted * 0.93;
}

// The Speed that is chosen by hand, or by Calibrate: where Speed starts from and comes back to when it goes up by itself.
static int UsualPace(Config* config)
{
    using AutoControl = DlssNrAuto::Controller;
    const int pace = AutoControl::Known((int) lroundf(config->DlssNrAutoMinPace.value_or_default()));
    int index = 0;

    while (index < kPaceCount - 1 && kPaces[index] < (float) pace)
        ++index;

    return index;
}

// The size between what is set and seven tenths of it, as the scenes ask for it (DlssNr_AutoSize.h).
// Our corrections on a smaller copy of the frame (DlssNr_Small_Dx12.h).
static void LighterCorrections(Config* config)
{
    bool lighter = config->DlssNrLighter.value_or_default();
    const bool can = !config->DlssNrPreSr.value_or_default() && !DlssNr::IsRunningVk();

    if (!can)
        ImGui::BeginDisabled();

    if (ImGui::Checkbox("Lighter corrections", &lighter))
        config->DlssNrLighter = lighter;

    if (!can)
        ImGui::EndDisabled();

    HelpMarker("What is done beside DLSS 5 on every frame (trails, outlines, light, smoothing) is done on a smaller picture too: about a quarter"
               "\nless work for the graphics card. The game's own picture stays whole."
               "\n\nAt 70% where the size of DLSS 5 is set to 70% or less, at 85% up to 85%: there is nothing finer to keep there."
               "\nAbove that, with \"Adjust the size by itself\", only once it has mostly worked at the smaller size, and behind a loading screen."
               "\n\nIf you see something wrong around hair, leaves or people, untick it and compare. Changing it loads DLSS 5 again once: a short stutter.");
    GainTag(Gains().lighter > 0.0 ? Gains().lighter : Gains().lighterCould, Gains().lighter > 0.0);
    WhyGrey(can ? nullptr : DlssNr::IsRunningVk() ? kNotVulkan : kNotBefore);
}

static void SizeByItself(Config* config)
{
    bool itself = config->DlssNrAutoSize.value_or_default();
    const bool can = !config->DlssNrPreSr.value_or_default() && config->DlssNrWorkingScale.value_or_default() <= 1.0f && !DlssNr::IsRunningVk();

    if (!can)
        ImGui::BeginDisabled();

    if (ImGui::Checkbox("Adjust the size by itself", &itself))
        config->DlssNrAutoSize = itself;

    if (!can)
        ImGui::EndDisabled();

    HelpMarker("When the graphics card has too much to do, DLSS 5 works on a smaller picture: 85% of the size you set, then 70%. It goes"
               "\nback up to your size once there is room, never above. Nothing is loaded again for it, so nothing stutters."
               "\nWith \"Adjust Speed by itself\" too, the size goes first and Speed last."
               "\nOff: the size stays where you set it."
               "\n\nNot in Vulkan games.");
    WhyGrey(can ? nullptr : DlssNr::IsRunningVk() ? kNotVulkan : config->DlssNrPreSr.value_or_default() ? kNotBefore : "Only with a size of DLSS 5 of 100% or less.");

    if (const int now = DlssNr::GetAutoStatus().size; itself && can && now > 0)
    {
        ImGui::SameLine();
        const int set = (int) std::lround(config->DlssNrWorkingScale.value_or_default() * 100.0f);

        if (now < set)
            ImGui::TextDisabled(Lang::T("%d%% right now, set to %d%%"), now, set);
        else
            ImGui::TextDisabled(Lang::T("%d%% right now"), now);
    }
}

static void SpeedByItself(Config* config)
{
    bool on = config->DlssNrAuto.value_or_default();

    if (ImGui::Checkbox("Adjust Speed by itself", &on))
    {
        if (on)
        {
            // From the Speed there is now.
            config->DlssNrAutoMinPace = kPaces[std::max(PaceIndex(config), 0)];
            config->DlssNrAuto = true;
        }
        else
            DlssNr::StopAuto(config);
    }

    HelpMarker("Speed goes up when the GPU is over Max GPU load, up to x8, and comes back when there is room again."
               "\nIt needs a frame limit: the game's, V-Sync or the driver's. Without one the GPU is always full, and Speed stays high."
               "\nOff: Speed stays where you put it. Direct3D 12, NVIDIA driver.");

    const DlssNr::AutoStatus now = DlssNr::GetAutoStatus();

    if (!config->DlssNrAuto.value_or_default())
    {
        if (now.load >= 0.0)
            ImGui::Text("Now: GPU %.0f%%", now.load);

        return;
    }

    if (!now.active)
    {
        ImGui::TextDisabled("Waiting for Neural Rendering to run.");
        return;
    }

    if (now.load >= 0.0)
        ImGui::Text("Now: x%d, GPU %.0f%%", now.pace, now.load);
    else
        ImGui::Text("Now: x%d", now.pace);

    char room[320];
    const char* note = "Measuring...";

    switch (now.state)
    {
    case DlssNrAuto::State::Measuring: break;
    case DlssNrAuto::State::Holding: note = "Holding."; break;
    case DlssNrAuto::State::TooHigh: note = "GPU load over the limit."; break;
    case DlssNrAuto::State::WaitingRoom:
        snprintf(room, sizeof(room), Lang::T("x%d would put the GPU at about %.0f%%."), now.slower, now.expected);
        note = now.expected > 0.0 ? room : "Measuring...";
        break;
    case DlssNrAuto::State::AtLimit: note = "GPU still full at x8."; break;
    case DlssNrAuto::State::NoReading: note = "The driver gives no GPU load: Speed stays as it is."; break;
    }

    // Room left, and it stays: that is where it was put. On the same line, or all that is below would jump.
    char floor[160], more[320] = "";

    if (const int usual = (int) kPaces[UsualPace(config)];
        now.state == DlssNrAuto::State::Holding && usual > 1 && now.pace <= usual && now.load >= 0.0 && now.load < 80.0)
    {
        snprintf(floor, sizeof(floor), Lang::T("Holding: never under x%d."), usual);
        snprintf(more, sizeof(more), Lang::T("Never under x%d, your choice or Calibrate's. Calibrate again to use the room."), usual);
        note = floor;
    }

    ImGui::SameLine();
    ImGui::TextDisabled("%s", note);

    if (more[0] != 0)
        HelpMarker(more);
    else if (now.state == DlssNrAuto::State::AtLimit)
        HelpMarker("Calibrate here, lower the game's settings, or set a frame limit.");
}

static void FramesAndMemory(Config* config)
{
    const DlssNr::AutoStatus now = DlssNr::GetAutoStatus();

    if (now.frames.valid)
        ImGui::Text("Frames: %.0f a second, %s", now.frames.fps, EvennessText(now.frames, now.load).c_str());
    else
        ImGui::TextDisabled("Frames: measuring...");

    if (now.memory.totalGb > 0.0)
    {
        ImGui::Text("Video memory: %.1f of %.1f GB", now.memory.usedGb, now.memory.totalGb);

        if (now.memory.Short())
        {
            ImGui::SameLine();
            ImGui::TextColored(ImVec4(1.0f, 0.65f, 0.3f, 1.0f), "too short");
            HelpMarker("Windows keeps moving things out of it to make room for others: this causes stutter. Lower the game's textures, or use 1 model pass.");
        }
        else if (now.memory.Full())
        {
            ImGui::SameLine();
            ImGui::TextDisabled("full, without harm");
            HelpMarker("Windows likes to keep it full. It only hurts when things have to be moved out for others to come in, and that is not so now.");
        }

        if (now.memory.given > 0.0)
        {
            ImGui::TextDisabled(Lang::T("This game: %.1f GB, of %.1f that Windows gives it"), now.memory.taken, now.memory.given);

            if (now.memory.Over() > 0.05)
                ImGui::TextColored(ImVec4(1.0f, 0.65f, 0.3f, 1.0f), Lang::T("At least %.1f GB too much"), now.memory.Over());
        }
    }

    bool onScreen = config->DlssNrStatusLine.value_or_default();

    if (ImGui::Checkbox("Show status on screen", &onScreen))
        config->DlssNrStatusLine = onScreen;

    HelpMarker("Real speed (frames per model run, counted), rendered frames per second without frame generation,"
               "\nGPU load, and whether the frames last equally long. Slightly uneven is hard to see. Choppy is felt"
               "\nwhatever the frame rate: a lighter model (1 pass, Periphery, lower resolution) evens it out.");
}

// How many passes, how many frames, and the fork finds the rest.
static void SectionCalibrate(Config* config)
{
    ImGui::SeparatorText("Calibrate");
    const auto& c = Costs();
    ImGui::TextWrapped("Finds the most beautiful picture your graphics card can keep smooth. Go to a heavy place, a town or a crowd for example, and stand still: it takes two to three minutes. If the game stutters somewhere else later, do it again there.");

    if (c.calibrating)
    {
        char text[256];
        snprintf(text, sizeof(text), Lang::T("%d of %d: %s"), c.step, c.steps, Lang::T(c.doing.c_str()));
        ImGui::ProgressBar((float) c.step / (float) std::max(c.steps, 1), ImVec2(ImGui::GetFontSize() * 24.0f, 0.0f), text);
        ImGui::SameLine();

        if (ImGui::SmallButton("Stop##calibrate"))
            DlssNr::CancelMeasure();

        ImGui::TextWrapped("%s", Lang::T("Stand still, the test is running. The menu closes and comes back at the end; open it to stop. The same half second of the game is shown again and again: that is normal, it is how the settings are compared."));
        return;
    }

    ImGui::BeginDisabled(c.measuring);
    int passes = std::clamp(config->DlssNrCalibratePasses.value_or_default(), 1, 3);

    const int fixed = config->DlssNrCalibrateScale.value_or_default();

    // The same as under "By hand": OneValue.
    if (ImGui::SliderInt("Passes of DLSS 5", &passes, 1, 3))
        config->DlssNrCalibratePasses = passes;

    HelpMarker("A pass is DLSS 5 working on the picture once. With 2 or 3, it works again on its own result: a stronger effect, but more work for the\n"
               "graphics card. 1 or 2 suit most cards, 3 is for fast ones.\n"
               "Calibrate never takes one away. While you play one may go for a moment, when the video memory is full.");

    if (fixed > 0)
    {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.45f, 0.95f, 0.5f, 1.0f));

        if (passes > 1 && config->DlssNrCalibrateFirst.value_or_default() < fixed)
            ImGui::TextWrapped(Lang::T("Your choice: %d pass(es), at %d%% of the size, the first one at %d%%. Calibrate starts from that, and goes smaller only where the game would not be smooth otherwise."), passes,
                               fixed, config->DlssNrCalibrateFirst.value_or_default());
        else
            ImGui::TextWrapped(Lang::T("Your choice: %d pass(es), at %d%% of the size. Calibrate starts from that, and goes smaller only where the game would not be smooth otherwise."), passes, fixed);

        ImGui::PopStyleColor();

        if (ImGui::SmallButton("Forget my choice"))
            config->DlssNrCalibrateScale = 0;

        HelpMarker("Calibrate will then decide everything by itself. Nothing changes until you start it.\n"
                   "To choose by eye again: tab DLSS 5 Lab, \"Help me choose\".");
    }

    // Asked for as they are seen, on the screen. With frame generation the game draws only a part of them.
    static constexpr int kFps[] = { 30, 40, 45, 50, 60, 72, 75, 80, 90, 100, 120, 144, 165, 180, 200, 240 };
    static constexpr int kFpsCount = (int) std::size(kFps);
    const auto frames = DlssNr::GetAutoStatus().frames;
    auto nearest = [](double fps)
    {
        int best = 0;

        for (int i = 1; i < kFpsCount; ++i)
            if (std::fabs(kFps[i] - fps) < std::fabs(kFps[best] - fps))
                best = i;

        return best;
    };
    const int found = FrameGenFound();
    int chosen = std::clamp(config->DlssNrCalibrateFrameGen.value_or_default(), 0, 4); // 0 as found, 1 none, 2 to 4
    const int times = chosen == 0 ? found : chosen;
    int at = nearest(config->DlssNrCalibrateScreenFps.value_or_default() > 0 ? config->DlssNrCalibrateScreenFps.value_or_default()
                     : frames.valid                                          ? frames.fps * times
                                                                             : 60.0);
    char label[48];
    snprintf(label, sizeof(label), "%d", kFps[at]);

    if (ImGui::SliderInt("Frames per second you want on screen", &at, 0, kFpsCount - 1, label, ImGuiSliderFlags_NoInput))
        config->DlssNrCalibrateScreenFps = kFps[std::clamp(at, 0, kFpsCount - 1)];

    HelpMarker("What you see on the screen, the frames of frame generation included."
               "\nThe game, V-Sync or the driver has to hold that rate: Calibrate makes room for it, it does not limit anything.");

    char asFound[96];
    snprintf(asFound, sizeof(asFound), Lang::T(found > 1 ? "Found: on, x%d" : "Found: off"), found);
    const char* const kGen[] = { asFound, "Off", "On, x2", "On, x3", "On, x4" };

    if (ImGui::Combo("Frame generation used", &chosen, kGen, IM_ARRAYSIZE(kGen)))
        config->DlssNrCalibrateFrameGen = chosen;

    HelpMarker("Found by itself for OptiScaler's own, for DLSS frame generation and for FSR 3.1 and later built into the game. Say so here"
               "\nwhen what is found is wrong: FSR 3.0, Smooth Motion and other tools are not seen."
               "\nHow many frames there are for each one the game draws: x2 is one drawn, one made up.");

    const double drawn = (double) kFps[std::clamp(at, 0, kFpsCount - 1)] / times;

    if (times > 1)
        ImGui::Text("%d on screen with frame generation x%d: the game draws %.0f itself.", kFps[std::clamp(at, 0, kFpsCount - 1)], times, drawn);
    else
        ImGui::Text("%d on screen, no frame generation: the game draws all %.0f.", kFps[std::clamp(at, 0, kFpsCount - 1)], drawn);

    int maxLoad = std::clamp((int) lroundf(config->DlssNrAutoMaxLoad.value_or_default()), 50, 99);

    if (ImGui::SliderInt("Max GPU load", &maxLoad, 50, 99, "%d%%"))
        config->DlssNrAutoMaxLoad = (float) maxLoad;

    HelpMarker("How much of your graphics card may be used. The rest stays free for the heavier moments of the game: above this, DLSS 5 makes itself\n"
               "lighter. 95% suits most games. Lower: a cooler card and more in reserve, but a slightly less beautiful picture.");
    MaxPaceCombo(config);

    if (frames.valid)
    {
        // Far from what it does now: most often frame generation is on and not seen, or the other way round.
        const bool other = frames.fps > drawn * 1.4 || frames.fps < drawn * 0.65;

        if (other)
            ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "The game draws %.0f now, not %.0f: check the FPS wanted and frame generation.", frames.fps, drawn);
        else
            ImGui::TextDisabled("The game draws %.0f now.", frames.fps);
    }

    if (c.width > 0)
    {
        ImGui::Text("Picture: %u x %u", c.width, c.height);

        // Not always the one chosen in the game: in a borderless window many games take the one Windows has.
        const double times = (double) c.width * c.height / (2560.0 * 1440.0);
        const auto memory = DlssNr::GetAutoStatus().memory;

        if (times > 1.3 && (memory.Full() || (frames.valid && frames.fps < drawn * 0.65)))
        {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.55f, 0.3f, 1.0f));
            ImGui::TextWrapped(Lang::T("Too heavy for this graphics card: DLSS 5 has %.1f times the work of 2560 x 1440. If you chose less in the game,"
                                       " set Windows to that resolution before starting it."), times);
            ImGui::PopStyleColor();
        }
    }

    ImGui::BeginDisabled(!c.valid);

    if (ImGui::Button("Calibrate"))
        DlssNr::StartCalibration(passes, drawn, DlssNr::ReportNow());

    const bool again = c.valid && CalibrateAgain(*config, c);

    if (again)
        CallsFor(Next::Calibrate);

    ImGui::EndDisabled();

    if (c.undo)
    {
        ImGui::SameLine();

        if (ImGui::Button("Undo##calibrate"))
            DlssNr::UndoCalibration();
    }

    HelpMarker("What happens during the test:\n"
               "1. It checks whether the game is smooth with your settings of now.\n"
               "2. It tries the others on the same half second of the game, and compares what each one saves and what it does to the picture.\n"
               "3. It keeps the most beautiful one that is really smooth, and saves it.\n\n"
               "If nothing is better, yours stay. \"Undo\" brings the old ones back. Your look (colours, contrast, skin) is not touched.");
    WhyGrey(WhyIdle(c));

    if (again)
    {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.45f, 0.95f, 0.5f, 1.0f));
        ImGui::TextWrapped("%s", Lang::T("What you ask for has changed since the last calibration. Press \"Calibrate\" so that the game is smooth with it: your passes are kept, and it starts from your size."));
        ImGui::PopStyleColor();
    }

    if (!c.problem.empty())
    {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.55f, 0.3f, 1.0f));
        ImGui::TextWrapped("%s", c.problem.c_str());
        ImGui::PopStyleColor();
    }

    if (!c.chosen.empty())
    {
        ImGui::PushStyleColor(ImGuiCol_Text, kSaves);
        ImGui::TextWrapped("%s", c.chosen.c_str());
        ImGui::PopStyleColor();
        ImGui::TextWrapped("%s", c.verdict.c_str());
    }

    if (c.picture >= 0.0)
    {
        // Green, orange, red; grey where the pictures say little.
        const bool vague = c.pictureNoise > 10.0;
        const ImVec4 colour = vague                ? ImVec4(0.65f, 0.65f, 0.65f, 1.0f)
                              : c.picture <= 15.0   ? ImVec4(0.35f, 0.95f, 0.45f, 1.0f)
                              : c.picture <= 30.0 ? ImVec4(1.0f, 0.75f, 0.2f, 1.0f)
                                                  : ImVec4(1.0f, 0.4f, 0.3f, 1.0f);
        ImGui::TextColored(colour, c.pictureChosen ? "Picture: it differs from what you chose by eye on about %.0f%% of it."
                                    : c.pictureReckoned ? "Picture: yours differs from DLSS 5 at its best on about %.0f%% of it."
                                                     : "Picture: yours differs from DLSS 5 at its best on %.0f%% of it.",
                           c.picture);
        if (vague)
            ImGui::TextDisabled("Not reliable in this place: its light comes and goes (give or take %.0f%%).", c.pictureNoise);

        HelpMarker("How much of the picture is at least a tenth lighter or darker than with every pass on every frame and nothing saved,"
                   "\nagainst the rest of the picture: all of it a little lighter does not count."
                   "\nDifferent is not always worse: it is mostly another mood, not lost detail."
                   "\n\"About\": worked out by Calibrate from the settings one by one. \"Measure my settings\", with pictures, measures it.");
    }

    ImGui::SeparatorText("While you play");
    ImGui::TextWrapped("These work with what Calibrate found as well as with what you set by hand: lighter as soon as the game is too heavy, then back to your settings.");
    SpeedByItself(config);
    SizeByItself(config);
    LighterCorrections(config);
    ImGui::EndDisabled();
    FramesAndMemory(config);
}

static void SectionManual(Config* config);

static void SectionSimple(Config* config)
{
    if (const char* note = DlssNr::PictureNote(); note[0] != 0 && config->DlssNrEnabled.value_or_default())
        ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "%s", Lang::T(note));

    if (DlssNr::HeldForLevel())
        ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f),
                           "Silent Hill 2: DLSS 5 and frame generation start a few seconds after a game is loaded.");

    if (DlssNr::IsRunningVk())
    {
        ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f),
                           "Vulkan: everything below needs \"DLSS w/Dx12\" as the upscaler.");

        if (ImGui::SmallButton("Change to it"))
        {
            State::Instance().newBackend = Upscaler::DLSS_on12;

            for (auto& [handle, change] : State::Instance().changeBackend)
                change = true;
        }
        else if (auto* const up = UpscalerInstances::Primary(); up != nullptr && !up->IsWithDx12())
            CallsFor(Next::Backend);
    }

    if (const int fix = DlssNr::DepthFix(); fix != 0)
    {
        ImGui::TextColored(ImVec4(0.45f, 0.8f, 0.45f, 1.0f), "Wrong depth direction found and put right (%s).",
                           Lang::T(fix == 1 ? "it is reversed" : "it is not reversed"));
        ImGui::SameLine();

        if (ImGui::SmallButton("Undo"))
            DlssNr::UndoDepthFix();

        HelpMarker("The game, or the mod that adds DLSS to it, tells the upscaler the wrong way round what is near and what is"
                   "\nfar. People then leave a trail on the ground behind them. Undo leaves it as the game says, for good.");
    }

    SectionCalibrate(config);
    ImGui::Spacing();

    if (ImGui::TreeNodeEx("By hand", ImGuiTreeNodeFlags_Framed | ImGuiTreeNodeFlags_SpanAvailWidth | ImGuiTreeNodeFlags_DefaultOpen))
    {
        SectionManual(config);
        ImGui::TreePop();
    }
}

// How large a picture the model works on. most: percent, above 100 under More settings only. What it stands at.
static int SizeSlider(Config* config, int most)
{
    const bool preSrOn = config->DlssNrPreSr.value_or_default();

    // Any percentage, rather than a handful of steps somebody chose in advance. The lower bound
    // is 25%: below that the model is working on so little of the picture that its answer no
    // longer survives being enlarged onto it.
    // Applied when the handle is let go, not while it is moving.
    //
    // Every distinct value here is a different working size, and a different working size tears
    // down the scratch textures and rebuilds the model. Writing it on each pixel of a drag meant
    // dozens of rebuilds in a second, which is felt as the whole frame hitching. The slider still
    // reads live; only the commit waits.
    static int pendingScale = -1;

    int scalePercent = pendingScale >= 0
                           ? pendingScale
                           : (int) lroundf(config->DlssNrWorkingScale.value_or_default() * 100.0f);

    if (preSrOn)
        ImGui::BeginDisabled();

    const int scaleBefore = scalePercent;

    if (ImGui::SliderInt("Size of DLSS 5", &scalePercent, 25, most, "%d%%"))
    {
        // With the gamepad or the keys a step is a hundredth of the slider: it went from 99 to 101. By fives, and one by one when it is
        // asked to go finer. The mouse, and a number that is typed, go where they like.
        const bool typed = ImGui::TempInputIsActive(ImGui::GetItemID());

        if (!typed && ImGui::GetCurrentContext()->ActiveIdSource != ImGuiInputSource_Mouse && scalePercent != scaleBefore)
        {
            const bool up = scalePercent > scaleBefore, fine = ImGui::IsKeyDown(ImGuiKey_NavGamepadTweakSlow) || ImGui::GetIO().KeyCtrl;
            scalePercent = fine ? scaleBefore + (up ? 1 : -1) : up ? scaleBefore / 5 * 5 + 5 : (scaleBefore + 4) / 5 * 5 - 5;
            scalePercent = std::clamp(scalePercent, 25, most);
        }

        pendingScale = scalePercent;
    }

    if (ImGui::IsItemDeactivatedAfterEdit() && pendingScale >= 0)
    {
        config->DlssNrWorkingScale = std::clamp(pendingScale, 25, most) / 100.0f;
        pendingScale = -1;
    }

    if (preSrOn)
        ImGui::EndDisabled();

    HelpMarker("How large a picture DLSS 5 works on, as a part of the screen. 70% is about half the work of 100%: this is what makes it lighter\n"
               "most. The game's own picture stays whole, only what DLSS 5 adds is a little less fine.\n"
               "With \"Adjust the size by itself\" it is the most it works at: it goes lower when the game is too heavy, and comes back.\n"
               "Not used before the upscaler (pre-SR), which already works on fewer pixels.");
    GainTag(Gains().size);
    WhyGrey(preSrOn ? kNotBefore : nullptr);
    return scalePercent;
}

static void SectionManual(Config* config)
{
    const bool measuring = Costs().measuring;
    WhyGrey(measuring ? "Wait for the test to end." : nullptr);
    ImGui::BeginDisabled(measuring);

    ImGui::TextWrapped("The settings that are in use. Calibrate writes what it finds here; change them if you like.");

    if (Gains().valid)
    {
        // What the numbers beside them are.
        ImGui::TextColored(kSaves, "Green: spared");
        ImGui::SameLine();
        ImGui::TextColored(kCosts, "orange: taken");
        ImGui::SameLine();

        if (const double budget = Costs().budget; budget > 0.0)
            ImGui::TextDisabled(Lang::T("for each frame, of the %.1f ms it has."), budget);
        else
            ImGui::TextDisabled("for each frame.");
    }

    const bool automatic = config->DlssNrAuto.value_or_default();
    int pace = PaceIndex(config);
    // When it moves by itself, the one it comes back to.
    int shown = automatic ? UsualPace(config) : std::max(pace, 0);
    const char* paceLabel = !automatic && pace < 0 ? "Custom" : kPaceNames[shown];

    if (ImGui::SliderInt("Speed", &shown, 0, kPaceCount - 1, paceLabel, ImGuiSliderFlags_NoInput))
    {
        if (automatic)
        {
            DlssNr::PauseAuto(config);
            config->DlssNrAutoMinPace = kPaces[std::clamp(shown, 0, kPaceCount - 1)];
        }

        ApplyPace(config, shown);
    }

    HelpMarker("DLSS 5 does not have to work on every frame. x1: on every one, the most exact. x4: on one frame in four, and what it did is carried\n"
               "over to the three others: much lighter, but there can be small trails behind what moves.\n"
               "With \"Adjust Speed by itself\", this is where it starts, and comes back to.");
    GainTag(Gains().speed);

    // What trails is an edit's age in time, not in frames: 8 at 90 fps is as fresh as 3 at 30.
    if (const auto frames = DlssNr::GetAutoStatus().frames;
        pace > 0 && frames.valid && frames.fps > 0.0 && kPaces[pace] / frames.fps > DlssNrAuto::Controller::kMaxAge)
        ImGui::TextDisabled("Old edits (up to %.2f s): more ghosting likely.", kPaces[pace] / frames.fps);

    if (config->DlssNrCacheEnabled.value_or_default() && DlssNr::GetAutoStatus().starting)
        ImGui::TextDisabled(DlssNr::GetAutoStatus().inMenu
                                ? "Safe start: Speed and the extra passes wait for the game to load."
                                : "Safe start: Speed and the extra passes come in after a few seconds.");

    const int passes = (int) config->DlssNrPasses.value_or_default();
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Passes");

    for (int p = 1; p <= 3; ++p)
    {
        ImGui::SameLine();

        if (ImGui::RadioButton(p == 1 ? "1" : p == 2 ? "2" : "3", passes == p))
            config->DlssNrPasses = (uint32_t) p;
    }

    HelpMarker("A pass is DLSS 5 working on the picture once. With 2 or 3, it works again on its own result: a stronger effect, but more work for the\n"
               "graphics card. 1 or 2 suit most cards, 3 is for fast ones.\n"
               "Each one also takes video memory: about 0.3 GB at 1080p.");


    if (!MeasuredTag(DlssNrCosts::What::Passes))
        GainTag(Gains().passes);

    SizeSlider(config, 100);
    const bool several = passes == 2 || passes == 3;
    const auto shared = DlssNr::GetShareStatus();
    // Calibrate and what goes by itself take care of these two.
    const bool expert = config->MenuExpert.value_or_default();

    // First pass and Cut passes in two stand under the same two conditions.
    const char* const whyPasses = !several ? "Only with 2 or 3 passes." : shared.wanted && !shared.refused ? "Not together with \"Share between passes\": set that to Off to use this." : nullptr;

    if (expert || config->DlssNrSharePasses.value_or_default() > 0)
    {
        ImGui::BeginDisabled(!several);
        static const char* const kShares[] = { "Off", "Light", "Medium", "Strong" };
        int share = std::clamp(config->DlssNrSharePasses.value_or_default(), 0, 3);

        if (ImGui::SliderInt("Share between passes", &share, 0, 3, kShares[share], ImGuiSliderFlags_NoInput))
            config->DlssNrSharePasses = share;

        ImGui::EndDisabled();
        HelpMarker("With 2 or 3 passes: the later passes take the heavy inner part of the work from the first one, on the same frame, and"
                   "\nonly redo the finer detail. Strong is the cheapest, up to three quarters off a later pass where it was measured."
                   "\nLight keeps closest to whole passes. The picture is close, not the same: compare."
                   "\nAll passes then run on one frame, from the same moment: nothing is handed from one frame to the next."
                   "\nAt Speed 1 every frame gets shorter. From 2 on the average falls but the longest frame grows by a few ms:"
                   "\nworth it where the average has room to spare, as with frame generation, and better off where it has not."
                   "\nIt stands in for the passes on frames of their own and for the first pass at two thirds."
                   "\nMethod by wilsjo2.");
        MeasuredTag(DlssNrCosts::What::Share, share);

        if (const auto& verdict = Costs().share; several && !shared.refused)
        {
            if (!verdict.text.empty())
            {
                ImGui::PushStyleColor(ImGuiCol_Text, verdict.worth ? kSaves : kCosts);
                ImGui::TextWrapped("%s", verdict.text.c_str());
                ImGui::PopStyleColor();
            }
            else
                ImGui::TextDisabled("Measure my settings says whether it is worth it here.");
        }

        WhyGrey(several ? nullptr : "Only with 2 or 3 passes.");

        if (several && shared.refused)
            ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "Not possible with this nvngx_dlssnr.dll: the passes run as without it.");
        else if (several && shared.wanted && config->DlssNrEnabled.value_or_default())
            ImGui::TextDisabled(shared.working ? "At work: the later passes share the first one's." : "Starting...");
    }

    ImGui::BeginDisabled(!several || (shared.wanted && !shared.refused));
    const float ownFirst = config->DlssNrFirstPassRatio.value_or_default();
    const int firstNow = !config->DlssNrFirstPassSmall.value_or_default() ? 100
                         : ownFirst > 0.0f                                ? (int) lroundf(ownFirst * 100.0f)
                         : config->DlssNrFirstPassHalf.value_or_default() ? 50
                                                                          : 67;
    static int firstHeld = -1; // while it is dragged: the model is built again for every other size
    int firstAt = firstHeld >= 0 ? firstHeld : firstNow;

    if (ImGui::SliderInt("First pass", &firstAt, 50, 100, firstAt >= 100 ? Lang::T("Whole") : Lang::T("%d%% of the size"), ImGuiSliderFlags_NoInput))
        firstHeld = firstAt == 67 ? 67 : std::clamp((firstAt + 2) / 5 * 5, 50, 100);

    if (!ImGui::IsItemActive() && firstHeld >= 0)
    {
        config->DlssNrFirstPassSmall = firstHeld < 100;
        config->DlssNrFirstPassHalf = firstHeld == 50;
        config->DlssNrFirstPassRatio = firstHeld == 100 || firstHeld == 50 || firstHeld == 67 ? 0.0f : firstHeld * 0.01f;
        firstHeld = -1;
    }

    const int first = firstNow >= 100 ? 0 : firstNow == 67 ? 1 : firstNow == 50 ? 2 : 3;

    ImGui::EndDisabled();
    HelpMarker("With 2 or 3 passes: a smaller first one costs about half as much, less still at half the size, and the last one,"
               "\nwhich draws the fine detail, stays whole. Look at faces far away: at half the size they lose the most."
               "\n Compare the picture with and without: it can be a little softer. Takes some more video memory. From x2 with"
               "\n2 passes, x3 with 3, and with a model resolution of 100% or less. It adds to that and to Periphery: the sides of the screen are"
               "\nthen reduced twice in the first pass. The model is built again when it is switched.");

    if (several && !MeasuredTag(DlssNrCosts::What::FirstSmall, first))
        GainTag(Gains().first > 0.0 ? Gains().first : Gains().firstCould, Gains().first > 0.0);

    WhyGrey(whyPasses);

    // Where one has just set them: the button itself is further up.
    if (const auto& costs = Costs(); costs.valid && CalibrateAgain(*config, costs))
    {
        if (ImGui::Button("Calibrate##hand"))
            DlssNr::StartCalibration(std::clamp(config->DlssNrCalibratePasses.value_or_default(), 1, 3), DrawnWanted(config), DlssNr::ReportNow());

        CallsFor(Next::Calibrate);
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.45f, 0.95f, 0.5f, 1.0f));
        ImGui::TextWrapped("%s", Lang::T("so that the game is smooth with what you have just set"));
        ImGui::PopStyleColor();
    }

    const auto cut = DlssNr::GetCutStatus();

    if (expert || (config->DlssNrCutPasses.value_for_config().value_or(false)))
    {
        ImGui::BeginDisabled(!several || (shared.wanted && !shared.refused));
        bool cutPasses = config->DlssNrCutPasses.value_or_default();

        if (ImGui::Checkbox("Cut passes in two", &cutPasses))
            config->DlssNrCutPasses = cutPasses;

        ImGui::EndDisabled();
        HelpMarker("With 2 passes from x4, or 3 from x6: each pass does one half on a frame and the other half on the next, so that"
                   "\nno frame is much longer than the others. The average stays about the same: it is for smoothness, not for more"
                   "\nframes. Where to cut is found by itself, in the first seconds."
                   "\nThe answer comes one frame later: a little more ghosting, on shadows that move above all. Compare with F4."
                   "\nNot together with Share between passes."
                   "\n\"Adjust Speed by itself\" also does it, when frames come late for the passes.");

        for (const auto& r : Costs().rows)
            if (r.what == DlssNrCosts::What::Cut)
            {
                const double d = r.longWith - r.longWithout;
                ImGui::SameLine();
                ImGui::TextColored(!r.on || std::fabs(d) < 0.2 ? kPlain : d < 0.0 ? kSaves : kCosts, "longest frame %.1f -> %.1f ms",
                                   r.longWithout, r.longWith);
            }

        WhyGrey(whyPasses);

        if (several && cut.refused)
            ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "Not possible with this nvngx_dlssnr.dll: the passes run whole.");
        else if (several && cut.wanted && config->DlssNrEnabled.value_or_default())
        {
            if (cut.working)
                ImGui::TextDisabled("At work, half a pass a frame: %s.", cut.text.c_str());
            else
                ImGui::TextDisabled("Not at work: it needs Speed x%d or more.", passes * 2);
        }
    }

    if (several && !cut.working && config->DlssNrEnabled.value_or_default() && config->DlssNrSpreadPasses.value_or_default() &&
        (!shared.wanted || shared.refused))
    {
        const auto status = DlssNr::GetAutoStatus();

        if (status.spread && passes == 3)
            ImGui::TextDisabled("One pass per frame: %.0f, %.0f and %.0f ms.", status.firstPassMs, status.middlePassMs,
                                status.secondPassMs);
        else if (status.spread)
            ImGui::TextDisabled("One pass per frame: first %.0f ms, second %.0f ms.", status.firstPassMs,
                                status.secondPassMs);
        else
            ImGui::TextDisabled("All passes on one frame now. Evener from x%d, after the upscaler.", passes);
    }

    if (expert)
        SectionAdvanced(config);

    ImGui::EndDisabled();
    SectionCosts();
}

// ---- The look and the cost of DLSS 5: every setting of it, by its name ---------------------------------------------

template <typename Visit> static void VisitProfile(Config& c, Visit&& visit)
{
    visit("PreSr", c.DlssNrPreSr);
    visit("PreSrReduced", c.DlssNrPreSrReduced);
    visit("TransferStrength", c.DlssNrTransferStrength);
    visit("ColourStrength", c.DlssNrColourStrength);
    visit("Light", c.DlssNrLight);
    visit("Shadows", c.DlssNrShadows);
    visit("Warmth", c.DlssNrWarmth);
    visit("Transfer", c.DlssNrTransfer);
    visit("WorkingScale", c.DlssNrWorkingScale);
    visit("Periphery", c.DlssNrPeriphery);
    visit("PeripheryCenter", c.DlssNrPeripheryCenter);
    visit("PeripheryCenterY", c.DlssNrPeripheryCenterY);
    visit("Coverage", c.DlssNrCoverage);
    visit("CoverageY", c.DlssNrCoverageY);
    visit("EdgeQuality", c.DlssNrEdgeQuality);
    visit("EdgeQualityY", c.DlssNrEdgeQualityY);
    visit("CentreFade", c.DlssNrCentreFade);
    visit("EdgeMatch", c.DlssNrEdgeMatch);
    visit("Pace", c.DlssNrPace);
    visit("Auto", c.DlssNrAuto);
    visit("AutoSize", c.DlssNrAutoSize);
    visit("LighterCorrections", c.DlssNrLighter);
    visit("AutoMinPace", c.DlssNrAutoMinPace);
    visit("AutoMaxLoad", c.DlssNrAutoMaxLoad);
    visit("CleanOutlines", c.DlssNrCleanOutlines);
    visit("OutlineDetection", c.DlssNrOutlineDetection);
    visit("Passes", c.DlssNrPasses);
    visit("FirstPassSmall", c.DlssNrFirstPassSmall);
    visit("FirstPassHalf", c.DlssNrFirstPassHalf);
    visit("FirstPassRatio", c.DlssNrFirstPassRatio);
    visit("SharePasses", c.DlssNrSharePasses);
    visit("CutPasses", c.DlssNrCutPasses);
    visit("PassStyles", c.DlssNrPassStyles);
    visit("Preset", c.DlssNrPreset);
    visit("Intensity", c.DlssNrIntensity);
    visit("Style", c.DlssNrStyle);
    visit("LocalStructure", c.DlssNrLocalStructure);
    visit("LocalTone", c.DlssNrLocalTone);
    visit("SkinStructure", c.DlssNrSkinStructure);
    visit("SkinStrength", c.DlssNrSkinStrength);
    visit("SkinColour", c.DlssNrSkinColour);
    visit("SkinSoftness", c.DlssNrSkinSoftness);
    visit("CacheEnabled", c.DlssNrCacheEnabled);
    visit("CacheInterval", c.DlssNrCacheInterval);
    visit("CacheAdaptive", c.DlssNrCacheAdaptive);
    visit("CacheAdaptiveThreshold", c.DlssNrCacheAdaptiveThreshold);
    visit("CacheDepthTolerance", c.DlssNrCacheDepthTolerance);
    visit("CacheFarMerge", c.DlssNrCacheFarMerge);
    visit("CacheColourTolerance", c.DlssNrCacheColourTolerance);
    visit("CacheHighDecay", c.DlssNrCacheHighDecay);
    visit("CacheRefreshBlend", c.DlssNrCacheRefreshBlend);
    visit("CacheLowGain", c.DlssNrCacheLowGain);
    visit("CacheHighGain", c.DlssNrCacheHighGain);
    visit("CacheBilateral", c.DlssNrCacheBilateral);
    visit("CacheStabilize", c.DlssNrCacheStabilize);
    visit("CacheDespeckle", c.DlssNrCacheDespeckle);
    visit("CacheCrossfade", c.DlssNrCacheCrossfade);
    visit("CacheTemporal", c.DlssNrCacheTemporal);
    visit("CacheLowTemporal", c.DlssNrCacheLowTemporal);
    visit("CacheModelHistory", c.DlssNrCacheModelHistory);
    visit("CacheFingerprint", c.DlssNrCacheFingerprint);
    visit("CacheContext", c.DlssNrCacheContext);
    visit("CacheFingerprintTolerance", c.DlssNrCacheFingerprintTolerance);
    visit("CacheSoftRefresh", c.DlssNrCacheSoftRefresh);
    visit("CacheSurfaceFill", c.DlssNrCacheSurfaceFill);
    visit("CacheCrossfadeFrames", c.DlssNrCacheCrossfadeFrames);
    visit("CacheGuided", c.DlssNrCacheGuided);
    visit("CacheGuidedStrength", c.DlssNrCacheGuidedStrength);
    visit("CacheAging", c.DlssNrCacheAging);
    visit("CacheAgeHalfLife", c.DlssNrCacheAgeHalfLife);
    visit("CacheAgeNeutral", c.DlssNrCacheAgeNeutral);
    visit("CacheAdaptiveSpeed", c.DlssNrCacheAdaptiveSpeed);
    visit("CacheAdaptiveMin", c.DlssNrCacheAdaptiveMin);
    visit("CacheAntiPop", c.DlssNrCacheAntiPop);
    visit("CacheAntiPopRate", c.DlssNrCacheAntiPopRate);
    visit("CacheMotionPriority", c.DlssNrCacheMotionPriority);
    visit("CacheBudgetMs", c.DlssNrCacheBudgetMs);
    visit("CacheStillMax", c.DlssNrCacheStillMax);
    visit("CacheStillHold", c.DlssNrCacheStillHold);
    visit("CacheNoiseAware", c.DlssNrCacheNoiseAware);
    visit("CacheAsync", c.DlssNrCacheAsync);
    visit("FGSync", c.DlssNrFGSync);
    visit("MotionFade", c.DlssNrMotionFade);
    visit("MotionFadeStart", c.DlssNrMotionFadeStart);
    visit("MotionFadeEnd", c.DlssNrMotionFadeEnd);
    visit("MotionFadeSkipModel", c.DlssNrMotionFadeSkipModel);
    visit("JbuUpsample", c.DlssNrJbuUpsample);
    visit("JbuSigma", c.DlssNrJbuSigma);
    visit("SpeckleCleanup", c.FGSpeckleCleanup);
    visit("SpeckleCleanupStrength", c.FGSpeckleCleanupStrength);
}

template <typename T> static std::string ProfileText(const std::optional<T>& value)
{
    if (!value.has_value())
        return "auto";

    if constexpr (std::is_same_v<T, bool>)
        return *value ? "true" : "false";
    else if constexpr (std::is_same_v<T, std::string>)
        return *value;
    else if constexpr (std::is_same_v<T, float>)
    {
        // Whatever the system's language writes for a decimal point.
        char text[32] = {};
        const auto end = std::to_chars(text, text + sizeof(text) - 1, *value);
        return std::string(text, end.ptr);
    }
    else
        return std::to_string(*value);
}

// False when the text is not a value of that kind; the setting is then left as it is.
template <typename T> static bool ProfileValue(const std::string& text, std::optional<T>& value)
{
    if (text == "auto")
    {
        value.reset();
        return true;
    }

    if constexpr (std::is_same_v<T, bool>)
    {
        if (text != "true" && text != "false")
            return false;

        value = text == "true";
        return true;
    }
    else if constexpr (std::is_same_v<T, std::string>)
    {
        value = text;
        return true;
    }
    else
    {
        T parsed {};
        const auto end = std::from_chars(text.data(), text.data() + text.size(), parsed);

        if (end.ec != std::errc() || end.ptr != text.data() + text.size())
            return false;

        value = parsed;
        return true;
    }
}

// ---- The last setting that was changed, before and after ---------------------------------------------------------------

using FlipState = std::vector<std::pair<const char*, std::string>>;

struct Flip
{
    FlipState seen, before, after; // before and after: whole, so that Speed, which is several settings, goes together
    double lookedAt = -10.0, changedAt = -100.0;
};

static std::mutex g_flipMutex;
static Flip g_flip;

// The user's own values, not what Auto or a measure is running at the moment.
static FlipState FlipRead(Config& config)
{
    FlipState all;
    VisitProfile(config, [&](const char* key, auto& setting) { all.emplace_back(key, ProfileText(setting.value_for_config())); });
    return all;
}

static std::string FlipSaid(Config* config, const std::string& key, const std::string& value)
{
    static constexpr struct { const char *key, *name, *off; } kNames[] = {
        { "Pace", "Speed", nullptr }, { "Auto", "Adjust Speed by itself", nullptr }, { "AutoSize", "Adjust the size by itself", nullptr }, { "LighterCorrections", "Lighter corrections", nullptr }, { "SharePasses", "Share between passes", nullptr }, { "Passes", "Passes", nullptr }, { "AutoMaxLoad", "Max GPU load", nullptr },
        { "Periphery", "Periphery", nullptr }, { "FirstPassSmall", "Smaller first pass", nullptr }, { "FirstPassHalf", "First pass at half", nullptr }, { "FirstPassRatio", "Size of the first pass", nullptr },
        { "CutPasses", "Cut passes in two", nullptr },
        { "CleanOutlines", "Clean outlines", nullptr }, { "WorkingScale", "Size of DLSS 5", nullptr },
        { "TransferStrength", "Strength", nullptr }, { "ColourStrength", "Colour", nullptr }, { "Light", "Added light", nullptr }, { "Shadows", "Added shadows", nullptr }, { "Warmth", "Cold <> Warm", nullptr }, { "Intensity", "Intensity", nullptr },
        { "LocalStructure", "Relief and detail", nullptr }, { "LocalTone", "Local contrast", nullptr },
        { "SkinStructure", "Relief of the skin", nullptr }, { "SkinStrength", "Strength on the skin", nullptr }, { "SkinColour", "Colours of the skin", nullptr },
        { "SkinSoftness", "Softness of the skin", nullptr }, { "CacheModelHistory", "Trails <> Stability", nullptr } };
    std::string name = key;

    for (const auto& n : kNames)
        if (key == n.key)
            name = Lang::T(n.name);

    if (key == "Pace" || key == "CacheEnabled" || key == "CacheInterval")
        return std::string(Lang::T("Speed")) + " " + (PaceIndex(config) < 0 ? Lang::T("custom") : kPaceNames[PaceIndex(config)]);

    if (key == "SharePasses")
    {
        static const char* const kShares[] = { "Off", "Light", "Medium", "Strong" };
        return name + ": " + Lang::T(kShares[std::clamp(config->DlssNrSharePasses.value_or_default(), 0, 3)]);
    }

    if (key == "Passes")
        return name + ": " + std::to_string(config->DlssNrPasses.value_or_default());

    if (key == "CleanOutlines")
        return name + ": " + std::to_string((int) lroundf(config->DlssNrCleanOutlines.value_or_default() * 100.0f)) + "%";

    if (key == "Style")
    {
        static const char* const kStyles[] = { "Default", "Natural", "Cinematic" };
        return name + ": " + Lang::T(kStyles[std::min(config->DlssNrStyle.value_or_default(), 2u)]);
    }

    return name + ": " + (value == "auto" ? Lang::T("as it comes") : value == "true" ? Lang::T("on") : value == "false" ? Lang::T("off") : value);
}

// What tells the change best: the first that differs, Speed by its own name.
static size_t FlipFirst(const FlipState& a, const FlipState& b)
{
    size_t first = a.size();

    for (size_t i = 0; i < a.size() && i < b.size(); ++i)
        if (a[i].second != b[i].second)
        {
            if (first == a.size())
                first = i;

            if (strcmp(a[i].first, "Pace") == 0)
                return i;
        }

    return first;
}

void WatchFlip(Config* config)
{
    static LARGE_INTEGER frequency = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f; }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    const double now = (double) t.QuadPart / (double) frequency.QuadPart;
    std::lock_guard<std::mutex> lock(g_flipMutex);

    if (now - g_flip.lookedAt < 0.2 && now >= g_flip.lookedAt)
        return;

    g_flip.lookedAt = now;
    FlipState all = FlipRead(*config);

    if (g_flip.seen.empty())
        g_flip.seen = all;

    if (all == g_flip.seen)
        return;

    // A slider that is still moving is one change, from where it stood at first. Back where it started: from where it was
    // just before.
    const bool same = !g_flip.before.empty() && now - g_flip.changedAt < 1.5 && all != g_flip.before;

    if (!same)
        g_flip.before = g_flip.seen;

    g_flip.after = all;
    g_flip.seen = std::move(all);
    g_flip.changedAt = now;
}

std::string FlipName()
{
    std::lock_guard<std::mutex> lock(g_flipMutex);

    if (g_flip.before.empty())
        return "";

    const size_t at = FlipFirst(g_flip.before, g_flip.after);
    return at < g_flip.after.size() ? FlipSaid(Config::Instance(), g_flip.after[at].first, g_flip.after[at].second) : "";
}

// Only what differs between the two: anything else stays as it is now.
static void FlipPut(Config* config, const FlipState& from, const FlipState& to)
{
    auto touched = [&](const char* key) -> const std::string*
    {
        for (size_t i = 0; i < to.size(); ++i)
            if (strcmp(to[i].first, key) == 0)
                return to[i].second != from[i].second ? &to[i].second : nullptr;

        return nullptr;
    };

    if (const std::string* automatic = touched("Auto"); automatic != nullptr && *automatic != "true")
        DlssNr::StopAuto(config);

    VisitProfile(*config,
                 [&](const char* key, auto& setting)
                 {
                     const std::string* text = touched(key);

                     if (text == nullptr)
                         return;

                     auto value = setting.value_for_config();

                     if (ProfileValue(*text, value))
                         setting = value;
                 });

    // As the Speed slider does.
    if (touched("Pace") != nullptr || touched("CacheEnabled") != nullptr)
        DlssNr::RequestSettleReset();
}

std::string FlipLast(Config* config)
{
    if (DlssNr::GetCosts().measuring)
        return "Not while the settings are being measured.";

    std::lock_guard<std::mutex> lock(g_flipMutex);

    if (g_flip.before.empty())
        return "Change a setting first: this key then goes back and forth.";

    const size_t at = FlipFirst(g_flip.after, g_flip.before);
    FlipPut(config, g_flip.after, g_flip.before);
    std::swap(g_flip.before, g_flip.after);
    g_flip.seen = FlipRead(*config);
    g_flip.changedAt = -100.0;
    return FlipSaid(config, g_flip.after[at].first, g_flip.after[at].second);
}

// ---- Four profiles for each game (DlssNr_Profiles.h) -------------------------------------------------------------------

static std::mutex g_profilesMutex; // Calibrate keeps its own from the thread that draws the game
static DlssNrProfiles::Store g_profiles;

// What one holds: the settings above, and what goes with them. What belongs to the game whatever is set stays out, as the exposure,
// and so does what is no setting of DLSS 5: keys, frame generation, the language.
template <typename Visit> static void VisitSlot(Config& c, Visit&& visit)
{
    VisitProfile(c, [&](const char* key, auto& setting)
                 {
                     // Of frame generation, though they are found among the others.
                     if (std::string_view(key) != "FGSync" && !std::string_view(key).starts_with("Speckle"))
                         visit(key, setting);
                 });
    visit("MaxPace", c.DlssNrMaxPace);
    visit("CalibratePasses", c.DlssNrCalibratePasses);
    visit("CalibrateScale", c.DlssNrCalibrateScale);
    visit("CalibrateFirst", c.DlssNrCalibrateFirst);
    visit("CalibratedFor", c.DlssNrCalibratedFor);
    visit("SpreadPasses", c.DlssNrSpreadPasses);
    visit("FollowFirstPass", c.DlssNrFollowFirstPass);
    visit("FillNewScenery", c.DlssNrFillNewScenery);
    visit("CleanTurns", c.DlssNrCleanTurns);
    visit("SteadyLight", c.DlssNrSteadyLight);
    visit("HoldColours", c.DlssNrHoldColours);
    visit("RegionMask", c.DlssNrRegionMask);
    visit("RegionMaskDistance", c.DlssNrRegionMaskDistance);
    visit("RegionMaskSoftness", c.DlssNrRegionMaskSoftness);
    visit("RegionMaskStrength", c.DlssNrRegionMaskStrength);
    visit("RegionMaskIgnoreFloor", c.DlssNrRegionMaskIgnoreFloor);
}

// 0 to 3.
static int ProfileInUse(Config* config) { return std::clamp(config->DlssNrProfile.value_or_default(), 1, DlssNrProfiles::kSlots) - 1; }

// The user's own values, not what Auto is running at the moment.
static DlssNrProfiles::Profile ProfileNow(Config* config)
{
    DlssNrProfiles::Profile p;
    VisitSlot(*config, [&](const char* key, auto& setting) { p.values.emplace_back(key, ProfileText(setting.value_for_config())); });

    const auto live = GetAutoStatus();
    const int pace = PaceIndex(config);
    SYSTEMTIME t {};
    GetLocalTime(&t);
    p.said = { { "passes", std::to_string(config->DlssNrPasses.value_or_default()) },
               { "pace", std::to_string(pace < 0 ? 0 : (int) kPaces[pace]) },
               { "auto", config->DlssNrAuto.value_or_default() ? "1" : "0" },
               { "size", std::to_string((int) lroundf(config->DlssNrWorkingScale.value_or_default() * 100.0f)) },
               { "style", std::to_string(std::min(config->DlssNrStyle.value_or_default(), 2u)) },
               { "fps", std::to_string(live.frames.valid ? (int) lround(live.frames.fps) : 0) },
               { "date", std::format("{:04}-{:02}-{:02} {:02}:{:02}", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute) } };
    return p;
}

// Called before anything is done with them. What is set when there is none yet is the first one.
static std::filesystem::path ProfilesFolder(Config* config) { return config->IniPath().parent_path() / L"DLSS5-Profiles"; }

static void ProfilesOpen(Config* config)
{
    static std::atomic<bool> opened { false };

    if (opened)
        return;

    const auto now = ProfileNow(config); // not under the lock: it asks Auto
    std::lock_guard<std::mutex> lock(g_profilesMutex);

    if (g_profiles.Opened())
        return;

    g_profiles.Open(ProfilesFolder(config));
    opened = true;

    for (int i = 0; i < DlssNrProfiles::kSlots; ++i)
        if (g_profiles.At(i).Used())
            return;

    g_profiles.Save(ProfileInUse(config), now, false);
}

// What has just been written to the ini by itself, as Calibrate does, is what the profile in use holds from now on.
void ProfileKeeps(Config* config)
{
    ProfilesOpen(config);
    const int slot = ProfileInUse(config);
    const auto now = ProfileNow(config);
    std::lock_guard<std::mutex> lock(g_profilesMutex);

    if (!g_profiles.Save(slot, now, false))
        LOG_WARN("DLSS-NR: profile {} could not be written", slot + 1);
}

static void ProfilePut(Config* config, const DlssNrProfiles::Profile& p)
{
    // Auto first hands back what it borrowed, or it would later restore the settings of before the profile.
    DlssNr::StopAuto(config);

    VisitSlot(*config,
              [&](const char* key, auto& setting)
              {
                  const auto* text = DlssNrProfiles::Profile::Find(p.values, key);

                  if (text == nullptr)
                      return;

                  auto value = setting.value_for_config();

                  if (ProfileValue(*text, value))
                      setting = value;
              });

    DlssNr::RequestSettleReset();
}

static std::string ProfileDate(const std::string& date)
{
    if (date.size() != 16)
        return "";

    SYSTEMTIME t {};
    GetLocalTime(&t);
    const auto day = [](const SYSTEMTIME& of) { return std::format("{:04}-{:02}-{:02}", of.wYear, of.wMonth, of.wDay); };
    FILETIME f {};
    SYSTEMTIME before {};
    SystemTimeToFileTime(&t, &f);
    ULARGE_INTEGER n { { f.dwLowDateTime, f.dwHighDateTime } };
    n.QuadPart -= 24ull * 3600ull * 10000000ull;
    f = { n.LowPart, n.HighPart };
    FileTimeToSystemTime(&f, &before);
    const std::string on = date.substr(0, 10), hour = date.substr(11);

    if (on == day(t))
        return std::string(Lang::T("today")) + " " + hour;

    if (on == day(before))
        return std::string(Lang::T("yesterday")) + " " + hour;

    return on + " " + hour;
}

static std::string ProfileSaid(const DlssNrProfiles::Profile& p, bool dated = true)
{
    if (!p.Used())
        return Lang::T("(empty)");

    const auto number = [&](const char* key) { const auto s = p.Said(key); int v = 0; std::from_chars(s.data(), s.data() + s.size(), v); return v; };
    static const char* const kStyles[] = { "Default", "Natural", "Cinematic" };
    const int pace = number("pace"), fps = number("fps");
    std::string s = PassesText(number("passes"));
    s += number("auto") != 0 ? std::string(" · ") + Lang::T("Speed by itself") : pace > 0 ? std::format(" · x{}", pace) : std::string(" · ") + Lang::T("custom");
    s += std::format(" · {}% · {}", number("size"), Lang::T(kStyles[std::clamp(number("style"), 0, 2)]));

    if (fps > 0)
        s += std::format(" · {} fps", fps);

    if (const auto date = dated ? ProfileDate(p.Said("date")) : std::string(); !date.empty())
        s += " · " + date;

    return s;
}

// A sentence with the name of one in it.
static std::string ProfileWords(const char* words, const std::string& name)
{
    char text[256];
    snprintf(text, sizeof(text), Lang::T(words), name.c_str());
    return text;
}

static std::string ProfileName(int slot) { return std::format("{} {}", Lang::T("Profile"), slot + 1); }

// The settings are tried, one after the other: they are nobody's.
static bool ProfilesWait() { return GetCosts().measuring || LabLooking(); }

enum class ProfileWants { Nothing, Save, Load };
static ProfileWants g_profileWants = ProfileWants::Nothing;

void AskToSave()
{
    g_profileWants = ProfileWants::Save;
}

static bool ProfileChanged(Config* config)
{
    std::lock_guard<std::mutex> lock(g_profilesMutex);
    const auto& p = g_profiles.At(ProfileInUse(config));

    if (!p.Used())
        return true;

    bool changed = false;
    VisitSlot(*config,
              [&](const char* key, auto& setting)
              {
                  // What Calibrate is to do next follows the others by itself. Neither is it another setting to say what is so anyway.
                  const auto* kept = DlssNrProfiles::Profile::Find(p.values, key);

                  if (kept == nullptr || std::string_view(key).starts_with("Calibrate"))
                      return;

                  const auto usual = ProfileText(std::optional(setting.default_value())), now = ProfileText(setting.value_for_config());
                  changed = changed || (*kept == "auto" ? usual : *kept) != (now == "auto" ? usual : now);
              });
    return changed;
}

// After the button that saves.
void CallsForSave()
{
    Config* config = Config::Instance();
    static double looked = -1.0;
    static bool changed = false;

    // A few times a second: it is a hundred settings.
    if (const double now = ImGui::GetTime(); now - looked > 0.3 || now < looked)
    {
        looked = now, changed = false;

        if (config->DlssNrEnabled.value_or_default() && !ProfilesWait())
            ProfilesOpen(config), changed = ProfileChanged(config);
    }

    if (changed)
        CallsFor(Next::Save);
}

// At the top of the tab: which one is in use, and the way to the others.
static void SectionProfile(Config* config)
{
    const bool waits = ProfilesWait();

    if (!waits)
        ProfilesOpen(config);

    ImGui::BeginDisabled(waits);

    if (ImGui::Button("Load a profile"))
        g_profileWants = ProfileWants::Load;

    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(ProfileName(ProfileInUse(config)).c_str());

    // Looked at a few times a second: it is a hundred settings.
    static double looked = -1.0;
    static bool changed = false;

    if (const double now = ImGui::GetTime(); !waits && (now - looked > 0.3 || now < looked))
        looked = now, changed = ProfileChanged(config);

    if (changed && !waits)
    {
        ImGui::SameLine();
        ImGui::TextDisabled("%s", Lang::T("changed since, not saved"));
    }

    HelpMarker("Four sets of DLSS 5 settings for this game. \"Save Settings\" asks which one to save to.\n"
               "Frame generation, the keys and the language are the same for all of them.\n"
               "Calibrate and the help with the style save to the one in use.");
    WhyGrey(waits ? "Wait for the test to end." : nullptr);
}

// The window of the four: which one to save to, or which one to take.
void ProfileWindow(Config* config)
{
    enum class At { List, Replace, Empty, Unsaved };
    static At at = At::List;
    static bool saves = true;
    static int slot = 0;    // the one that is asked about
    static std::string note; // what went wrong, or what was done
    static bool focus = false;
    static int useBefore = 1; // the one in use before the last save, for when that is taken back
    const auto toast = [](const std::string& what, const std::string& of)
    {
        ImGuiToast t { ImGuiToastType::Info, 2500 };
        t.setTitle(what.c_str());
        t.setContent(of.c_str());
        ImGui::InsertNotification(t);
    };

    // Nothing to ask: who never used DLSS 5 has no profiles, and with it off only something else can have been changed.
    const auto plain = [&]
    {
        std::error_code error;
        return !config->DlssNrEnabled.value_or_default() && (!std::filesystem::exists(ProfilesFolder(config), error) || (ProfilesOpen(config), !ProfileChanged(config)));
    };

    if (g_profileWants != ProfileWants::Nothing && (ProfilesWait() || (g_profileWants == ProfileWants::Save && plain())))
    {
        // While they are tried out it is saved as it always was.
        if (g_profileWants == ProfileWants::Save && config->SaveIni())
            toast(Lang::T("Saved"), "OptiScaler.ini");

        g_profileWants = ProfileWants::Nothing;
    }

    if (g_profileWants != ProfileWants::Nothing)
    {
        ProfilesOpen(config);
        saves = g_profileWants == ProfileWants::Save;
        g_profileWants = ProfileWants::Nothing;
        at = At::List, slot = ProfileInUse(config), note.clear(), focus = true;
        ImGui::OpenPopup("##profiles");
    }

    const float em = ImGui::GetFontSize();
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(std::min(em * 40.0f, ImGui::GetMainViewport()->Size.x * 0.9f), 0.0f));

    if (!ImGui::BeginPopupModal("##profiles", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings))
        return;

    const bool opens = ImGui::IsWindowAppearing();
    const ImVec2 wide(-1.0f, 0.0f);
    const auto title = [&](const std::string& text)
    {
        ImGui::PushFontSize(em * 1.25f);
        ImGui::TextWrapped("%s", text.c_str());
        ImGui::PopFontSize();
        ImGui::Spacing();
    };
    bool closes = false;
    const auto save = [&](int to)
    {
        const auto now = ProfileNow(config);
        const int was = config->DlssNrProfile.value_or_default();
        config->DlssNrProfile = to + 1;
        const bool ini = config->SaveIni();
        bool kept = false;
        {
            std::lock_guard<std::mutex> lock(g_profilesMutex);
            kept = g_profiles.Save(to, now, true);
        }

        if (kept)
            useBefore = was;
        else
            config->DlssNrProfile = was;

        LOG_INFO("DLSS-NR: saved to profile {}: {}, ini {}", to + 1, kept, ini);
        at = At::List, focus = true;

        if (kept && ini)
            closes = true, toast(Lang::T("Saved"), ProfileName(to));
        else
            note = Lang::T("The profile could not be written.");
    };
    const auto load = [&](int from)
    {
        DlssNrProfiles::Profile p;
        {
            std::lock_guard<std::mutex> lock(g_profilesMutex);
            p = g_profiles.At(from);
        }

        ProfilePut(config, p);
        config->DlssNrProfile = from + 1;
        config->SaveIni();
        LOG_INFO("DLSS-NR: profile {} is on", from + 1);
        closes = true, toast(ProfileName(from), ProfileSaid(p, false));
    };
    // Both of them, one under the other.
    const auto beside = [&](const char* first, const std::string& one, const char* second, const std::string& other)
    {
        ImGui::TextDisabled("%s", Lang::T(first));
        ImGui::TextWrapped("%s", one.c_str());
        ImGui::TextDisabled("%s", Lang::T(second));
        ImGui::TextWrapped("%s", other.c_str());
        ImGui::Spacing();
    };
    const auto here = [&] { if (focus) ImGui::SetItemDefaultFocus(), ImGui::SetKeyboardFocusHere(-1), focus = false; };

    std::string said[DlssNrProfiles::kSlots];
    bool used[DlssNrProfiles::kSlots] {};
    int undo = -1;
    bool undoEmpties = false;
    {
        std::lock_guard<std::mutex> lock(g_profilesMutex);

        for (int i = 0; i < DlssNrProfiles::kSlots; ++i)
            said[i] = ProfileSaid(g_profiles.At(i)), used[i] = g_profiles.At(i).Used();

        undo = g_profiles.UndoSlot(), undoEmpties = g_profiles.UndoEmpties();
    }

    const int inUse = ProfileInUse(config);
    const bool back = !opens && (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false));

    if (at == At::List)
    {
        title(Lang::T(saves ? "Save to which profile?" : "Load which profile?"));

        if (saves)
        {
            ImGui::TextDisabled("%s", Lang::T("What is set now:"));
            ImGui::TextWrapped("%s", ProfileSaid(ProfileNow(config), false).c_str());
            ImGui::Spacing();
        }

        const float side = ImGui::CalcTextSize(Lang::T("Empty it")).x + ImGui::GetStyle().FramePadding.x * 2.0f;

        for (int i = 0; i < DlssNrProfiles::kSlots; ++i)
        {
            ImGui::PushID(i);
            const bool dead = !saves && !used[i];
            ImGui::BeginDisabled(dead);
            ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0.0f, 0.5f));
            const std::string text = std::format("      {}     {}##slot", ProfileName(i), said[i]);

            if (ImGui::Button(text.c_str(), ImVec2(ImGui::GetContentRegionAvail().x - side - ImGui::GetStyle().ItemSpacing.x, 0.0f)))
            {
                slot = i, note.clear();

                if (saves && (i == inUse || !used[i]))
                    save(i);
                else if (saves)
                    at = At::Replace, focus = true;
                else if (ProfileChanged(config))
                    at = At::Unsaved, focus = true;
                else
                    load(i);
            }

            const bool on = ImGui::IsItemFocused();

            // The one in use. A letter for it is not in the menu's font.
            if (i == inUse)
            {
                const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
                ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(a.x + em * 0.75f, (a.y + b.y) * 0.5f), em * 0.22f, IM_COL32(110, 220, 120, 255));
            }

            if (i == slot && !dead)
                here();

            ImGui::PopStyleVar();
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::BeginDisabled(!used[i]);

            if ((ImGui::Button("Empty it", ImVec2(side, 0.0f)) || (on && PadMenu::PressedY())) && used[i])
                slot = i, at = At::Empty, focus = true, note.clear();

            ImGui::EndDisabled();
            ImGui::PopID();
        }

        ImGui::Spacing();

        if (undo >= 0 && ImGui::Button((ProfileWords(undoEmpties ? "Undo: %s empty again" : "Undo: %s as it was before", ProfileName(undo)) + "##undo").c_str(), wide))
        {
            bool did = false;
            {
                std::lock_guard<std::mutex> lock(g_profilesMutex);
                did = g_profiles.Undo();
            }

            // Saved to it by mistake: then the one of before is in use again.
            if (did && undo == inUse && useBefore != inUse + 1)
                config->DlssNrProfile = useBefore, config->SaveIni();

            note = Lang::T(did ? "It is back. What is set now has not changed." : "The profile could not be written.");
            slot = ProfileInUse(config), focus = true;
        }

        if (ImGui::Button("Close", wide) || back)
            closes = true;

        if (!note.empty())
            ImGui::TextWrapped("%s", note.c_str());
    }
    else if (at == At::Replace)
    {
        title(ProfileWords("Replace %s?", ProfileName(slot)));
        beside("In it now:", said[slot], "In its place:", ProfileSaid(ProfileNow(config), false));

        if (ImGui::Button("Replace it", wide))
            save(slot);

        if (ImGui::Button("No", wide) || back)
            at = At::List, focus = true;
        else
            here();
    }
    else if (at == At::Empty)
    {
        title(ProfileWords("Empty %s?", ProfileName(slot)));
        ImGui::TextWrapped("%s", said[slot].c_str());
        ImGui::Spacing();

        if (ImGui::Button("Empty it", wide))
        {
            std::lock_guard<std::mutex> lock(g_profilesMutex);
            note = Lang::T(g_profiles.Empty(slot) ? "It is empty. What is set now has not changed." : "The profile could not be written.");
            at = At::List, focus = true;

            if (!saves)
                slot = inUse;
        }

        if (ImGui::Button("No", wide) || back)
            at = At::List, focus = true;
        else if (at == At::Empty)
            here();
    }
    else
    {
        title(Lang::T("What you changed is not saved"));
        beside("What is set now:", ProfileSaid(ProfileNow(config), false), "To load:", said[slot]);

        if (ImGui::Button((ProfileWords("Save to %s first, then load", ProfileName(inUse)) + "##first").c_str(), wide))
        {
            const int to = slot;
            closes = false;
            save(inUse);

            if (closes)
                load(to);
        }

        here();

        if (ImGui::Button("Load without saving", wide))
            load(slot);

        if (ImGui::Button("Cancel", wide) || back)
            at = At::List, focus = true;
    }

    if (closes)
        at = At::List, ImGui::CloseCurrentPopup();

    ImGui::EndPopup();
}

// Everything needed to understand how DLSS 5 runs here, as text to paste somewhere.
static std::string ReportText(Config* config)
{
    const auto now = DlssNr::GetAutoStatus();
    const auto live = DlssNr::GetLiveStats();
    const auto& state = State::Instance();
    std::string text;

    auto line = [&](const char* format, auto... args)
    {
        char buffer[256];
        snprintf(buffer, sizeof(buffer), format, args...);
        text += buffer;
        text += "\n";
    };

    static const char* kStyles[] = { "default", "natural", "cinematic" };
    line("DLSS 5 report - %s (%s)", state.gameName.empty() ? "?" : state.gameName.c_str(), state.gameExe.c_str());
    line("OptiScaler %s", BuildInfo::ProductVersion());
    line("GPU: %s, load %.0f%%, video memory %.1f / %.1f GB", now.gpuName.empty() ? "?" : now.gpuName.c_str(),
         now.load, now.memory.usedGb, now.memory.totalGb);

    if (now.frames.valid)
        line("Frames: %.1f fps rendered, %s, long %.1f ms, short %.1f ms", now.frames.fps,
             EvennessText(now.frames, now.load).c_str(), now.frames.slowMs, now.frames.fastMs);
    else
        line("Frames: not measured");

    line("Model: %ux%u, %u pass(es), resolution %.0f%%, style %s, %s the upscaler", live.modelWidth, live.modelHeight,
         live.passes, config->DlssNrWorkingScale.value_or_default() * 100.0f, kStyles[std::min(live.style, 2u)],
         live.preSr ? "before" : "after");
    static const char* kPresets[] = { "default", "1", "2" };
    const auto presetSet = config->DlssNrPreset.value_or_default();
    line("Model file: %s, preset %s", DlssNr::ModelFile::Describe().c_str(), presetSet < 3 ? kPresets[presetSet] : "?");
    line("From the game: depth %ux%u, motion %ux%u", now.guide[0], now.guide[1], now.motion[0], now.motion[1]);

    if (const int fix = DlssNr::DepthFix(); fix != 0)
        line("Depth direction: put right, it is %s", fix == 1 ? "reversed" : "not reversed");

    if (const auto up = DlssNr::uprightStatus.load(); up != DlssNr::UprightStatus::None)
        line("Vulkan bridge, picture turned the right way up: %s",
             up == DlssNr::UprightStatus::On ? "yes" : up == DlssNr::UprightStatus::Off ? "no" : "not possible");
    line("Cost on the GPU: %.2f ms average, %.2f ms with the model, %.2f ms without%s", live.nrMs, now.modelFrameMs,
         now.otherFrameMs, now.otherFrameOld ? " (from earlier: every frame has a pass now)" : "");
    if (now.spread && now.middlePassMs > 0.0)
        line("Passes spread over 3 frames: %.2f ms, %.2f ms, %.2f ms", now.firstPassMs, now.middlePassMs, now.secondPassMs);
    else if (now.spread)
        line("Passes spread over 2 frames: first %.2f ms, second %.2f ms", now.firstPassMs, now.secondPassMs);
    else if (config->DlssNrSpreadPasses.value_or_default())
        line("Passes spread: not at work");

    if (now.spread && now.firstSmall[0] != 0)
        line("First pass: %ux%u", now.firstSmall[0], now.firstSmall[1]);
    else if (config->DlssNrFirstPassSmall.value_or_default())
        line("Smaller first pass: asked for, not at work");

    if (const auto shared = DlssNr::GetShareStatus(); shared.wanted)
        line("Shared between passes: level %d, %s (%s)", config->DlssNrSharePasses.value_or_default(),
             shared.refused ? "not possible" : shared.working ? "at work" : "not at work", shared.text.c_str());

    if (const auto cut = DlssNr::GetCutStatus(); cut.wanted)
        line("Passes cut in two: %s%s", cut.refused ? "not possible" : cut.working ? "at work, " : "not at work", cut.text.c_str());

    line("Speed: set %g, real %.2f, Auto %s (max load %.0f%%, max x%.0f)",
         config->DlssNrCacheEnabled.value_or_default() ? std::max(config->DlssNrPace.value_or_default(), 1.0f) : 1.0f,
         now.frames.pace, config->DlssNrAuto.value_or_default() ? "on" : "off",
         config->DlssNrAutoMaxLoad.value_or_default(), (double) DlssNrAuto::Controller::kMost);
    line("Trails <> Stability: %d, model history %u", TrailStepNow(config),
         config->DlssNrCacheModelHistory.value_or_default());
    line("Clean outlines: %.0f%%, speckle cleanup %s", config->DlssNrCleanOutlines.value_or_default() * 100.0f,
         config->FGSpeckleCleanup.value_or_default() ? "on" : "off");

    line("Outline detection: %.0f%%, fill new scenery %s, follow the first pass %s",
         config->DlssNrOutlineDetection.value_or_default() * 100.0f,
         config->DlssNrFillNewScenery.value_or_default() ? "on" : "off",
         config->DlssNrFollowFirstPass.value_or_default() ? "on" : "off");
    line("Clean turns %s, far scenery as one %.2f", config->DlssNrCleanTurns.value_or_default() ? "on" : "off",
         config->DlssNrCacheFarMerge.value_or_default());

    if (config->DlssNrPeriphery.value_or_default())
        line("Periphery: centre %.2f x %.2f, coverage %.2f x %.2f, edge %.2f x %.2f",
             config->DlssNrPeripheryCenter.value_or_default(), config->DlssNrPeripheryCenterY.value_or_default(),
             config->DlssNrCoverage.value_or_default(), config->DlssNrCoverageY.value_or_default(),
             config->DlssNrEdgeQuality.value_or_default(), config->DlssNrEdgeQualityY.value_or_default());
    else
        line("Periphery: off");

    if (DlssNrEffects::edgeWidth != 1.0f || DlssNrEffects::reach != 1.0f || DlssNrEffects::edgeDetail != 1.0f)
        line("Test sliders: edge width %.2f, light reach %.2f, edge detail %.2f", DlssNrEffects::edgeWidth.load(),
             DlssNrEffects::reach.load(), DlssNrEffects::edgeDetail.load());

    if (DlssNrEffects::gpuClock.wanted)
        line("Cost of the effects, ms a frame: outlines %.2f, fill %.2f, turns %.2f, spread %.2f, smoothing %.2f",
             DlssNrEffects::gpuClock.ms[DlssNrEffects::Cost_Outline].load(), DlssNrEffects::gpuClock.ms[DlssNrEffects::Cost_Fill].load(),
             DlssNrEffects::gpuClock.ms[DlssNrEffects::Cost_Turn].load(), DlssNrEffects::gpuClock.ms[DlssNrEffects::Cost_Spread].load(),
             DlssNrEffects::gpuClock.ms[DlssNrEffects::Cost_Smooth].load());

    if (DlssNrEffects::gpuClock.wanted)
        line("Cost of the rest, ms a frame: first pass followed %.2f, light and turns together %.2f, carry %.2f, apply %.2f",
             DlssNrEffects::gpuClock.ms[DlssNrEffects::Cost_Listen].load(),
             DlssNrEffects::gpuClock.ms[DlssNrEffects::Cost_Light].load(), DlssNrEffects::gpuClock.ms[DlssNrEffects::Cost_Carry].load(),
             DlssNrEffects::gpuClock.ms[DlssNrEffects::Cost_Apply].load());

    // And step by step, the dearest first: what to work on next.
    if (DlssNrEffects::gpuClock.wanted)
    {
        if (const std::string all = DlssNrEffects::Clock::Words(DlssNrEffects::gpuClock.steps); !all.empty())
            text += "Step by step, ms a frame: " + all + "\n";

        if (DlssNrEffects::gpuClock.framesAlone > 0)
            text += "Each step by itself, when last measured: " + DlssNrEffects::Clock::Words(DlssNrEffects::gpuClock.stepsAlone) + "\n";
    }

    if (const auto costs = DlssNr::GetCosts(); costs.valid)
    {
        line("Longest frame: about %.1f ms (game %.1f, DLSS 5 %.1f), it may take %.1f", costs.game + costs.longest, costs.game, costs.longest,
             costs.budget);

        if (!costs.change.empty())
            line("Last change: %s", costs.change.c_str());

        text += DlssNrCosts::Table(costs.rows, costs.yours, costs.advice);
    }

    if (!DlssNrEffects::followLight)
        line("Moving light corrections: off");

    if (const auto white = DlssNr::GameWhite(); white.game > 0.0f)
        line("White point: %.5f, the game's exposure alone gives %.5f", white.used, white.game);

    line("Test A to D: %.2f %.2f %.2f %.2f", DlssNrEffects::test[0].load(), DlssNrEffects::test[1].load(),
         DlssNrEffects::test[2].load(), DlssNrEffects::test[3].load());

    if (const auto note = DlssNrEffects::Note(); !note.empty())
        line("Effects: %s", note.c_str());

    if (const auto trace = DlssNr::GpuTrace::Last(); !trace.empty())
        text += "\n" + trace;

    if (const auto last = DlssNr::LastRun(); !last.empty())
        text += "\n" + last;

    return text;
}

static void SectionReport(Config* config)
{
    DlssNr::ModelFile::Start(); // read once, on a thread of its own, for the report

    static double copiedAt = -10.0;

    if (ImGui::SmallButton("Copy report"))
    {
        ImGui::SetClipboardText(ReportText(config).c_str());
        copiedAt = ImGui::GetTime();
    }

    HelpMarker("Copies this game's DLSS 5 settings and measurements as text, to paste in a message."
               "\nAfter a crash, start the game again and copy it: what happened last is in there.");

    if (ImGui::GetTime() - copiedAt < 3.0)
    {
        ImGui::SameLine();
        ImGui::TextDisabled("Copied.");
    }
}

// ---- The area of a film, drawn over the game with the mouse while the menu is open ---------------------------------------

static bool g_filmPicking = false;

static void DrawFilmPicker(Config* config)
{
    if (!g_filmPicking)
        return;

    const ImGuiViewport* vp = ImGui::GetMainViewport();
    static ImVec2 from;
    static bool dragging = false;
    ImGui::SetNextWindowPos(vp->Pos);
    ImGui::SetNextWindowSize(vp->Size);
    ImGui::SetNextWindowFocus();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));

    if (ImGui::Begin("DlssNrFilmPicker", nullptr,
                     ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                         ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoNav))
    {
        ImGui::InvisibleButton("##area", vp->Size);
        const ImVec2 mouse = ImGui::GetIO().MousePos;
        ImDrawList* draw = ImGui::GetWindowDrawList();
        const ImVec2 last(vp->Pos.x + vp->Size.x, vp->Pos.y + vp->Size.y);

        if (ImGui::IsItemActivated())
        {
            from = mouse;
            dragging = true;
        }

        if (dragging)
        {
            const ImVec2 a(std::clamp(std::min(from.x, mouse.x), vp->Pos.x, last.x),
                           std::clamp(std::min(from.y, mouse.y), vp->Pos.y, last.y));
            const ImVec2 b(std::clamp(std::max(from.x, mouse.x), vp->Pos.x, last.x),
                           std::clamp(std::max(from.y, mouse.y), vp->Pos.y, last.y));
            const ImU32 dark = IM_COL32(0, 0, 0, 130);
            draw->AddRectFilled(vp->Pos, ImVec2(last.x, a.y), dark);
            draw->AddRectFilled(ImVec2(vp->Pos.x, b.y), last, dark);
            draw->AddRectFilled(ImVec2(vp->Pos.x, a.y), ImVec2(a.x, b.y), dark);
            draw->AddRectFilled(ImVec2(b.x, a.y), ImVec2(last.x, b.y), dark);
            draw->AddRect(a, b, IM_COL32(80, 220, 120, 255), 0.0f, 0, 2.0f);

            if (!ImGui::IsMouseDown(ImGuiMouseButton_Left))
            {
                dragging = false;
                const float w = (b.x - a.x) / vp->Size.x, h = (b.y - a.y) / vp->Size.y;

                // A click by mistake is not an area.
                if (w >= 0.03f && h >= 0.03f)
                {
                    config->DlssNrFilmX = (a.x - vp->Pos.x) / vp->Size.x;
                    config->DlssNrFilmY = (a.y - vp->Pos.y) / vp->Size.y;
                    config->DlssNrFilmWidth = w;
                    config->DlssNrFilmHeight = h;
                    g_filmPicking = false;
                }
            }
        }
        else
            draw->AddRectFilled(vp->Pos, last, IM_COL32(0, 0, 0, 130));

        const char* text = "Drag a rectangle around what is to be filmed. Right click: leave it as it was.";
        const ImVec2 size = ImGui::CalcTextSize(text);
        const ImVec2 at(vp->Pos.x + (vp->Size.x - size.x) * 0.5f, vp->Pos.y + vp->Size.y * 0.04f);
        draw->AddRectFilled(ImVec2(at.x - 12.0f, at.y - 8.0f), ImVec2(at.x + size.x + 12.0f, at.y + size.y + 8.0f),
                            IM_COL32(0, 0, 0, 200), 6.0f);
        draw->AddText(at, IM_COL32(255, 255, 255, 255), text);

        if (ImGui::IsMouseClicked(ImGuiMouseButton_Right))
        {
            dragging = false;
            g_filmPicking = false;
        }
    }

    ImGui::End();
    ImGui::PopStyleVar();
}

void FilmNow(Config* config)
{
    Stages_Vk::Ask(); // Vulkan only: nobody else looks
    ToggleFilm(ReportText(config));
}

static float ComboWide(const char* const* items, int count)
{
    float wide = 0.0f;

    for (int i = 0; i < count; ++i)
        wide = std::max(wide, ImGui::CalcTextSize(Lang::T(items[i])).x);

    return wide + ImGui::GetFrameHeight() + ImGui::GetStyle().FramePadding.x * 3.0f;
}

// As wide as what is written in it, in any language: a slider cuts what does not fit.
static float SliderWide(const char* format, int most)
{
    char text[128];
    snprintf(text, sizeof(text), Lang::T(format), most);
    return ImGui::CalcTextSize(text).x + ImGui::GetFontSize() * 3.0f;
}

static void SectionFilm(Config* config)
{
    const auto film = DlssNr::GetFilmStatus();
    char keyName[16];
    const int key = config->DlssNrFilmKey.value_or_default();
    snprintf(keyName, sizeof(keyName), key >= VK_F1 && key <= VK_F24 ? "F%d" : "its key", key - VK_F1 + 1);

    ImGui::TextUnformatted("Film what I see:");
    ImGui::SameLine();

    if (ImGui::SmallButton("Choose the area"))
        g_filmPicking = true;

    ImGui::SameLine();

    if (ImGui::SmallButton("Whole screen"))
    {
        config->DlssNrFilmX = 0.0f, config->DlssNrFilmY = 0.0f;
        config->DlssNrFilmWidth = 1.0f, config->DlssNrFilmHeight = 1.0f;
    }

    HelpMarker("For a defect you see: films the area at its full size, at the speed of the game and with"
               "\nyour settings, beside the picture DLSS 5 was given on the same frame. Close the menu and press the key: a"
               "\nsound when it begins. The key again ends it sooner. Another sound when it is saved, in dlssnr-recordings."
               "\nA smaller area makes a longer film, of up to 1.5 GB of memory and some hundreds of MB on the disk.");

    int seconds = std::clamp(config->DlssNrFilmSeconds.value_or_default(), 1, 15);
    ImGui::SetNextItemWidth(SliderWide("%d s at most", 15));

    if (ImGui::SliderInt("##filmseconds", &seconds, 1, 15, "%d s at most"))
        config->DlssNrFilmSeconds = seconds;

    ImGui::SameLine();
    const ImVec2 screen = ImGui::GetMainViewport()->Size;
    const double longest = DlssNr::FilmLongest((unsigned int) screen.x, (unsigned int) screen.y, film.fps);

    if (film.filming || film.waiting)
        ImGui::TextDisabled("Filming...");
    else if (film.saving)
        ImGui::TextDisabled("Saving the last one...");
    else if (longest < seconds)
        ImGui::TextDisabled("%s starts it. This area: %.1f s.", keyName, longest);
    else
        ImGui::TextDisabled("%s starts it.", keyName);
}

// While DLSS 5 is being tuned: what a defect is tracked down with. First what one is asked for, then the rest, folded away.
static void SectionTest(Config* config)
{
    if (!ImGui::TreeNodeEx("Test tools", ImGuiTreeNodeFlags_DefaultOpen))
        return;

    const auto now = DlssNr::GetRecordingStatus();
    const bool can = config->DlssNrEnabled.value_or_default() && config->DlssNrCacheEnabled.value_or_default();
    static int delay = 6;
    static int frames = 3; // 3: a whole cycle
    static bool onMotion = false;
    DlssNrEffects::gpuClock.wanted = true;

    ImGui::SeparatorText("A defect in the picture");
    SectionFilm(config);
    ImGui::SeparatorText("The game stutters");

    // How even the frames are, over some minutes of play, and what goes on at every hitch.
    {
        const auto smooth = DlssNr::GetSmoothStatus();
        int minutes = std::clamp(config->DlssNrSmoothMinutes.value_or_default(), 1, 30);

        if (smooth.waiting || smooth.running)
        {
            if (ImGui::Button("Stop measuring"))
                DlssNr::StopSmooth();

            ImGui::SameLine();
            ImGui::TextDisabled(smooth.waiting ? "Starts in %.0f s: close the menu." : "%.0f s left: play as usual.", ceil(smooth.seconds));
        }
        else
        {
            ImGui::BeginDisabled(smooth.writing);

            if (ImGui::Button("Measure smoothness"))
                DlssNr::StartSmooth(6.0, minutes, ReportText(config));

            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::SetNextItemWidth(SliderWide("for %d min", 15));

            if (ImGui::SliderInt("##minutes", &minutes, 1, 15, "for %d min"))
                config->DlssNrSmoothMinutes = minutes;
        }

        HelpMarker("Looks at every frame while you play: how even they are, every hitch, how long, when, and what was going on"
                   "\nat that moment: Speed changing, a pass that took longer, our own code, the disk, the video memory. It"
                   "\nworks with DLSS 5 off too: measure once with and once without, at the same place, to compare."
                   "\nOne sound at the start, another at the end; the key below starts and stops it. Close the menu meanwhile."
                   "\nIt is saved in dlssnr-recordings, beside OptiScaler.");

        if (!smooth.text.empty() && ImGui::Button("Copy smoothness report"))
            ImGui::SetClipboardText(smooth.text.c_str());
    }

    if (ImGui::TreeNode("Other recordings"))
    {
        // Before the buttons, not after them: it is why they are grey.
        if (!can)
            ImGui::TextWrapped("%s", Lang::T("Only for a Speed above 1: these look at what is carried from one frame to the next, and at Speed 1 nothing is."));
        else if (now.running)
            ImGui::TextDisabled("Recording...");
        else if (now.forMotion)
            ImGui::TextDisabled("Waiting for the view to move: close the menu and turn.");
        else if (now.wait > 0.0)
            ImGui::TextDisabled("Starts in %.0f s: close the menu.", ceil(now.wait));
        else if (!now.said.empty())
            ImGui::TextDisabled("%s", now.said.c_str());

    ImGui::BeginDisabled(!can || now.running || now.wait > 0.0);

    if (ImGui::Button("Record a few frames"))
        DlssNr::StartRecording(delay, ReportText(config), frames < 4 ? 0u : (unsigned int) frames,
                               onMotion);

    ImGui::EndDisabled();
    HelpMarker("Records a few frames after a countdown: close the menu and move the view, or stand still."
               "\nOne sound when it starts, another when it is done. Each one gets its own folder in"
               "\ndlssnr-recordings, beside OptiScaler, with the settings: zip that folder and send it."
               "\nThe game stutters while it writes, and what every pass was given and made is in it.");

    ImGui::BeginDisabled(!can || now.running || now.wait > 0.0);
    ImGui::SameLine();

    if (ImGui::Button("Record a reference"))
        DlssNr::StartRecording(delay, ReportText(config), 0u, onMotion, true);

    ImGui::EndDisabled();
    HelpMarker("60 frames with DLSS 5 on every one of them, to try Speed 2, 3 and 4 against afterwards. Leave your settings"
               "\nas they are: it runs at Speed 1 by itself, with as many passes as you have set, then gives Speed back. The game"
               "\nis slow meanwhile, more so with 2 or 3 passes. Keep playing until the second sound."
               "\nThe same countdown and folder; the key below starts one at once, without the menu."
               "\nIt is written beside the game, in one file of 150 MB or so, and takes 0.5 GB of memory meanwhile.");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(SliderWide("after %d s", 15));
    ImGui::SliderInt("##delay", &delay, 2, 15, "after %d s");

    // Several of them without being asked, at the hard moments.
    if (const int hunted = DlssNr::HuntTaken(); hunted >= 0)
    {
        if (ImGui::Button("Stop hunting"))
            DlssNr::StopHunt();

        ImGui::SameLine();
        ImGui::TextDisabled("%d of %d so far: close the menu and play.", hunted, DlssNr::HuntMost());
    }
    else
    {
        ImGui::BeginDisabled(!can);

        if (ImGui::Button("Hunt for defects"))
            DlssNr::StartHunt(ReportText(config));

        ImGui::EndDisabled();
    }

    HelpMarker("Play as usual: at the moments that are hard to get right -- scenery uncovered at once, light that moves, a fast"
               "\nview -- it records a reference of 120 frames by itself, 8 of them at most and never two within 25 seconds."
               "\nEach shows for every Speed what goes wrong there. The game is slower for those four seconds or so. Sound at"
               "\nthe end. About 350 MB each in dlssnr-recordings, and 1 GB of memory while one is taken.");
    ImGui::Checkbox("Start when the view moves", &onMotion);
    HelpMarker("For what only shows while turning: after the countdown it waits for the view to move. Keep turning the"
               "\nsame way until the second sound.");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(std::max(SliderWide("%d frames", 12), SliderWide("whole cycle", 0)));
    ImGui::SliderInt("##frames", &frames, 3, 12, frames < 4 ? "whole cycle" : "%d frames");
    HelpMarker("How many frames it keeps. Whole cycle: from one run of the model to the next, whatever the Speed (4 frames at"
               "\nx3, 5 at x4, 9 at x8). Each one is about 100 MB on the disk at 1080p, before it is zipped.");
        ImGui::TreePop();
    }

    // For who writes the effects: they are there with the folder these are read from.
    static const bool writes = []
    {
        std::error_code error;
        return std::filesystem::exists(Util::DllPath().remove_filename() / "dlssnr-effects", error);
    }();

    if (writes && ImGui::TreeNode("For who writes the effects"))
    {
    bool follow = DlssNrEffects::followLight;

    if (ImGui::Checkbox("Moving light corrections", &follow))
        DlssNrEffects::followLight = follow;

    HelpMarker("Off: as v7.27, to compare the two while playing. Moving shadows and lamps, scenery that has just come into"
               "\nview, and the light while the view moves. Not saved: on again at the next start.");

    if (ImGui::Button("Reload effects"))
        DlssNrEffects::reloadWanted = true;

    HelpMarker("Reads the effects again from the folder dlssnr-effects, beside OptiScaler, without restarting the game."
               "\nThe picture stops for a few seconds. Without such a file the built in ones are used.");

    if (const auto note = DlssNrEffects::Note(); !note.empty())
        ImGui::TextWrapped("Effects: %s", note.c_str());

    // What our own effects cost, and the smoothing (Trails <> Stability).
    {
        using namespace DlssNrEffects;
        ImGui::TextDisabled("GPU, ms a frame: outlines %.2f, fill %.2f, turns %.2f,\nspread %.2f, smoothing %.2f, light %.2f, carry %.2f, apply %.2f",
                            gpuClock.ms[Cost_Outline].load(), gpuClock.ms[Cost_Fill].load(), gpuClock.ms[Cost_Turn].load(),
                            gpuClock.ms[Cost_Spread].load(), gpuClock.ms[Cost_Smooth].load(), gpuClock.ms[Cost_Light].load(),
                            gpuClock.ms[Cost_Carry].load(), gpuClock.ms[Cost_Apply].load());
    }

    auto slider = [](const char* label, std::atomic<float>& value, float most)
    {
        float v = value * 100.0f;

        if (ImGui::SliderFloat(label, &v, 0.0f, most, "%.0f%%"))
            value = v / 100.0f;
    };

    ImGui::TextDisabled("Clean outlines (not saved):");
    slider("Edge width", DlssNrEffects::edgeWidth, 300.0f);
    HelpMarker("The last pixels around a character, where the game's own picture takes over. Wider: less rim, softer.");
    slider("Light reach", DlssNrEffects::reach, 100.0f);
    HelpMarker("How far from the character its light is taken off. 100% is about 60 pixels at 1080p.");
    slider("Edge detail", DlssNrEffects::edgeDetail, 200.0f);
    HelpMarker("How sharp the scenery is in those last few pixels. Higher: sharper, but it shimmers more.");

    static const char* kTests[4] = { "Test A", "Test B", "Test C", "Test D" };
    ImGui::TextDisabled("For effects from a file (they do nothing otherwise):");

    for (int i = 0; i < 4; ++i)
        slider(kTests[i], DlssNrEffects::test[i], 100.0f);

    if (ImGui::SmallButton("Reset the sliders"))
    {
        for (auto& t : DlssNrEffects::test)
            t = 0.0f;

        DlssNrEffects::edgeWidth = 1.0f;
        DlssNrEffects::reach = 1.0f;
        DlssNrEffects::edgeDetail = 1.0f;
    }
        ImGui::TreePop();
    }

    ImGui::TreePop();
}

// Quick setup: a preset, where the model runs, its style, and how often it runs. Enough on its own.
static void SectionQuickSetup(Config* config)
{
    // Measured presets (Control, RTX 4070, 1440p, DLSS Balanced, rendered fps; vanilla 34 fps,
    // flicker 0.6%, added detail x1.11):
    //   Max quality  after the upscaler, full size, every frame      34 fps
    //   Quality      before the upscaler (pre-SR), every frame        47 fps, detail x1.12, 0.49%
    //   Balanced     after the upscaler, 67%, every other frame       48 fps, detail x1.12, 0.53%
    //   Performance  pre-SR, every other frame                        55 fps, detail x1.09, 0.58%
    // Where the model runs.
    int placement = config->DlssNrPreSr.value_or_default() ? 1 : 0;

    if (ImGui::RadioButton("After the upscaler", placement == 0))
        config->DlssNrPreSr = false;

    ImGui::SameLine();

    if (ImGui::RadioButton("Before the upscaler (pre-SR)", placement == 1))
        config->DlssNrPreSr = true;

    HelpMarker("Where in the frame the model runs."
               "\n\nAfter the upscaler (as OptiScaler ships it): on the finished, full-size frame."
               "\n\nBefore the upscaler (pre-SR): on the game's render-resolution colour, just before DLSS"
               "\nSuper Resolution reads it -- 1484x835 instead of 2560x1440 for DLSS Balanced at 1440p,"
               "\n2.9 times fewer pixels. The upscaler then upscales the enhanced frame, and its own"
               "\ntemporal accumulation steadies what the model adds. Model resolution and edge-aware"
               "\nenlargement do not apply: the render resolution is already reduced."
               "\n\nD3D12 games that go through DLSS Super Resolution. Switching rebuilds the model once.");

    if (placement == 1)
    {
        ScopedIndent reducedIndent {};
        bool reduced = config->DlssNrPreSrReduced.value_or_default();

        if (ImGui::Checkbox("Reduced model before the upscaler", &reduced))
            config->DlssNrPreSrReduced = reduced;

        HelpMarker("Runs the model at the model resolution below (with the edge-aware enlargement) on the"
                   "\nrender-resolution colour too, instead of at the whole of it. The frame the model"
                   "\nruns on costs less: with long intervals the game is faster and its frame times"
                   "\nsteadier. Off is the model at the whole render resolution, as before.");
    }

    // Speed is the two of them now, and what goes by itself beside it: only where a file from before has it otherwise.
    if (PaceIndex(config) < 0)
    {
        bool cacheOn = config->DlssNrCacheEnabled.value_or_default();

        if (ImGui::Checkbox("Reuse the model's edit between runs (edit cache)", &cacheOn))
            config->DlssNrCacheEnabled = cacheOn;

        HelpMarker("Runs the model only one frame in N and carries its edit onto the frames between."
                   "\n\nWhat is carried is what the model CHANGED -- a per-pixel ratio -- never the"
                   "\npicture: the game's own frame is rendered fresh every frame, grass and"
                   "\ncharacters included, and the edit is moved along the game's motion vectors and"
                   "\nchecked pixel by pixel (depth, colour) before it is laid on top."
                   "\n\nThe model's broad lighting and tone (the low band) is carried everywhere and"
                   "\nborrowed from neighbours where a pixel's own history fails. Its fine detail"
                   "\n(the high band) is kept only where the checks pass, and fades with age."
                   "\n\nOff is Neural Rendering exactly as before. Stands aside while Hold frame, Compare"
                   "\nor a Debug view is on. D3D12 only.");

        if (cacheOn)
        {
            ScopedIndent cacheIndent {};

            if (DlssNr::IsRunningVk())
            {
                ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f),
                                   "Does nothing with this upscaler: choose \"DLSS w/Dx12\" at the top of the menu.");
            }
            else
            {
                const auto st = DlssNr::GetCacheStatus();
                const unsigned long long total = st.refreshes + st.cached;

                // The counters run since the session began: show the share over about the last second instead.
                static unsigned long long seenRuns = 0, seenTotal = 0;
                static double recentShare = 0.0, seenAt = 0.0;
                const double now = ImGui::GetTime();

                if (total < seenTotal || now - seenAt > 1.0)
                {
                    if (total > seenTotal && now - seenAt < 3.0)
                        recentShare = 100.0 * (double) (st.refreshes - seenRuns) / (double) (total - seenTotal);
                    else if (total > 0)
                        recentShare = 100.0 * (double) st.refreshes / (double) total;

                    seenRuns = st.refreshes, seenTotal = total, seenAt = now;
                }

                if (total > 0)
                {
                    ImGui::TextColored(ImVec4(0.4f, 0.9f, 0.5f, 1.0f),
                                       "Model on %.0f%% of frames - %.2f ms average per frame",
                                       recentShare, st.averageMs);
                    ImGui::TextDisabled("Last run: %s. Revealed since: %.1f%% (last frame %.1f%%).",
                                        st.lastRefreshReason, 100.0f * st.cumulativeRejected,
                                        100.0f * st.lastRejected);
                }
                else
                {
                    ImGui::TextUnformatted("Waiting for the model to run.");
                }
            }

            const bool paced = config->DlssNrPace.value_or_default() > 1.0f;

            if (paced)
                ImGui::TextDisabled("How often the model runs is set by Speed, above.");

            bool adaptive = !paced && config->DlssNrCacheAdaptive.value_or_default();

            if (!paced && ImGui::Checkbox("Adapt to motion", &adaptive))
                config->DlssNrCacheAdaptive = adaptive;

            if (adaptive)
            {
                const auto st = DlssNr::GetCacheStatus();
                static const char* regimeNames[] = { "still -- model half as often",
                                                     "moving -- interval as set",
                                                     "fast motion -- model twice as often" };
                ImGui::SameLine();
                ImGui::TextDisabled("(%s)", regimeNames[std::clamp(st.regime, 0, 2)]);
            }

            if (!paced)
                HelpMarker("Changes how often the model runs with how much of the picture is changing, in"
                       "\nthree steady regimes rather than runs fired early at random moments (an uneven"
                       "\nrhythm flickers by itself):"
                       "\n\n  standing still  -- half as often (up to 1 frame in 8): nothing to redo"
                       "\n  moving          -- the interval set above"
                       "\n  fast motion     -- twice as often: more of each frame is new"
                       "\n\nA regime only changes once the motion has clearly left it, so the rhythm holds.");
        }
    }
}

// What moves is given back to the game, or not.
static void SectionSteady(Config* config)
{
    bool light = config->DlssNrSteadyLight.value_or_default();

    if (ImGui::Checkbox("Calm the shimmer at Speed 1", &light))
        config->DlssNrSteadyLight = light;

    HelpMarker("At Speed 1 DLSS 5 answers anew on every frame, and on bright things behind leaves its answers do not agree: patches of them"
               "\ngo dark and light again. Where the game's own picture stands still, the light DLSS 5 adds is eased from one frame to the next."
               "\nThe detail is not touched. From Speed 2 on it is done anyway.");

    // Steady in motion.
    {
        bool steady = config->DlssNrMotionFade.value_or_default() > 0.0f;

        if (ImGui::Checkbox("Steady in motion (no torn grass on fast turns)", &steady))
            config->DlssNrMotionFade = steady ? 1.0f : 0.0f;

        HelpMarker("DLSS 5's added detail does not follow thin moving things exactly: on a fast camera turn"
                   "\ngrass and foliage tear, and frame generation copies the tear into every frame it makes."
                   "\nMeasured in The Witcher 3: the grass about 30% less steady from frame to frame with"
                   "\nDLSS 5 than without, at the same speed."
                   "\n\nOn, each pixel gives the game's own picture back as it moves faster -- at that speed"
                   "\nthe eye sees the tear, not the detail. Still or slow, DLSS 5 is untouched. Changes live."
                   "\nShow mask tints in cyan what it gives back.");

        if (steady)
        {
            float amount = config->DlssNrMotionFade.value_or_default();
            if (ImGui::SliderFloat("How much at speed", &amount, 0.05f, 1.0f, "%.2f"))
                config->DlssNrMotionFade = std::clamp(amount, 0.05f, 1.0f);

            HelpMarker("How much of the game's picture comes back on the fastest pixels: 1 all of it.");

            float start = config->DlssNrMotionFadeStart.value_or_default();
            float end = config->DlssNrMotionFadeEnd.value_or_default();

            if (ImGui::SliderFloat("From (px per frame)", &start, 0.0f, 60.0f, "%.0f"))
                config->DlssNrMotionFadeStart = std::max(start, 0.0f);

            if (ImGui::SliderFloat("To (px per frame)", &end, 1.0f, 120.0f, "%.0f"))
                config->DlssNrMotionFadeEnd = std::max(end, config->DlssNrMotionFadeStart.value_or_default() + 1.0f);

            HelpMarker("The speeds, in pixels the image moves per rendered frame, where it starts giving the"
                       "\ngame's picture back and where it is complete. Lower: steadier, less DLSS 5 in motion.");

            bool skip = config->DlssNrMotionFadeSkipModel.value_or_default();
            if (ImGui::Checkbox("Skip the model on fast turns (+fps)", &skip))
                config->DlssNrMotionFadeSkipModel = skip;

            HelpMarker("Past the \"To\" speed the edit is given back anyway, so the model's work is barely seen:"
                       "\nit then runs one frame in eight (with the edit cache), and at its usual pace the moment"
                       "\nthe view slows. Its cost goes to the frame rate exactly when frame generation needs it.");

            bool show = config->DlssNrRegionMaskShow.value_or_default();
            if (ImGui::Checkbox("Show mask##steady", &show))
                config->DlssNrRegionMaskShow = show;
        }
    }}

// The frame rate check: optimised, vanilla or off, live, with the frames the game renders.
static void SectionLive(Config* config)
{
    {
        const auto live = DlssNr::GetLiveStats();
        int mode = (int) DlssNr::GetCompareMode();

        if (ImGui::RadioButton("Optimised (your settings)", mode == 0))
            DlssNr::SetCompareMode(DlssNr::CompareMode::Yours);

        ImGui::SameLine();

        if (ImGui::RadioButton("Vanilla", mode == 1))
            DlssNr::SetCompareMode(DlssNr::CompareMode::Vanilla);

        ImGui::SameLine();

        if (ImGui::RadioButton("Off##compare", mode == 2))
            DlssNr::SetCompareMode(DlssNr::CompareMode::Off);

        HelpMarker("Switches what Neural Rendering runs as, instantly and without touching any setting:"
                   "\n\n  Optimised  everything below, as you set it"
                   "\n  Vanilla    as OptiScaler ships it: the model every frame, at full size, after"
                   "\n             the upscaler, nothing carried between frames"
                   "\n  Off        no Neural Rendering"
                   "\n\nThe comparison key (F6 unless rebound under Keybinds) cycles the three in game, and"
                   "\nthe line below appears on screen for a few seconds each time."
                   "\n\nWhy the game's own counter may not show a difference: with frame generation it counts"
                   "\ngenerated frames, which multiply what the game renders and then stop at the screen's"
                   "\nrefresh cap. 31 rendered fps x6 is 186; 48 x6 would be 288, but a 240 Hz screen caps"
                   "\nnear 225 -- so they look close although one renders 55% more real frames. The"
                   "\ndifference is in latency, in smoothness underneath, and in how much frame generation"
                   "\nhas to invent (ghosting). The number here is the frames the game renders.");

        if (live.valid)
        {
            const ImVec4 tint = !live.enabled ? ImVec4(0.6f, 0.6f, 0.6f, 1.0f)
                                : live.compare == DlssNr::CompareMode::Vanilla ? ImVec4(0.95f, 0.6f, 0.3f, 1.0f)
                                                                               : ImVec4(0.4f, 0.9f, 0.5f, 1.0f);

            static const char* kStyleShort[] = { "Default", "Natural", "Cinematic" };

            if (live.enabled)
                ImGui::TextColored(Panel::Tone(tint), "%.1f fps rendered - DLSS 5 pass %.2f ms - model %ux%u %s%s - %s, %u pass%s",
                                   live.renderedFps, live.nrMs, live.modelWidth, live.modelHeight,
                                   Lang::T(live.preSr ? "before the upscaler" : "after the upscaler"),
                                   live.cache ? Lang::T(", edit cache on") : "", Lang::T(kStyleShort[std::min(live.style, 2u)]),
                                   live.passes, live.passes > 1 ? "es" : "");
            else
                ImGui::TextColored(Panel::Tone(tint), "%.1f fps rendered - Neural Rendering off", live.renderedFps);
        }

        bool show = config->DlssNrShowStats.value_or_default();

        if (ImGui::Checkbox("Keep that line on screen", &show))
            config->DlssNrShowStats = show;
    }
}

// Performance: model resolution and passes, the model in the background, frame generation pacing.
// What injecting NVIDIA's frame generation into a game without it needs, and what is missing. OptiScaler loads
// Streamline from a "streamline" folder beside itself (StreamlineProxy::LoadStreamline); without it the output
// silently falls back to none at startup. Checked once a second, not every frame.
static void InjectedFGStatus()
{
    static const wchar_t* files[] = { L"sl.interposer.dll", L"sl.common.dll", L"sl.dlss_g.dll",
                                      L"sl.reflex.dll",     L"sl.pcl.dll",    L"nvngx_dlssg.dll" };
    static std::string missing;
    static std::filesystem::path folder;
    static double checkedAt = -10.0;

    if (ImGui::GetTime() - checkedAt > 1.0)
    {
        checkedAt = ImGui::GetTime();
        folder = std::filesystem::path(Config::Instance()->MainDllPath.value_or(L".")) / L"streamline";
        missing.clear();

        for (const auto* f : files)
        {
            std::error_code ec;

            if (!std::filesystem::exists(folder / f, ec))
                missing += (missing.empty() ? "" : ", ") + wstring_to_string(f);
        }
    }

    const auto api = State::Instance().swapchainApi;

    if (api == API::Vulkan || api == API::DX11)
    {
        ImGui::TextColored(ImVec4(1.0f, 0.55f, 0.3f, 1.0f),
                           "Injected frame generation needs DirectX 12: switch the game to DX12.");
        return;
    }

    if (missing.empty())
    {
        ImGui::TextColored(ImVec4(0.45f, 0.8f, 0.45f, 1.0f), "NVIDIA frame generation files: found.");
        return;
    }

    ImGui::TextColored(ImVec4(1.0f, 0.55f, 0.3f, 1.0f), "Missing NVIDIA frame generation files: %s",
                       missing.c_str());
    ImGui::TextWrapped("They go in %s. They come with games that ship DLSS Frame Generation (sl.*.dll and "
                       "nvngx_dlssg.dll beside the game's exe), or with NVIDIA's Streamline SDK. Then save "
                       "and restart the game.",
                       wstring_to_string(folder.wstring()).c_str());

    if (ImGui::Button("Open the folder##slfolder"))
    {
        std::error_code ec;
        std::filesystem::create_directories(folder, ec);
        ShellExecuteW(nullptr, L"open", folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
}

// Frame generation, all of it in one place: what generates the frames, how many, and how they reach the screen.
//
// NVIDIA DLSS Frame Generation covers both cases. A game that ships it: its multiplier is overridden as it reaches
// Streamline ("As in game" leaves the game's choice). A game without it: OptiScaler injects NVIDIA's (Frame Gen output
// "DLSSG"), which needs a restart the first time. Synced FG, OptiScaler's own, stays as an experimental choice.
static void SectionFrameGen(Config* config)
{
    auto& state = State::Instance();
    const bool native = state.dlssgGameNative && state.activeFgOutput != FGOutput::DLSSG;
    const bool fgOn = config->FGEnabled.value_or_default();

    // What generates the frames: 0 off, 1 NVIDIA, 2 Synced FG.
    int type = 0;

    if (config->FGOutput.value_or_default() == FGOutput::Synced && fgOn)
        type = 2;
    else if (native)
        type = config->FGDLSSGOverrideInterpolationCount.has_value() &&
                       config->FGDLSSGOverrideInterpolationCount.value() == 0 &&
                       !config->FGDLSSGOverrideForceDMFG.value_or_default()
                   ? 0
                   : 1;
    else
        type = config->FGOutput.value_or_default() == FGOutput::DLSSG && fgOn ? 1 : 0;

    // Speckle cleanup: before the upscaler, so it helps whatever generates the frames (and the real ones).
    {
        bool cleanup = config->FGSpeckleCleanup.value_or_default();

        if (ImGui::Checkbox("Speckle cleanup (dots on fast turns)", &cleanup))
            config->FGSpeckleCleanup = cleanup;

        HelpMarker("Ray-traced effects (ambient occlusion above all) trace a few rays per pixel and smooth the"
                   "\nresult with their history. When the camera turns fast the history is lost and the raw noise"
                   "\nshows: isolated dark and bright pixels, which the upscaler turns into a mesh of dots and"
                   "\nframe generation copies into every frame it makes."
                   "\n\nThis removes them from the game's image before the upscaler: only pixels far outside what"
                   "\ntheir neighbours agree on, only where the image moves. Edges and still images are left"
                   "\nalone. Works with or without DLSS 5 and frame generation. Changes live.");

        if (cleanup)
        {
            ImGui::SameLine(0.0f, ImGui::GetFontSize() * 0.9f);
            bool debug = config->FGSpeckleCleanupDebug.value_or_default();

            if (ImGui::Checkbox("Show it##checker", &debug))
                config->FGSpeckleCleanupDebug = debug;

            HelpMarker("Tints in red what the cleanup touches: it should only light up on fast turns.");

            float strength = config->FGSpeckleCleanupStrength.value_or_default();
            ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10.0f);

            if (ImGui::SliderFloat("Cleanup strength", &strength, 0.0f, 1.0f, "%.2f"))
                config->FGSpeckleCleanupStrength = strength;
        }
    }


    // Synced FG is only listed while it is the one picked (from OptiScaler's Frame Gen tab): NVIDIA's frame
    // generation is better on every card it runs on.
    static const char* types[] = { "Off", "NVIDIA DLSS Frame Generation", "Synced FG (experimental)" };
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 16.0f);

    if (ImGui::Combo("Frame generation##fgtype", &type, types, type == 2 ? 3 : 2))
    {
        if (type == 0)
        {
            if (native)
            {
                config->FGDLSSGOverrideForceDMFG = false;
                config->FGDLSSGOverrideInterpolationCount = 0;
                StreamlineHooks::updateDlssgOptions();
            }

            if (config->FGOutput.value_or_default() == FGOutput::DLSSG ||
                config->FGOutput.value_or_default() == FGOutput::Synced)
            {
                config->FGEnabled = false;
            }
        }
        else if (type == 1)
        {
            if (native)
            {
                if (config->FGOutput.value_or_default() == FGOutput::Synced)
                    config->FGEnabled = false;

                // Back on: the game's own choice.
                config->FGDLSSGOverrideInterpolationCount.reset();
                config->FGDLSSGOverrideForceDMFG = false;
                StreamlineHooks::updateDlssgOptions();
            }
            else
            {
                config->FGInput = FGInput::Upscaler;
                config->FGOutput = FGOutput::DLSSG;
                config->FGEnabled = true;

                if (state.activeFgOutput == FGOutput::DLSSG)
                    state.fgChanged = true;
            }
        }
        else
        {
            config->FGInput = FGInput::Upscaler;
            config->FGOutput = FGOutput::Synced;
            config->FGEnabled = true;

            if (state.activeFgOutput == FGOutput::Synced)
                state.fgChanged = true;
        }
    }

    HelpMarker("What generates the frames. Everything about frame generation is set here."
               "\n\nNVIDIA DLSS Frame Generation: NVIDIA's own, the best quality. In a game that ships it, turn"
               "\nit on in the game; the multiplier below can then replace the game's. In a game without it,"
               "\nOptiScaler injects it (save the settings and restart the game the first time)."
               "\n\nSynced FG: OptiScaler's own generator. Experimental.");

    // Restart needed: the output picked is not the one running.
    const FGOutput wanted = type == 1 && !native ? FGOutput::DLSSG : type == 2 ? FGOutput::Synced : state.activeFgOutput;

    if (type != 0 && wanted != state.activeFgOutput)
        ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "Save the settings and restart the game to start it.");

    // Injected into a game without it: what it needs, and what is missing.
    if (type == 1 && !native)
        InjectedFGStatus();

    if (type == 1)
    {
        // The multiplier: 0 Off, 1..5 = 2x..6x, 6 Dynamic; -1 the game's own.
        int current = 1;

        if (native)
        {
            if (config->FGDLSSGOverrideForceDMFG.value_or_default())
                current = 6;
            else if (config->FGDLSSGOverrideInterpolationCount.has_value())
                current = std::clamp(config->FGDLSSGOverrideInterpolationCount.value(), 1, 5);
            else
                current = -1;
        }
        else
        {
            current = config->FGDLSSGForceDMFG.value_or_default()
                          ? 6
                          : std::clamp(config->FGDLSSGInterpolationCount.value_or_default(), 1, 5);
        }

        static const char* names[] = { "Off", "2x", "3x", "4x", "5x", "6x", "Dynamic" };
        const bool autoMultiplier = config->FGAutoMultiplier.value_or_default();
        ImGui::BeginDisabled(autoMultiplier);
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 8.0f);

        if (ImGui::BeginCombo("Multiplier##nvfg", current < 0 ? "As in game" : names[current]))
        {
            if (native && ImGui::Selectable("As in game", current < 0))
            {
                config->FGDLSSGOverrideInterpolationCount.reset();
                config->FGDLSSGOverrideForceDMFG = false;
                StreamlineHooks::updateDlssgOptions();
            }

            for (int i = 1; i < IM_ARRAYSIZE(names); i++)
            {
                // NVIDIA's Dynamic MFG only where NVIDIA runs it (an RTX 50); the auto multiplier does it elsewhere.
                if (i == 6 && !state.dlssgGameDMFGSupported && current != 6)
                    continue;

                // Never offer more than NVIDIA allows on this GPU: the entry stays visible, greyed, with the reason.
                const bool allowed = i == 6 || !state.dlssgMfgMax.has_value() || i <= state.dlssgMfgMax.value();
                const std::string label =
                    allowed ? std::string(names[i]) : std::string(names[i]) + "  (you need to use MFG  unlock by renodx)";

                if (!ImGui::Selectable(label.c_str(), current == i, allowed ? 0 : ImGuiSelectableFlags_Disabled))
                    continue;

                if (native)
                {
                    config->FGDLSSGOverrideForceDMFG = i == 6;

                    if (i != 6)
                        config->FGDLSSGOverrideInterpolationCount = i;

                    StreamlineHooks::updateDlssgOptions();
                }
                else
                {
                    config->FGDLSSGForceDMFG = i == 6;

                    if (i != 6)
                        config->FGDLSSGInterpolationCount = i;
                }
            }

            ImGui::EndCombo();
        }

        HelpMarker("Frames shown per frame the game renders. Changes live, and replaces the game's choice."
                   "\n\"As in game\" (a game that ships DLSS Frame Generation): the multiplier picked in the game."
                   "\nDynamic: NVIDIA picks the multiplier each frame to reach the display's refresh rate."
                   "\nNVIDIA allows multi frame generation (3x to 6x) on an RTX 50; earlier cards get 2x."
                   "\nMultipliers above what NVIDIA allows on this GPU are greyed out.");

        ImGui::EndDisabled();
        WhyGrey(autoMultiplier ? "\"Auto multiplier\" chooses it: untick it to choose yourself." : nullptr);

        if (state.dlssgMfgMax.has_value())
        {
            ImGui::SameLine(0.0f, ImGui::GetFontSize() * 0.9f);
            ImGui::TextDisabled("NVIDIA allows up to %dx here", state.dlssgMfgMax.value() + 1);

            // More than NVIDIA allows (a value saved on another GPU, or in the ini): Streamline refuses it and stays at
            // its maximum.
            const int picked = native ? (config->FGDLSSGOverrideInterpolationCount.has_value()
                                             ? config->FGDLSSGOverrideInterpolationCount.value()
                                             : 0)
                                      : config->FGDLSSGInterpolationCount.value_or_default();

            if (picked > state.dlssgMfgMax.value())
                ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f),
                                   "NVIDIA only allows %dx on this GPU, so it runs at %dx. Pick %dx or less.",
                                   state.dlssgMfgMax.value() + 1, state.dlssgMfgMax.value() + 1,
                                   state.dlssgMfgMax.value() + 1);
        }

        // The auto multiplier: our Dynamic MFG, for any card NVIDIA's frame generation runs on.
        {
            bool autoOn = autoMultiplier;

            if (ImGui::Checkbox("Auto multiplier##nvfg", &autoOn))
                config->FGAutoMultiplier = autoOn;

            HelpMarker("Picks 2x to 6x by itself from the frames the game renders, so the frames shown stay just"
                       "\nunder the target: the display's refresh rate unless set. NVIDIA's Dynamic Multi Frame"
                       "\nGeneration does this on an RTX 50 only; this works wherever NVIDIA's frame generation"
                       "\nruns. Fewer invented frames when they are not needed (fewer artefacts, less latency),"
                       "\nnever more than the display can show. Whole multipliers only, steady: it waits before"
                       "\ngoing up and comes down at once. Your chosen multiplier comes back when it is off.");

            if (autoOn)
            {
                const FGMeter::Snapshot m = FGMeter::Get();
                ImGui::SameLine(0.0f, ImGui::GetFontSize() * 0.9f);

                if (m.autoMultiplier > 0)
                    ImGui::TextColored(ImVec4(0.4f, 0.85f, 0.4f, 1.0f), "now %dx (target %.0f fps)", m.autoMultiplier,
                                       m.target);
                else
                    ImGui::TextDisabled("waiting for frame generation to run");

                float target = config->FGAutoMultiplierTarget.value_or_default();
                ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10.0f);

                if (ImGui::SliderFloat("Target fps (0 = display)##nvfg", &target, 0.0f, 480.0f, "%.0f"))
                    config->FGAutoMultiplierTarget = target;

                HelpMarker("Frames shown per second the auto multiplier aims just under. 0: 95% of the display's"
                           "\nrefresh rate, which leaves G-SYNC room and never shows more than the display can.");
            }
        }

        // The meter: what frame generation actually delivers.
        {
            bool meter = config->FGMeter.value_or_default();

            if (ImGui::Checkbox("Frame generation meter##nvfg", &meter))
                config->FGMeter = meter;

            HelpMarker("Measures what frame generation delivers, at the real swapchain beneath NVIDIA's frame"
                       "\ngeneration:"
                       "\n- shown and rendered frames per second, and the multiplier that results;"
                       "\n- on time / stacked / late: how evenly frames are handed to the display (stacked: right"
                       "\n  on top of the one before, as good as lost);"
                       "\n- duplicates: generated frames identical to the one before while the scene moves -- a"
                       "\n  multiplier that only raises the counter;"
                       "\n- queued: frames waiting to be shown (each one is latency)."
                       "\nAlso logged every 5 s. Measured where frames are submitted, not on the screen itself.");

            if (meter)
            {
                const FGMeter::Snapshot m = FGMeter::Get();

                if (!m.valid)
                {
                    ImGui::TextDisabled("Measuring...");
                }
                else
                {
                    ImGui::Text("Shown %.0f fps, rendered %.1f fps: x%.2f", m.shownFps, m.renderedFps, m.multiplier);

                    if (m.refresh > 0.0)
                    {
                        ImGui::SameLine(0.0f, ImGui::GetFontSize() * 0.9f);

                        if (m.shownFps > m.refresh * 1.01)
                            ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.3f, 1.0f), "above the %.0f Hz display!", m.refresh);
                        else
                            ImGui::TextDisabled("display %.0f Hz", m.refresh);
                    }

                    const ImVec4 good(0.4f, 0.85f, 0.4f, 1.0f);
                    const ImVec4 warn(1.0f, 0.75f, 0.3f, 1.0f);
                    const ImVec4 bad(1.0f, 0.45f, 0.35f, 1.0f);

                    // Handed over a batch at a time: NVIDIA's flip metering spaces them in the driver, after us.
                    if (m.stacked > 0.5)
                    {
                        ImGui::TextDisabled("Handed over in batches (flip metering spaces them in the driver)");
                    }
                    else
                    {
                        ImGui::TextColored(m.onTime >= 0.9 ? good : m.onTime >= 0.75 ? warn : bad, "On time %.0f%%",
                                           m.onTime * 100.0);
                        ImGui::SameLine(0.0f, ImGui::GetFontSize() * 0.9f);
                        ImGui::TextColored(m.stacked <= 0.02 ? good : m.stacked <= 0.08 ? warn : bad,
                                           "stacked %.0f%%", m.stacked * 100.0);
                        ImGui::SameLine(0.0f, ImGui::GetFontSize() * 0.9f);
                        ImGui::TextDisabled("late %.0f%%", m.late * 100.0);
                    }

                    ImGui::SameLine(0.0f, ImGui::GetFontSize() * 0.9f);

                    if (m.duplicatesKnown)
                        ImGui::TextColored(m.duplicates <= 0.05 ? good : m.duplicates <= 0.2 ? warn : bad,
                                           "duplicates %.0f%%", m.duplicates * 100.0);
                    else
                        ImGui::TextDisabled("duplicates: move the camera");

                    if (m.queued >= 0)
                    {
                        ImGui::SameLine(0.0f, ImGui::GetFontSize() * 0.9f);
                        ImGui::TextDisabled("queued %d", m.queued);
                    }

                    // Tearing: a frame flipped while the display is still drawing the one before.
                    ImGui::TextColored(m.tearRisk <= 0.01 ? good : m.tearRisk <= 0.05 ? warn : bad,
                                       "Tear risk %.0f%%", m.tearRisk * 100.0);
                    ImGui::SameLine(0.0f, ImGui::GetFontSize() * 0.9f);
                    ImGui::TextDisabled("tearing allowed %.0f%%, faster than one refresh %.0f%%, sync interval %d",
                                        m.tearingAllowed * 100.0, m.fasterThanScan * 100.0, m.syncInterval);
                }
            }
        }

        // The game's own DLSS-G instead of NVIDIA's download.
        {
            static const bool useGameAtStart = Config::Instance()->FGDLSSGUseGameDll.value_or_default();
            bool useGame = config->FGDLSSGUseGameDll.value_or_default();

            if (ImGui::Checkbox("Use the game's DLSS-G version", &useGame))
                config->FGDLSSGUseGameDll = useGame;

            HelpMarker("NVIDIA downloads newer DLSS Frame Generation versions over the air and always loads the"
                       "\nnewest, whatever version the game shipped with. On, the game's own nvngx_dlssg.dll is used"
                       "\ninstead: the version the game was tested with, for when a newer download looks worse"
                       "\nin a given game. Needs a restart.");

            if (useGame != useGameAtStart)
                ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "Save the settings and restart the game to apply.");
        }

        // NVIDIA's flip metering: frames released at their time by the display engine. An RTX 50 has it in hardware;
        // with multi frame generation unlocked on an RTX 40 it is asked for all the same. Off, NVIDIA's DLSS-G paces
        // the frames itself, in software, as it does for 2x on an RTX 40. Read when NVAPI is first asked: restart.
        static const bool flipAtStart = !Config::Instance()->DisableFlipMetering.value_or_default();
        bool flip = !config->DisableFlipMetering.value_or_default();

        if (ImGui::Checkbox("NVIDIA flip metering", &flip))
            config->DisableFlipMetering = !flip;

        HelpMarker("NVIDIA's frame release timing. An RTX 50 does it in its display engine. On an RTX 40 with"
                   "\nmulti frame generation unlocked it is requested all the same, without the hardware."
                   "\n\nMeasured on an RTX 4070 in The Witcher 3 at 6x: on, the frames are handed over six at"
                   "\nonce and six wait in the display queue; off, NVIDIA's frame generation paces them itself"
                   "\n-- 96-98% on time, none stacked, one waiting -- for about one rendered frame per second"
                   "\nless. 6x stays available. On an RTX 40, off is recommended. Needs a restart.");

        if (flip != flipAtStart)
            ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "Save the settings and restart the game to apply.");

        // The display, as NVIDIA's frame pacing sees it: G-SYNC dropping out is tearing or stutter.
        if (state.slGsyncOff >= 0)
        {
            if (state.slGsyncOff == 0)
                ImGui::TextColored(ImVec4(0.4f, 0.85f, 0.4f, 1.0f), "G-SYNC active");
            else
                ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "G-SYNC off right now");

            ImGui::SameLine(0.0f, ImGui::GetFontSize() * 0.9f);
            ImGui::TextDisabled("V-Sync %s, %s, driver V-Sync: %s, dropped out %d times",
                                Lang::T(state.slVsyncOn == 1 ? "on" : state.slVsyncOn == 0 ? "off" : "?"),
                                Lang::T(state.slIndependentFlip == 1   ? "straight to the screen"
                                        : state.slIndependentFlip == 0 ? "composed by Windows"
                                                                       : "?"),
                                state.slDrsVsync[0] != 0 ? state.slDrsVsync : "?", state.slGsyncSwitches);

            HelpMarker("Read from NVIDIA's frame generation. G-SYNC only works while the game goes straight to"
                       "\nthe screen; when Windows composes it (an overlay on top, windowed mode) G-SYNC drops out"
                       "\nand you get tearing or stutter. A few drop-outs at start-up and in menus are normal."
                       "\nIf it drops out in game: set G-SYNC to \"windowed and full screen\" in the NVIDIA panel,"
                       "\nor turn off overlays drawn over the game.");
        }
    }
    else if (type == 2)
    {
        int synced = (int) std::clamp(config->FGSyncedFrames.value_or_default(), 1u, 3u) - 1;
        static const char* syncedNames[] = { "2x", "3x", "4x" };
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 8.0f);

        if (ImGui::Combo("Multiplier##synced", &synced, syncedNames, IM_ARRAYSIZE(syncedNames)))
            config->FGSyncedFrames = (uint32_t) synced + 1;

        HelpMarker("OptiScaler's own frame generation, from the game's motion vectors and depth. Changes live.");

        bool syncedDebug = config->FGSyncedDebug.value_or_default();

        if (ImGui::Checkbox("Tint generated frames", &syncedDebug))
            config->FGSyncedDebug = syncedDebug;

        HelpMarker("Shows the generated frames slightly green, to check they arrive evenly between real ones.");
    }
}

static void GroupPerformance(Config* config)
{
    // How many passes, the size up to 100% and what goes by itself are under "By hand" and "While you play": once, and not twice.
    if (const unsigned int passes = config->DlssNrPasses.value_or_default(); passes > 3)
        ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f),
                           "%d passes: about %dx the model's cost, and %d models in video memory. Pair with the "
                           "edit cache.",
                           passes, passes, passes);

    const bool preSrOn = config->DlssNrPreSr.value_or_default();
    const int scalePercent = SizeSlider(config, 200);
    ImGui::TextDisabled("Up to 200% here. The same one as under \"By hand\", with the passes.");

    if (scalePercent > 100 && !preSrOn)
    {
        ImGui::TextDisabled("Supersampling %.2fx: the model runs ABOVE native, then\n"
                            "is sampled back down. Experimental, and costly -- time grows with the area.",
                            scalePercent / 100.0f);

        static const char* dsNames[] = { "FSR1", "Bicubic", "Catmull-Rom", "Lanczos2",
                                         "Lanczos3", "Kaiser2", "Kaiser3", "MAGIC" };
        int ds = (int) config->DlssNrScalingDownscaler.value_or_default();
        if (ds < 0 || ds >= IM_ARRAYSIZE(dsNames))
            ds = (int) Scaler::Lanczos3;

        if (ImGui::Combo("Downscaler (NR)", &ds, dsNames, IM_ARRAYSIZE(dsNames)))
            config->DlssNrScalingDownscaler = (Scaler) ds;

        HelpMarker("The filter that averages the model's above-native answer back to display size --"
                       "\nthis is what turns supersampling into LESS noise rather than more. Sharper"
                       "\nfilters (Lanczos3, Kaiser3) keep the most detail; softer ones (Bicubic,"
                       "\nCatmull-Rom) are gentler on ringing. Independent of the Output Scaling"
                       "\ndownscaler, so the two can differ and run at the same time.");
    }

    // Meaningful only when the model runs BELOW the frame's size. At 100% -- and above, where
    // supersampling composites its down-legged answer at native -- the residual collapses to the
    // model's own picture and the two modes are identical, so the control says so by going grey.
    {
        const bool reduced = config->DlssNrWorkingScale.value_or_default() < 0.999f && !preSrOn;

        if (!reduced)
            ImGui::BeginDisabled();

        static const char* enlargeNames[] = { "Classic", "Matched residual" };
        int enlarge = config->DlssNrTransfer.value_or_default() == 1 ? 1 : 0;

        if (ImGui::Combo("Enlargement", &enlarge, enlargeNames, IM_ARRAYSIZE(enlargeNames)))
            config->DlssNrTransfer = (uint32_t) enlarge;

        bool jbu = config->DlssNrJbuUpsample.value_or_default();

        if (ImGui::Checkbox("Edge-aware enlargement", &jbu))
            config->DlssNrJbuUpsample = jbu;

        if (!reduced)
            ImGui::EndDisabled();

        HelpMarker("How the model's work is brought back up when it ran below the frame's size."
                   "\n\nMatched residual carries up only the model's difference and lays it on the"
                   "\nframe's own proxy (Classic composes the small picture against the full-size frame,"
                   "\nand reads the shrink's blur as a brightness change). Edge-aware enlargement then"
                   "\nbrings it up guided by the full-size frame (joint bilateral upsampling), so the"
                   "\nedit does not smear across edges the small picture could not resolve -- leaves,"
                   "\nhair, a sword against the sky. Both from hhkbble's multi-pass work and this fork."
                   "\n\nNo effect at 100% and above, or before the upscaler.");
        WhyGrey(reduced ? nullptr : preSrOn ? kNotBefore : "Only with a size of DLSS 5 below 100%.");

        if (reduced && jbu)
        {
            float sigma = config->DlssNrJbuSigma.value_or_default();

            if (ImGui::SliderFloat("Edge sensitivity", &sigma, 0.01f, 0.5f, "%.3f", ImGuiSliderFlags_Logarithmic))
                config->DlssNrJbuSigma = std::clamp(sigma, 0.005f, 1.0f);

            HelpMarker("How different two pixels may look before they stop sharing the model's edit."
                       "\nLower keeps edges crisper; too low and fine texture turns blocky.");
        }
    }

    // From before the passes had frames of their own and were cut in two; the size by itself is not possible with the first. Shown where
    // they were switched on once.
    if (!config->DlssNrCacheAsync.has_value() && !config->DlssNrFGSync.has_value())
        return;

    const bool cacheForAsync = config->DlssNrCacheEnabled.value_or_default();

    if (!cacheForAsync)
        ImGui::TextDisabled("The two below need the edit cache (Quick setup).");

    ImGui::BeginDisabled(!cacheForAsync);

    bool async = config->DlssNrCacheAsync.value_or_default();

    if (ImGui::Checkbox("Model in the background (async compute)", &async))
        config->DlssNrCacheAsync = async;

    if (async)
    {
        const auto as = DlssNr::GetCacheStatus();
        ImGui::SameLine();

        if (as.asyncOn && as.asyncModelMs > 0.0)
            ImGui::TextDisabled("(running: model %.2f ms, in parallel)", as.asyncModelMs);
        else if (as.asyncOn)
            ImGui::TextDisabled("(running)");
        else if (as.asyncWhy != nullptr && as.asyncWhy[0] != 0)
            ImGui::TextDisabled("(not running: %s)", as.asyncWhy);
    }

    HelpMarker("On the frames the model runs, it runs on a GPU queue of its own, in parallel with"
               "\nthe game's next frame, instead of inside the frame it ran on. Its answer is laid"
               "\ndown two frames later, carried along the motion like the frames in between."
               "\n\nThe model's cost no longer lands on one frame in N: it overlaps the game's own"
               "\nwork. At least 3 frames between runs; the answer is two frames older, which the"
               "\nanti-ghosting handles like any carried frame."
               "\n\nBest at long intervals: at 8 frames (Control, RTX 4070) frame pacing halves and"
               "\n1% lows rise about 14%; at 3 frames it gains nothing."
               "\n\nAfter the upscaler, one pass, model at or below 100%. Otherwise the model runs"
               "\nas usual. Switching it rebuilds the model (one frame without it).");

    bool fgSync = config->DlssNrFGSync.value_or_default();

    if (ImGui::Checkbox("Pace frame generation over the model's cycle (experimental)", &fgSync))
        config->DlssNrFGSync = fgSync;

    HelpMarker("With frame generation (FSR FG or XeFG through OptiScaler): the frame the model runs on is"
               "\nthe long one, one in N, and the generated frames around it were placed from its time."
               "\nOn, frame generation gets the time averaged over the model's cycle, so the generated"
               "\nframes land evenly. No cost. No effect without frame generation.");

    ImGui::EndDisabled();
}

// Image stability: what keeps the carried edit from flickering, pulsing or popping.
static void GroupStability(Config* config)
{
    if (CacheNeeded(config))
        return;

    const bool preSrOn = config->DlssNrPreSr.value_or_default();

    // Before the upscaler these two stand aside (see DlssNrEditCache_Dx12::BeginFrame): each
    // model answer belongs to one jitter, and blending answers blurs the detail the upscaler
    // would otherwise accumulate properly. Greyed rather than hidden, so the reason is visible.
    if (preSrOn)
    {
        ImGui::TextDisabled("Before the upscaler, the upscaler's own accumulation smooths the model's");
        ImGui::TextDisabled("updates: the two settings below stand aside (blending answers made for");
        ImGui::TextDisabled("different camera jitters would blur the detail).");
        ImGui::BeginDisabled();
    }

    bool crossfade = config->DlssNrCacheCrossfade.value_or_default();

    if (ImGui::Checkbox("Smooth model updates", &crossfade))
        config->DlssNrCacheCrossfade = crossfade;

    HelpMarker("Between two model runs, what is shown walks steadily toward the model's latest answer"
               "\nand arrives exactly when the model runs again. Without it the change lands all at once"
               "\non the frame the model runs -- the step that makes distant things blink at longer"
               "\nintervals (measured: -48% at 3 frames, -68% at 5). Nothing is averaged: the model's"
               "\nanswer is always reached in full.");

    if (crossfade)
    {
        ScopedIndent softIndent {};
        bool softRefresh = config->DlssNrCacheSoftRefresh.value_or_default();

        if (ImGui::Checkbox("Soft refresh", &softRefresh))
            config->DlssNrCacheSoftRefresh = softRefresh;

        HelpMarker("Things that move without motion vectors -- paper in the wind, debris, a hand -- have"
                   "\nno carried edit to walk from: they showed the region's light between runs, took"
                   "\nthe model's answer at once on the frame it ran, and lost it the next. At long"
                   "\nintervals that is a flash on every run, and most of what moved on that frame."
                   "\n\nOn: they walk to the answer from what was on screen, like everything else.");
    }

    float temporal = config->DlssNrCacheTemporal.value_or_default();

    if (ImGui::SliderFloat("Temporal stability", &temporal, 0.0f, 0.9f, temporal <= 0.0f ? "off" : "%.2f"))
        config->DlssNrCacheTemporal = std::clamp(temporal, 0.0f, 0.9f);

    if (preSrOn)
        ImGui::EndDisabled();

    HelpMarker("Blends what is shown with last frame's, moved along the motion vectors -- but only"
               "\nwithin the range this frame's own neighbourhood spans, as TAA does. What the model"
               "\nre-decides from frame to frame (flicker, dark specks, detail that swims) is averaged"
               "\nout; anything genuinely new is let through at once, so nothing trails."
               "\n\nWith frame generation it matters twice: the generated frames are built from two real"
               "\nones, and an edit that flickers between them becomes ghosting in every frame between."
               "\n0 is off; 0.5 is a good default; higher is steadier and slower to change.");

    float lowTemporal = config->DlssNrCacheLowTemporal.value_or_default();

    if (ImGui::SliderFloat("Luminance stability (OLED)", &lowTemporal, 0.0f, 0.95f,
                           lowTemporal <= 0.0f ? "off" : "%.2f"))
        config->DlssNrCacheLowTemporal = std::clamp(lowTemporal, 0.0f, 0.95f);

    HelpMarker("Holds the brightness that trembles region by region. The model sometimes lifts and"
               "\ndrops the light of a whole area a little from frame to frame; per pixel nothing"
               "\nlooks wrong, so the stabiliser above lets it through, but on an OLED, black around"
               "\nit, the area visibly breathes (measured: -35%)."
               "\n\nThis eases the edit's regional light in time on its own. A real change of light --"
               "\na third of a stop or more -- comes through at once. 0 is off; higher is steadier.");

    bool antiPop = config->DlssNrCacheAntiPop.value_or_default();

    if (ImGui::Checkbox("Smooth light pop-in", &antiPop))
        config->DlssNrCacheAntiPop = antiPop;

    HelpMarker("The model only sees what is on screen: it does not know a light exists until it is in"
               "\nframe, and then re-grades the whole picture at once -- walls and ground far from the"
               "\nlight jump, although nothing about them changed."
               "\n\nWhere the game's own picture stayed the same, the model's regional light may then"
               "\nonly change at the rate below, like an eye adapting. Where the picture did change (a"
               "\nlight switched on right there, a cut, a new area) the change passes at once.");

    if (antiPop)
    {
        ScopedIndent popIndent {};
        float rate = config->DlssNrCacheAntiPopRate.value_or_default();

        if (ImGui::SliderFloat("Fade speed", &rate, 0.25f, 8.0f, "%.2f stops/s", ImGuiSliderFlags_Logarithmic))
            config->DlssNrCacheAntiPopRate = std::clamp(rate, 0.1f, 20.0f);

        HelpMarker("How fast a held change comes through. Lower hides pop-in -- and the small brightness"
                   "\nstep of each model run at long intervals -- more, but the model's answer arrives"
                   "\nlater; 0.75 fades a typical pop in about two thirds of a second.");
    }

    float stabilize = config->DlssNrCacheStabilize.value_or_default();

    if (ImGui::SliderFloat("Anti-flicker", &stabilize, 0.0f, 2.0f, stabilize <= 0.0f ? "off" : "%.2f stops"))
        config->DlssNrCacheStabilize = std::clamp(stabilize, 0.0f, 4.0f);

    HelpMarker("Each time the model runs, a pixel that is still the same surface may change"
               "\nbrightness by at most this much. The model re-decides small things every run --"
               "\nthat is its detail, and it passes. Now and then it re-decides a dark patch by a"
               "\nstop or more and back again: that is the black popping, and this holds it."
               "\n\nLower is steadier; too low and genuine changes (a light switching on) arrive"
               "\nover a few frames instead of at once. 0 turns it off.");

    bool noiseAware = config->DlssNrCacheNoiseAware.value_or_default();

    if (ImGui::Checkbox("Noise-aware checks", &noiseAware))
        config->DlssNrCacheNoiseAware = noiseAware;

    HelpMarker("Path-traced and Ray Reconstruction shadows are noisy from frame to frame. Without"
               "\nthis, that noise failed the colour check on every frame, so the carried detail was"
               "\ndimmed on the frames without the model (thinner shadows flickering at half the frame"
               "\nrate), and the anti-flicker switched on and off pixel by pixel -- worst at its"
               "\ndefault. On: the check compares with the pixel's neighbourhood, and the"
               "\nanti-flicker fades in and limits softly.");

    bool despeckle = config->DlssNrCacheDespeckle.value_or_default();

    if (ImGui::Checkbox("Despeckle", &despeckle))
        config->DlssNrCacheDespeckle = despeckle;

    HelpMarker("Bounds each new model edit by its eight neighbours'. The model's typical failure"
               "\nin shadows is a speck: a few pixels it suddenly darkens while everything around"
               "\nthem stays put, and next run they are back. A pixel darker than all of its"
               "\nneighbours is that speck, not structure; a real edge has neighbours on its own"
               "\nside that agree with it, so edges keep their shape.");
}

// Anti-ghosting: what drops a carried edit the frame no longer matches.
static void GroupAntiGhost(Config* config)
{
    if (CacheNeeded(config))
        return;

    const bool preSrOn = config->DlssNrPreSr.value_or_default();
    const bool crossfade = config->DlssNrCacheCrossfade.value_or_default();

    const auto gs = DlssNr::GetCacheStatus();

    if (gs.historyValid && gs.refreshes + gs.cached > 0)
        ImGui::TextDisabled("Model every %u frames - camera %.1f px/frame - fingerprint rejects %.1f%%",
                            gs.intervalNow, gs.speed, 100.0f * gs.printRejected);

    bool fingerprint = config->DlssNrCacheFingerprint.value_or_default();

    if (ImGui::Checkbox("Fingerprint check", &fingerprint))
        config->DlssNrCacheFingerprint = fingerprint;

    HelpMarker("Where the model computed its edit, what the frame looked like there (brightness,"
               "\ncolour) is stored with the edit and travels with it. Every frame it is compared"
               "\nwith the frame now -- against the range of the pixel's neighbourhood, so aliasing"
               "\nand sub-pixel shifts pass. A carried edit the frame no longer matches -- a shadow"
               "\nthat moved, debris, a surface now behind something -- is dropped until the model"
               "\nruns again: the trails at long intervals."
               "\n\nThe old check compared each frame only with the one before, so anything that"
               "\ndrifted a little every frame was never caught."
               "\n\nMeasured at 8 frames between runs: strongest trails -26 to -60%.");

    if (fingerprint)
    {
        ScopedIndent printIndent {};

        bool context = config->DlssNrCacheContext.value_or_default();

        if (ImGui::Checkbox("Include the surroundings", &context))
            config->DlssNrCacheContext = context;

        HelpMarker("Also compares the pixel's surroundings (about ten pixels across). The light the"
                   "\nmodel gave a patch of ground depended on what stood on it; when that moved"
                   "\naway the ground itself did not change, but its surroundings did.");

        float tol = config->DlssNrCacheFingerprintTolerance.value_or_default();

        if (ImGui::SliderFloat("Fingerprint tolerance", &tol, 0.05f, 1.0f, "%.2f stops",
                               ImGuiSliderFlags_Logarithmic))
            config->DlssNrCacheFingerprintTolerance = std::clamp(tol, 0.02f, 4.0f);

        HelpMarker("How far outside its neighbourhood's range the frame may move before the carried"
                   "\nedit is doubted; at twice this it is dropped. Lower rejects sooner (fewer trails,"
                   "\nmore of the frame on the broad edit between runs).");

    }

    bool fill = config->DlssNrCacheSurfaceFill.value_or_default();

    if (ImGui::Checkbox("Fill from the same surface only", &fill))
        config->DlssNrCacheSurfaceFill = fill;

    HelpMarker("A rejected pixel borrows the broad edit of its own surface (similar depth and"
               "\nbrightness) at every scale. Before, the coarse scales took whatever was nearest,"
               "\nso a character whose edit was rejected could wear the wall behind them. Where"
               "\nnothing similar is near, no edit at all until the model runs.");

    // These three made it worse where they were measured: shown where they were switched on once.
    if (config->DlssNrCacheCrossfadeFrames.has_value())
    {
        if (preSrOn || !crossfade)
            ImGui::BeginDisabled();

        int xfFrames = (int) config->DlssNrCacheCrossfadeFrames.value_or_default();

        if (ImGui::SliderInt("Smooth updates over", &xfFrames, 0, 8,
                             xfFrames == 0 ? "the whole interval" : "%d frames"))
            config->DlssNrCacheCrossfadeFrames = (uint32_t) std::clamp(xfFrames, 0, 16);

        if (preSrOn || !crossfade)
            ImGui::EndDisabled();

        HelpMarker("Smooth model updates reach the model's answer within this many frames. Shorter trails"
                   "\nless but puts each model run's change on a few frames: at long intervals the"
                   "\nbrightness then pulses at the refresh rate. The whole interval is the default (the"
                   "\nfingerprint already makes stale pixels jump). No effect at 3 frames or fewer.");
        WhyGrey(preSrOn ? kNotBefore : !crossfade ? "Only with \"Smooth model updates\"." : nullptr);
    }

    if (config->DlssNrCacheGuided.has_value())
    {
        bool guided = config->DlssNrCacheGuided.value_or_default();

        if (ImGui::Checkbox("Guided filter", &guided))
            config->DlssNrCacheGuided = guided;

        HelpMarker("On frames without the model, the carried edit is rebuilt from the frame itself,"
                   "\nwindow by window, so it only keeps structure where the frame has some: the outline"
                   "\nof something that moved away has nothing to hold on to. Blended in by how far the"
                   "\nedit has travelled -- standing still nothing changes."
                   "\n\nOff by default: on top of the fingerprint it measured slightly less faithful.");

        if (guided)
        {
            ScopedIndent guidedIndent {};
            float strength = config->DlssNrCacheGuidedStrength.value_or_default();

            if (ImGui::SliderFloat("Guided strength", &strength, 0.0f, 1.0f, "%.2f"))
                config->DlssNrCacheGuidedStrength = std::clamp(strength, 0.0f, 1.0f);
        }
    }

    if (config->DlssNrCacheAging.has_value())
    {
        bool aging = config->DlssNrCacheAging.value_or_default();

        if (ImGui::Checkbox("Aging", &aging))
            config->DlssNrCacheAging = aging;

        HelpMarker("The carried detail fades with the motion it has been through, toward the edit's"
                   "\nbroad part; the model's next run brings it back. A still camera does not age it,"
                   "\nso nothing pulses standing still."
                   "\n\nOff by default: on top of the fingerprint it measured slightly less faithful.");

        if (aging)
        {
            ScopedIndent agingIndent {};
            float halfLife = config->DlssNrCacheAgeHalfLife.value_or_default();

            if (ImGui::SliderFloat("Half-life", &halfLife, 1.0f, 32.0f, "%.1f frames of motion",
                                   ImGuiSliderFlags_Logarithmic))
                config->DlssNrCacheAgeHalfLife = std::clamp(halfLife, 0.5f, 64.0f);

            bool neutral = config->DlssNrCacheAgeNeutral.value_or_default();

            if (ImGui::Checkbox("Fade the whole edit", &neutral))
                config->DlssNrCacheAgeNeutral = neutral;

            HelpMarker("Fades all of the edit toward none rather than only its detail. Stronger"
                       "\nagainst trails, but the effect then visibly breathes while moving.");
        }
    }
}

// Model cadence: how often the model runs as the camera moves or stands still.
static void GroupCadence(Config* config)
{
    if (CacheNeeded(config))
        return;

    const bool adaptive = config->DlssNrCacheAdaptive.value_or_default();

    if (!adaptive)
        ImGui::TextDisabled("Needs Adapt to motion (Quick setup).");

    if (!adaptive)
        ImGui::BeginDisabled();

    bool bySpeed = config->DlssNrCacheAdaptiveSpeed.value_or_default();

    if (ImGui::Checkbox("Follow the camera's speed", &bySpeed))
        config->DlssNrCacheAdaptiveSpeed = bySpeed;

    HelpMarker("With Adapt to motion: the model runs at the interval set above while the view moves"
               "\nat an ordinary pace, and sooner in proportion as it moves faster, down to the"
               "\nshortest interval below. It also runs at once when the fast-motion threshold of"
               "\nthe frame has lost its carried edit. Standing still it runs less, up to 1 in 8."
               "\nOff is the three-regime cadence.");

    if (bySpeed)
    {
        ScopedIndent speedIndent {};
        int minimum = (int) config->DlssNrCacheAdaptiveMin.value_or_default();

        if (ImGui::SliderInt("Shortest interval", &minimum, 1, 8))
            config->DlssNrCacheAdaptiveMin = (uint32_t) std::clamp(minimum, 1, 16);

        HelpMarker("1 lets the model run every frame -- the stock look -- when the camera moves"
                   "\nfast enough.");

        float priority = config->DlssNrCacheMotionPriority.value_or_default();

        if (ImGui::SliderFloat("Motion priority", &priority, 0.0f, 1.0f,
                               priority <= 0.0f ? "off" : "%.2f"))
            config->DlssNrCacheMotionPriority = std::clamp(priority, 0.0f, 1.0f);

        HelpMarker("Ghosting only exists in motion. Higher runs the model far sooner as soon as the"
                   "\ncamera moves -- down to the shortest interval above -- while a still or slow view"
                   "\nkeeps the long one, where carrying the edit costs nothing in quality."
                   "\n\nWith 8 frames between runs, priority 1 and shortest interval 1-2: the stock"
                   "\nlook when moving (measured on Control captures: effect kept 89% at 8 frames,"
                   "\n94% at 2), the cost of 8 frames standing still.");

        float budget = config->DlssNrCacheBudgetMs.value_or_default();

        if (ImGui::SliderFloat("GPU budget", &budget, 0.0f, 12.0f, budget <= 0.0f ? "off" : "%.1f ms"))
            config->DlssNrCacheBudgetMs = std::clamp(budget, 0.0f, 100.0f);

        HelpMarker("The most DLSS 5 may cost per frame on average. The interval never goes shorter"
                   "\nthan this allows -- from the measured cost of a frame with the model and"
                   "\nwithout it -- and motion priority spends the budget where the picture moves."
                   "\nPredictable frame rate, the best look it can buy. Off by default.");

        int stillMax = (int) config->DlssNrCacheStillMax.value_or_default();

        if (ImGui::SliderInt("Longest interval standing still", &stillMax, 4, 16))
            config->DlssNrCacheStillMax = (uint32_t) std::clamp(stillMax, 4, 16);

        HelpMarker("When the camera stands still nothing ghosts: dialogue, aiming, standing about can"
                   "\nrun the model this rarely. 8 is as before.");

        bool stillHold = config->DlssNrCacheStillHold.value_or_default();

        if (ImGui::Checkbox("Hold the still interval", &stillHold))
            config->DlssNrCacheStillHold = stillHold;

        HelpMarker("A still view is never quite motionless: a character breathes, papers and debris"
                   "\ndrift, and their motion crosses the standing-still threshold now and then. On,"
                   "\nthe still interval holds until the view clearly moves (three times the speed it"
                   "\nentered at). Off is one threshold, as before: in Control, Balanced standing still"
                   "\nran the model on 44% of frames instead of 25%.");
    }

    if (!adaptive)
        ImGui::EndDisabled();
}

// Colour and white point: how the frame is mapped for the model, and how its answer comes back.
static void GroupColour(Config* config)
{
    ImGui::TextDisabled("The model was trained on finished, sRGB-encoded frames. The upscaler's\n"
                        "output is not one: it is linear and open-ended. These decide how it is\n"
                        "mapped into something the model recognises. A frame the game reports as\n"
                        "already tone-mapped is passed over untouched and none of this applies.");

    {
    // Logarithmic, because the useful range is not linear. A quarter to 240: the low end because
    // a frame the game already tone mapped wants roughly 1, the high end because there is no
    // principled ceiling -- this is a divisor on an open-ended linear buffer, and how far up a
    // given game needs to go is a property of that game's exposure, not of anything we can bound.
    // One tester was still improving at 100. A linear slider over that span would spend nine
    // tenths of its travel on values nobody needs and never reach the ones they do.
    // One dropdown, because there is one answer.
    //
    // This was two checkboxes that could both be on, and every attempt to stop that was a patch
    // on a shape that should not have existed. Greying deadlocked -- each disabled the other, so
    // once both were set the only way out was a button the notice never mentioned. Clearing
    // worked but silently undid a setting somebody had made. Both were ways to stop an illegal
    // state being REACHED; a single choice cannot reach it, because there is only one value to
    // be in.
    //
    // Each option also says whether it can actually do anything in THIS game, in colour, so the
    // choice is made on what is available rather than on what sounds best.
    {
        const auto ex = DlssNr::GameExposureStatus();
        const bool vk = DlssNr::IsRunningVk();
        const bool haveExposure = vk ? DlssNr::ExposureOfferedVk() : ex.everOffered;

        const float anchorNow = DlssNr::ExposureScan::BestValue();
        const bool haveAnchor = !DlssNr::ExposureScan::Anchors().empty();

        static const char* sourceNames[] = { "Paper white only", "The game's own exposure",
                                             "A buffer the scan found", "Automatic (measured from the frame)" };

        int source = (int) config->DlssNrWhitePointSource.value_or_default();

        if (source < 0 || source > 3)
            source = 0;

        if (ImGui::Combo("White point from", &source, sourceNames, IM_ARRAYSIZE(sourceNames)))
        {
            config->DlssNrWhitePointSource = (uint32_t) source;

            // Nothing else to set. The scan asks the source whether it is wanted, so choosing
            // it here is the whole of switching it on -- there is no second flag to keep in
            // step, and so no way for the two to disagree.
        }

        HelpMarker("Where the number that divides the frame comes from."
                       "\n\nPaper white only -- the slider below and nothing else. Right for a"
                       "\ngame whose exposure never moves, wrong the moment it does: one"
                       "\nconstant cannot serve a cave and a field."
                       "\n\nThe game's own exposure -- read from the texture the game hands"
                       "\nthe upscaler. The best source there is, because it is decided"
                       "\nupstream and nothing this pass does can move it. Not every game"
                       "\nsupplies one."
                       "\n\nA buffer the scan found -- for games that compute an exposure and"
                       "\nnever pass it on. A GUESS: candidates are matched by shape, and in"
                       "\nGTA V the best one tracks the real exposure but at its own scale,"
                       "\nwhich the anchor's ratio cancels. Needs anchoring once, and checking"
                       "\nafterwards.");

        // Availability, in colour, for the option currently chosen.
        if (source == 3 && !vk)
        {
            bool follow = config->DlssNrAutoFollowsGameExposure.value_or_default();

            if (ImGui::Checkbox("Follow the game's exposure when it gives one", &follow))
                config->DlssNrAutoFollowsGameExposure = follow;

            HelpMarker("Some games adapt their own exposure (eyes adjusting from a cave to daylight) and"
                       "\nhand it to the upscaler. Measuring the frame on top of that is two adaptations on"
                       "\none picture, and the brightness pumps -- Red Dead Redemption 2 in HDR."
                       "\nOn: such games use their own exposure, the others are measured as before."
                       "\nOff: always measured from the frame.");
        }

        if (source == 3 && ex.autoFollowing && ex.exposure > 1e-6f)
        {
            const float trim = std::clamp(config->DlssNrWhitePointTrim.value_or_default(), 0.25f, 4.0f);
            ImGui::TextColored(ImVec4(0.45f, 0.8f, 0.45f, 1.0f),
                               "Following the game's exposure %.4f  ->  white point %.2f", ex.exposure,
                               ex.preExposure / ex.exposure * trim);
        }
        else if (source == 3)
        {
            const float wp = DlssNr::AutoWhitePoint();

            if (wp > 0.0f)
                ImGui::TextColored(ImVec4(0.45f, 0.8f, 0.45f, 1.0f),
                                   "Scene average  ->  white point %.2f (adapting toward %.2f)", wp,
                                   DlssNr::AutoWhiteMeasured());
            else
                ImGui::TextDisabled("Measuring the scene...");
        }
        else if (source == 1)
        {
            if (!vk && ex.seenFrames == 0)
                ImGui::TextDisabled("Waiting for a frame...");
            else if (!haveExposure)
                ImGui::TextColored(ImVec4(0.9f, 0.6f, 0.25f, 1.0f),
                                   "This game supplies no exposure -- paper white is in use. Try "
                                   "the scan instead.");
            else if (!vk && ex.unreliable)
                ImGui::TextColored(ImVec4(0.9f, 0.6f, 0.25f, 1.0f),
                                   "This game's \"exposure\" jumps by thousands of times, so it is not "
                                   "one -- ignored, paper white is in use.");
            else if (vk)
                ImGui::TextColored(ImVec4(0.45f, 0.8f, 0.45f, 1.0f),
                                   "This game supplies an exposure and it is being read.");
            else if (ex.exposure > 1e-6f)
            {
                const float trim =
                    std::clamp(config->DlssNrWhitePointTrim.value_or_default(), 0.25f, 4.0f);
                ImGui::TextColored(ImVec4(0.45f, 0.8f, 0.45f, 1.0f),
                                   "Game exposure %.4f  ->  white point %.2f%s", ex.exposure,
                                   ex.preExposure / ex.exposure * trim,
                                   ex.offeredNow ? "" : Lang::T("  (held: absent this frame)"));
            }
            else
                ImGui::TextDisabled("Reading the exposure...");
        }
        else if (source == 2)
        {
            // "Nothing found" and "found several, none of them moving" are different states,
            // and this said the first for both. In GTA V the log carried eight candidates while
            // the panel claimed there were none, which reads as the scan being broken when what
            // it actually needs is for the light to change.
            if (anchorNow <= 0.0f)
            {
                const unsigned int watching = (unsigned int) DlssNr::ExposureScan::Report().size();

                if (watching == 0)
                    ImGui::TextColored(ImVec4(0.9f, 0.6f, 0.25f, 1.0f),
                                       "Nothing in this game is shaped like an exposure.");
                else
                    ImGui::TextColored(ImVec4(0.9f, 0.6f, 0.25f, 1.0f),
                                       "Watching %u, none moving yet -- go between light and shade.",
                                       watching);
            }
            else if (!haveAnchor)
                ImGui::TextColored(ImVec4(0.9f, 0.6f, 0.25f, 1.0f),
                                   "Found one. Set paper white below until the picture looks "
                                   "right, then press Anchor here.");
            // Once anchored, the scan -> white point readout sits above the sliders below; it is
            // not repeated up here.
        }
        else if (haveExposure)
        {
            ImGui::TextColored(ImVec4(0.45f, 0.8f, 0.45f, 1.0f),
                               "This game supplies an exposure -- the option above would use it.");
        }
    }






    // A measured suggestion for paper white used to sit here and has been withdrawn.
    //
    // It took the 90th percentile of per-tile peak luminance from the untouched frame, which is a
    // statement about scene content rather than about the buffer's scale. In Nioh 3, where the
    // right answer is about 240, it offered 8 -- because most tiles are shadow and the percentile
    // sits wherever most tiles are. The guard meant to catch that compared each tile against the
    // frame's own brightest, which is scale-free and therefore passes on a black screen: the same
    // relative-threshold mistake the white point meter was removed for, made a second time.
    //
    // A wrong number offered confidently is worse than no number, so nothing is offered. What
    // replaces it has to be a measurement of the game's own exposure rather than of its scenery:
    // the exposure texture where a game supplies one, and otherwise the ratio between the
    // scene-referred buffer and the finished frame, which is that exposure by definition.

    // Two controls, not one control with two meanings.
    //
    // These are different quantities. The manual path wants an absolute divisor on an open-ended
    // linear buffer -- Nioh 3 needs about 240 -- and the exposure path wants a multiplier on a
    // number the game already supplied, where 1 is correct and anything far from it says the read
    // is wrong rather than that somebody prefers it.
    //
    // They used to share one stored value, narrowed to 0.25..4 when the toggle was on. That kept
    // a ruinous value unreachable but left two worse problems: moving the slider in one mode
    // silently destroyed the number found in the other, and there was no way back to "just take
    // the game's answer" short of knowing that the number for it was 1. Separate values fix both.
    // Switching modes is now non-destructive in both directions.
    // The trim belongs to both automatic sources, since both end in "the game's number times a
    // little". Only the manual source gets the absolute slider.
    // One slider per source, each remembering its own number.
    //
    // A trim on the game's exposure and a trim on a buffer the scan found are trims on different
    // things, and a value found against one means nothing against the other. Sharing them meant
    // changing source silently carried a number across, so a picture that had been tuned came
    // back wrong for a reason nothing on screen explained.
    //
    // The scan before it is anchored is the exception, and it has to be: anchoring captures an
    // absolute white point, so there must be an absolute slider to set. Showing a trim there
    // asked people to "set paper white below" next to a control that was not paper white.
    const int wpSource = (int) config->DlssNrWhitePointSource.value_or_default();

    // Which anchor row the paper-white slider edits, or -1 for the live unanchored point. Menu-
    // local and not persisted; the anchor block below sets it when a row is clicked. Declared
    // here because both the slider (this block) and the table (below) read it in the same frame.
    static int selectedAnchor = -1;
    auto anchors = DlssNr::ExposureScan::Anchors();
    if (selectedAnchor >= (int) anchors.size())
        selectedAnchor = -1;

    if (wpSource == 2)
    {
        const bool editingRow = selectedAnchor >= 0 && selectedAnchor < (int) anchors.size();

        // The single scan -> white point readout, above the sliders it explains.
        if (!anchors.empty())
        {
            const float liveScan = DlssNr::ExposureScan::BestValue();

            if (liveScan > 0.0f)
            {
                const float w = DlssNr::ExposureScan::AnchoredWhitePoint(
                    liveScan, config->DlssNrScanInverted.value_or_default(),
                    config->DlssNrScanTrim.value_or_default());

                ImGui::TextColored(ImVec4(0.45f, 0.8f, 0.45f, 1.0f),
                                   "Scan %.5f  ->  white point %.2f   (%u point%s)", liveScan, w,
                                   (unsigned) anchors.size(), anchors.size() == 1 ? "" : "s");
            }
        }

        // Paper white shows only when there is a point to set: before the first anchor, or when a
        // row is selected to edit. Once points exist and none is selected, the white point is fixed
        // by the anchors and only the trim adjusts the live picture -- so the trim takes the
        // slider's place, the same shape as the game-exposure source.
        const bool showPaperWhite = anchors.empty() || editingRow;

        if (showPaperWhite)
        {
            float pw = editingRow ? anchors[selectedAnchor].white
                                  : config->DlssNrWhitePointScale.value_or_default();

            char lbl[96];
            if (editingRow)
                snprintf(lbl, sizeof(lbl), Lang::T("Paper white (editing point %d)"), selectedAnchor + 1);
            else
                snprintf(lbl, sizeof(lbl), "Paper white");

            if (ImGui::SliderFloat(lbl, &pw, 0.25f, 2000.0f, "%.2fx", ImGuiSliderFlags_Logarithmic))
            {
                if (editingRow)
                {
                    DlssNr::ExposureScan::AnchorSetWhite(selectedAnchor, pw);
                    config->DlssNrScanAnchors = DlssNr::ExposureScan::SerializeAnchors();
                }
                else
                    config->DlssNrWhitePointScale = pw;
            }

            HelpMarker("The white point for the selected calibration point, or -- with no row"
                           "\nselected -- the value the next Anchor press captures."
                           "\n\nSet it until the picture looks right here, then Anchor. Move to very"
                           "\ndifferent light and do it again: two points fix the buffer's real"
                           "\nrelationship and the white point holds between them. Click a row below"
                           "\nto come back and adjust that point; click it again to let go.");
        }

        // The trim multiplies the interpolated result, and in the steady state it is the control
        // that stands in for paper white: adjust it until the picture looks right in the current
        // light, then Anchor bakes that trimmed value into a new point and resets the trim to 1.
        if (!anchors.empty())
        {
            float trim = config->DlssNrScanTrim.value_or_default();

            if (ImGui::SliderFloat("Trim (x the scan)", &trim, 0.25f, 4.0f, "%.2fx",
                                   ImGuiSliderFlags_Logarithmic))
                config->DlssNrScanTrim = std::clamp(trim, 0.25f, 4.0f);

            ImGui::SameLine();

            if (ImGui::SmallButton("Reset##scantrim"))
                config->DlssNrScanTrim = 1.0f;

            HelpMarker("A multiplier on the scan's white point, and the control you adjust between"
                           "\nanchor points: dial it until the picture looks right in the current"
                           "\nlight, then press Anchor here -- it captures the trimmed value as a new"
                           "\npoint and resets the trim to 1.");
        }
    }
    else if (wpSource == 3)
    {
        float trim = config->DlssNrWhitePointTrim.value_or_default();

        if (ImGui::SliderFloat("Trim (x the measured scene)", &trim, 0.25f, 4.0f, "%.2fx",
                               ImGuiSliderFlags_Logarithmic))
            config->DlssNrWhitePointTrim = std::clamp(trim, 0.25f, 4.0f);

        ImGui::SameLine();

        if (ImGui::SmallButton("Reset##autotrim"))
            config->DlssNrWhitePointTrim = 1.0f;

        HelpMarker("The white point follows the scene: its average brightness, measured on the frame"
                   "\nbefore Neural Rendering touches it, sets where white is, and eases over about"
                   "\nhalf a second like an eye adapting. Bright exteriors and dark interiors each get"
                   "\nthe value that suits them, which no single paper white can -- high enough for"
                   "\ndaylight, a fixed one shows the model a black picture indoors, and the model"
                   "\nanswers that with speckle that flickers."
                   "\n\nThis multiplies the measured value: above 1 the model sees a darker picture"
                   "\n(highlights keep more detail), below 1 a brighter one.");
    }
    else if (wpSource == 1)
    {
        const bool ofScan = false;

        float trim = ofScan ? config->DlssNrScanTrim.value_or_default()
                            : config->DlssNrWhitePointTrim.value_or_default();

        if (ImGui::SliderFloat(ofScan ? "Trim (x the scan)" : "Trim (x the game's exposure)", &trim,
                               0.25f, 4.0f, "%.2fx", ImGuiSliderFlags_Logarithmic))
        {
            if (ofScan)
                config->DlssNrScanTrim = std::clamp(trim, 0.25f, 4.0f);
            else
                config->DlssNrWhitePointTrim = std::clamp(trim, 0.25f, 4.0f);
        }

        ImGui::SameLine();

        // Deliberately always present rather than greyed at 1. The point of it is that the safe
        // value is one click away without having to know what the safe value is.
        if (ImGui::SmallButton("Reset##wptrim"))
        {
            if (ofScan)
                config->DlssNrScanTrim = 1.0f;
            else
                config->DlssNrWhitePointTrim = 1.0f;
        }

        HelpMarker("A multiplier on the exposure the game supplied. 1.00x takes its number"
                       "\nexactly, and that is the right answer here."
                       "\n\nThis is not a fudge factor. If a game needs the trim far from 1 to look"
                       "\nright, that is evidence the exposure being read is wrong for that game,"
                       "\nnot that the game wants trimming. Somewhere around 0.8 to 1.25 is honest"
                       "\ntuning; reaching for 4 means something upstream is broken and the trim is"
                       "\nhiding it."
                       "\n\nYour manual paper white is kept separately and comes back untouched if"
                       "\nyou switch the option above off.");
    }
    else
    {
        // Logarithmic, because the useful range is not linear. A quarter to 2000: the low end
        // because a frame the game already tone mapped wants roughly 1, the high end because
        // there is no principled ceiling -- this is a divisor on an open-ended linear buffer, and
        // how far up a given game needs to go is a property of that game's exposure rather than
        // of anything that can be bounded here. One tester was still improving at 100.
        float wpScale = config->DlssNrWhitePointScale.value_or_default();

        if (ImGui::SliderFloat("Paper white", &wpScale, 0.25f, 2000.0f, "%.2fx",
                               ImGuiSliderFlags_Logarithmic))
            config->DlssNrWhitePointScale = wpScale;

    HelpMarker("What the frame is divided by before the model sees it. There is no other white"
                   "\npoint; this is the whole of it."
                   "\n\nThe model was trained on finished frames where white sits at 1. The"
                   "\nupscaler's output is linear and open-ended, so something has to say where"
                   "\nwhite is -- and where the game's DLSS buffer is linear HDR, that number is"
                   "\nrarely anywhere near 1. Measured in Monster Hunter Wilds it takes 16 or more"
                   "\nbefore the model's detail reaches the frame at all, and the value that suits"
                   "\na shaded camp is still too small for the same game out in daylight."
                   "\n\nToo low and almost every pixel trips the soft knee: the model is shown a"
                   "\nflat near-white picture, its answer is scaled away, and only its hue"
                   "\nsurvives -- which reads as a colour cast rather than as lost detail. Too"
                   "\nhigh and it is shown an underexposed one, its answer degrades, and this same"
                   "\nnumber multiplies that error on the way out."
                   "\n\nRaise it until the picture stops improving. Past that point it does not"
                   "\nplateau, it gets worse in the other direction."
                   "\n\nThis was once a multiplier on a measured white point. The measurement is"
                   "\ngone: it read scene brightness rather than where white belongs, handed the"
                   "\nmodel a picture three times too dark, and left the highlight path nothing to"
                   "\ngive back."
                   "\n\nAt strength zero the frame is still bit-identical whatever this says.");
    }

    // Highlight guard, directly under the white point / trim -- it bounds the model's edit and
    // belongs with the exposure controls it works alongside.
    float maxRatio = config->DlssNrMaxRatio.value_or_default();
    if (ImGui::SliderFloat("Highlight guard", &maxRatio, 1.0f, 8.0f, "%.1fx"))
        config->DlssNrMaxRatio = maxRatio;

    ImGui::SameLine();
    if (ImGui::SmallButton("Reset##guard"))
        config->DlssNrMaxRatio = 2.0f;

    HelpMarker("The most the pass may move any pixel, as a multiple of what it already was, in"
                   "\nboth directions -- a pixel may not be brightened past this nor darkened past"
                   "\nits reciprocal. Lights are where the model has least to say and rescaling its"
                   "\nanswer does the most damage; 2x leaves detail intact while stopping a strip"
                   "\nlight turning into a string of coloured cells. Raise it only if bright areas"
                   "\nlook clipped.");

    // Directly under the white point, because that is the number it moves and the number the
    // anchor captures. It used to sit under Inspect, a whole section away from the slider it
    // reads, which left "Anchor here" looking like a control for something else entirely.
    {
        // No checkbox here any more.
        //
        // The dropdown above says whether the scan is the white point's source, and that is
        // the only reason anybody using this would want it running. A second control could
        // only agree with the dropdown or contradict it, and both were on offer: it began as
        // a redundant question and became a way to switch off the thing the chosen source
        // depended on.
        //
        // The ini key survives as a developer override for the one case a user has no reason
        // to want -- running the scan in a game that supplies a REAL exposure, so the log can
        // compare the two. That is validation, and validation does not need a widget.
        //
        // Worth keeping written down, since the panel no longer says it: the scan matches
        // buffers by SHAPE, and shape is a weak filter. In GTA V -- a game that supplies a
        // real exposure, so the right answer sat visible beside it -- the best candidate was
        // a 1x1 R32_FLOAT that climbed in a straight line for seventeen minutes while the
        // true exposure held still. Their ratio moved 14x. That is an accumulator, not an
        // eye adaptation.

            // Only where it means something. The lamp reads the scan, so offering it beside a
            // white point that comes from the game's own exposure is offering a control that
            // cannot light up.
            bool meter = config->DlssNrScanMeter.value_or_default();

            if (config->DlssNrWhitePointSource.value_or_default() == 2 &&
                ImGui::Checkbox("Show the light meter on screen", &meter))
                config->DlssNrScanMeter = meter;

            HelpMarker("A lamp in the corner: red for dark, green for full light, and the"
                           "\nshades between, with the reading beside it."
                           "\n\nIt is how you see at a glance that the scan is TRACKING rather"
                           "\nthan merely running. Walk into shade and it should slide toward"
                           "\nred; step out and it should go green. If it moves the wrong way,"
                           "\nthat is what the setting above is for."
                           "\n\nPurely a readout. It changes nothing.");

        // Shown when the scan is actually running, whichever way it got switched on.
        if (DlssNr::ExposureScan::Scanning())
        {
            // Anchoring: one press, then it never needs touching again.
            //
            // The absolute white point cannot come out of a buffer whose units are unknown.
            // Every value AFTER the first can: only the ratio against the anchor is used, so
            // whatever the number means, it cancels. That is why this is a button and not a
            // measurement -- the one thing a person can supply that no amount of cleverness
            // can is "this looks right to me".
            int which = 0;
            float low = 0.0f, high = 0.0f;
            const float live = DlssNr::ExposureScan::BestValue(&which, &low, &high);

            const bool isSource = config->DlssNrWhitePointSource.value_or_default() == 2;

            // Anchor captures (currentScan, currentPaperWhite) and ADDS a row -- it does not
            // replace. One row is the old single-anchor ratio law; add a second in different
            // light and the white point is interpolated between the points, so it holds across
            // the whole range instead of only near one anchor. Greyed unless the scan is the
            // chosen source and it currently has a value to capture.
            ImGui::BeginDisabled(live <= 0.0f || !isSource);

            if (ImGui::Button("Anchor here"))
            {
                // What to capture. Before the first point, the paper white above (an absolute value
                // with the wide range a fresh game needs). After that, the EFFECTIVE white point the
                // picture is showing right now -- the interpolated value times the Trim the user just
                // dialed in -- so a second point in different light captures the trimmed look, not a
                // frozen paper white (which would make two equal whites and a flat, non-tracking
                // curve). The trim is reset afterwards: the new point, which the picture now passes
                // through exactly, must not be multiplied by it a second time.
                const float captureWhite =
                    anchors.empty()
                        ? std::max(0.01f, config->DlssNrWhitePointScale.value_or_default())
                        : std::max(0.01f, DlssNr::ExposureScan::AnchoredWhitePoint(
                                              live, config->DlssNrScanInverted.value_or_default(),
                                              config->DlssNrScanTrim.value_or_default()));

                if (DlssNr::ExposureScan::AnchorAdd(live, captureWhite))
                {
                    config->DlssNrScanAnchors = DlssNr::ExposureScan::SerializeAnchors();
                    config->DlssNrScanTrim = 1.0f;
                    selectedAnchor = -1;
                }
            }

            ImGui::EndDisabled();

            HelpMarker("Make the picture look right, then press this -- it captures the current look"
                           "\nas a point. For the first point use the Paper white slider above; for"
                           "\nevery point after, move to different light and use the Trim, which the"
                           "\nAnchor then bakes into a new point."
                           "\n\nThe first press calibrates one point -- the white point then"
                           "\nfollows the scan by ratio from there, as before. Walk into very"
                           "\ndifferent light, set paper white again, and press it again: the"
                           "\nsecond point pins down the buffer's real curve and everything"
                           "\nbetween the two is right, not just near one anchor. Up to eight."
                           "\n\nThe table is per game and shareable: one person calibrates a game"
                           "\nand the numbers are the same for everyone who takes the profile.");

            if (!isSource)
                ImGui::TextDisabled("(the scan is only watching -- the white point above comes "
                                    "from somewhere else)");

            if (!anchors.empty())
            {
                // The row nearest the live scan value (in log space) is the one driving the
                // picture right now; mark it so the user can see which calibration is in effect.
                int active = 0;
                float bestDist = 1e30f;
                const float liveLog = std::log(std::max(live, 1e-6f));

                for (size_t i = 0; i < anchors.size(); ++i)
                {
                    const float d =
                        std::fabs(std::log(std::max(anchors[i].scan, 1e-6f)) - liveLog);
                    if (d < bestDist)
                    {
                        bestDist = d;
                        active = (int) i;
                    }
                }

                for (size_t i = 0; i < anchors.size(); ++i)
                {
                    ImGui::PushID((int) i);

                    // Delete first, so its click is never swallowed by the row-wide Selectable.
                    if (ImGui::SmallButton("x"))
                    {
                        DlssNr::ExposureScan::AnchorRemove((int) i);
                        config->DlssNrScanAnchors = DlssNr::ExposureScan::SerializeAnchors();
                        if (selectedAnchor == (int) i)
                            selectedAnchor = -1;
                        else if (selectedAnchor > (int) i)
                            --selectedAnchor;
                        ImGui::PopID();
                        continue;
                    }

                    ImGui::SameLine();

                    const bool sel = (int) i == selectedAnchor;
                    char row[96];
                    snprintf(row, sizeof(row), "%s scan %.4f  ->  white %.2f%s",
                             ((int) i == active && isSource) ? ">" : "  ", anchors[i].scan,
                             anchors[i].white, sel ? "   [editing]" : "");

                    // Click selects the row (slider edits it); click again deselects (slider
                    // returns to the live unanchored point).
                    if (ImGui::Selectable(row, sel))
                        selectedAnchor = sel ? -1 : (int) i;

                    ImGui::PopID();
                }

                ImGui::TextDisabled("Click a row to edit it with the slider above; click it again"
                                    " to control the live point. > is the point in use now.");
            }

            // The direction flag only means anything with a single point; with two or more the
            // direction the white point moves is already fixed by the data.
            if (anchors.size() == 1)
            {
                bool inverted = config->DlssNrScanInverted.value_or_default();
                if (ImGui::Checkbox("The number runs the other way", &inverted))
                    config->DlssNrScanInverted = inverted;

                HelpMarker("Flip this if the picture gets worse in the direction it should be"
                               "\ngetting better. Most engines store an exposure that falls as"
                               "\nthe scene brightens; some store its reciprocal, and a buffer"
                               "\nfound by shape does not say which. Add a second anchor point in"
                               "\ndifferent light and this is decided for you, so it disappears.");
            }

            // The scan -> white point readout is shown above the sliders now, not here.

            // Everything below is read-out rather than control: what the scan is looking at and
            // how to tell whether it found the right thing. Folded away because the two decisions
            // that matter -- anchor, and which way the number runs -- are above it.
            if (ImGui::TreeNode("Advanced"))
            {

                const auto found = DlssNr::ExposureScan::Report();
                const char* why = DlssNr::ExposureScan::Status();

                if (found.empty())
                {
                    ImGui::TextDisabled("%s", why != nullptr && why[0] != 0
                                                  ? why
                                                  : "nothing matched yet.");
                }
                else
                {
                    for (size_t i = 0; i < found.size(); ++i)
                    {
                        const auto& c = found[i];

                        if (c.reads == 0)
                        {
                            ImGui::TextDisabled("%zu. %s -- not read yet", i + 1, c.shape.c_str());
                            continue;
                        }

                        // Moving is the whole signal, so it is the thing that is coloured.
                        ImGui::TextColored(c.moves ? ImVec4(0.45f, 0.8f, 0.45f, 1.0f)
                                                   : ImVec4(0.6f, 0.6f, 0.6f, 1.0f),
                                           "%zu. %s = %.5f  (seen %.5f..%.5f) %s", i + 1,
                                           c.shape.c_str(), c.latest, c.lowest, c.highest,
                                           Lang::T(c.moves ? "MOVES" : "flat so far"));
                    }

                    ImGui::TextDisabled("Walk from shade into daylight. A real exposure moves.");
                    ImGui::TextDisabled("One that only ever climbs is a counter, not an exposure.");
                }

                ImGui::TreePop();
            }
        }
    }


    }

    // Experimental. 0 off (soft knee), 1 Neutwo + our composition, 2 Neutwo + pure-inverse replace,
    // 3 hybrid+composed, 4 hybrid+replace (identity midtones + unclipped highlights). Always shown.
    static const char* reversibleNames[] = { "Off (soft knee)", "Neutwo proxy + composed",
                                             "Neutwo proxy + replace", "Hybrid proxy + composed",
                                             "Hybrid proxy + replace" };
    int reversible = (int) config->DlssNrReversibleMode.value_or_default();
    if (reversible < 0 || reversible > 4)
        reversible = 0;
    if (ImGui::Combo("Reversible proxy (experimental)", &reversible, reversibleNames,
                     IM_ARRAYSIZE(reversibleNames)))
        config->DlssNrReversibleMode = (uint32_t) reversible;

    HelpMarker("What the model is shown, and how its answer comes back."
                   "\n\nOff (soft knee): the default. It rolls highlights off so hard the model"
                   "\ncannot resolve detail in them -- fine in soft-lit scenes, weak in bright ones."
                   "\n\nNeutwo composed: an unclipped curve so the model sees highlight detail, then"
                   "\neverything above (Detail/Colour strength, highlight guard, palette). It wins in"
                   "\nbright scenes, but the curve compresses MIDTONES too, so in soft-lit content it"
                   "\ncan be worse than Off. It also shifts paper white -- re-check it when you switch."
                   "\n\nHybrid composed: the best of both, and the one to use. Identity in the"
                   "\nmidtones -- as good as Off there -- and the unclipped roll only in the"
                   "\nhighlights, so it recovers the detail Off crushes without giving up the"
                   "\nmidtones Neutwo does. It barely shifts paper white."
                   "\n\nReplace: the raw model straight back through the exact inverse, none of the"
                   "\ncomposition -- no guard, no palette, no strengths. Gorgeous where there are no"
                   "\nbright lights, but they FLASH in motion. A reference, not a daily setting."
                   "\n\nHybrid replace: the raw model like Replace, but on the hybrid curve -- the"
                   "\ndecode is identity in the midtones, so the flashing is confined to genuine"
                   "\nbright highlights instead of everywhere. Most of Replace's detail, far more"
                   "\nstable. If you love the Replace look but the flicker bothers you, use this."
                   "\n\nOff is byte-identical to before.");
}

// Benchmark: vanilla against optimised, with captures and a report.
static void GroupBenchmark(Config* config)
{
    {
        static bool includeOff = true;
        static bool includeOther = true;
        static bool includeStyles = false;
        static bool includePasses = false;
        static bool captures = true;
        const auto bs = DlssNr::GetBenchmarkStatus();

        if (!bs.active)
        {
            if (ImGui::Button("Run the benchmark"))
                DlssNr::StartBenchmark(includeOff, includeOther, captures, includeStyles, includePasses);

            ImGui::SameLine();
            ImGui::Checkbox("NR off too", &includeOff);
            ImGui::SameLine();
            ImGui::Checkbox(config->DlssNrPreSr.value_or_default() ? "After-upscaler too" : "Pre-SR too",
                            &includeOther);
            ImGui::SameLine();
            ImGui::Checkbox("Captures", &captures);

            ImGui::Checkbox("The 3 styles", &includeStyles);
            ImGui::SameLine();
            ImGui::Checkbox(config->DlssNrPasses.value_or_default() > 1 ? "1 pass too" : "2 passes too", &includePasses);
        }
        else
        {
            if (bs.capturing)
                ImGui::Text("Step %d/%d: %s - capturing", bs.step + 1, bs.steps, Lang::T(DlssNr::BenchmarkPhaseName(bs.phase)));
            else
                ImGui::Text("Step %d/%d: %s %s (%.0f%%)", bs.step + 1, bs.steps,
                            Lang::T(DlssNr::BenchmarkPhaseName(bs.phase)), bs.warmingUp ? Lang::T("- warming up") : "",
                            100.0f * bs.phaseProgress);

            ImGui::SameLine();

            if (ImGui::SmallButton("Cancel##bench"))
                DlssNr::CancelBenchmark();
        }

        HelpMarker("Runs the same scene one mode after the other -- Neural Rendering off, vanilla (the"
                   "\nmodel every frame, as OptiScaler ships it), your settings, and your settings at the"
                   "\nother placement (before the upscaler if yours run after it, after it if yours run"
                   "\nbefore) -- 3 s to settle and 8 s measured each, then a capture: a"
                   "\npicture of the frame and how much it flickers over 10 frames."
                   "\n\nStand still and close the menu while it runs: what is on screen changes the numbers"
                   "\nmore than anything, and the flicker figure needs a still camera."
                   "\n\nThe result opens as a page: dlssnr-benchmark.html beside OptiScaler always shows the"
                   "\nlatest, with the pictures side by side. Frames are the ones the game renders --"
                   "\nframe generation is left out on purpose.");

        const auto& vanilla = bs.results[1];

        if (ImGui::BeginTable("dlssnr-bench", 6, ImGuiTableFlags_Borders | ImGuiTableFlags_SizingFixedFit))
        {
            ImGui::TableSetupColumn("Mode");
            ImGui::TableSetupColumn("FPS");
            ImGui::TableSetupColumn("1% low");
            ImGui::TableSetupColumn("NR pass");
            ImGui::TableSetupColumn("vs vanilla");
            ImGui::TableSetupColumn("Flicker");
            ImGui::TableHeadersRow();

            for (int p = 0; p < DlssNr::kBenchmarkPhases; ++p)
            {
                const auto& r = bs.results[p];

                if (!r.valid)
                    continue;

                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(DlssNr::BenchmarkPhaseName(p));
                ImGui::TableNextColumn();
                ImGui::Text("%.1f", r.fps);
                ImGui::TableNextColumn();
                ImGui::Text("%.1f", r.low1);
                ImGui::TableNextColumn();
                ImGui::Text(p == 0 ? "-" : "%.2f ms", r.nrMs);
                ImGui::TableNextColumn();

                if (vanilla.valid && p != 1 && vanilla.fps > 0.0)
                    ImGui::TextColored(r.fps >= vanilla.fps ? ImVec4(0.4f, 0.9f, 0.5f, 1.0f)
                                                            : ImVec4(1.0f, 0.5f, 0.4f, 1.0f),
                                       "%+.0f%%", 100.0 * (r.fps / vanilla.fps - 1.0));
                else
                    ImGui::TextDisabled(p == 1 ? "reference" : "-");

                ImGui::TableNextColumn();

                if (r.flickerValid)
                    ImGui::Text("%.2f%%", r.flickerMean);
                else
                    ImGui::TextDisabled("-");
            }

            ImGui::EndTable();
        }

        if (!bs.report.empty() && !bs.active)
        {
            if (ImGui::Button("Open the report"))
                ShellExecuteA(nullptr, "open", bs.report.c_str(), nullptr, nullptr, SW_SHOWNORMAL);

            ImGui::SameLine();
            ImGui::TextDisabled("%s", bs.report.c_str());
        }
    }
}

// Compare and debug: the pass against itself, a held frame, the debug views.
static void GroupCompare(Config* config)
{
    bool applyModel = config->DlssNrApplyModel.value_or_default();
    if (ImGui::Checkbox("Apply the model", &applyModel))
        config->DlssNrApplyModel = applyModel;

    HelpMarker("Whether the model's edit is applied. Off shows the clean upscaler frame while the"
                   "\npass keeps running -- so with Hold frame (under Compare) you can freeze a"
                   "\nframe and toggle this to see the same frozen frame with and without Neural"
                   "\nRendering. Leave it on for normal use.");

    // Freeze the frame the model works on, so a setting change re-renders it in place -- the only
    // clean way to A/B our own settings (a moving scene confounds every other comparison). See
    // design/frame-hold.md.
    bool held = config->DlssNrHoldFrame.value_or_default();
    if (ImGui::Checkbox("Hold frame", &held))
        config->DlssNrHoldFrame = held;

    HelpMarker("Freezes the frame the model works on. While held, change paper white, the"
                   "\nstrengths, the reversible mode, the model preset -- anything below the"
                   "\nupscaler -- and only that setting moves; the scene does not."
                   "\n\nWhat it CANNOT show: DLSS/FSR/XeSS upscaler presets or anything upstream"
                   "\n(the upscaler is not re-run on a held frame), and the game's own HUD and"
                   "\npost-processing, which run after this pass and keep updating. The white"
                   "\npoint stops being measured and holds its value while frozen, so it cannot"
                   "\ndrift and confound the comparison."
                   "\n\nHide the menu and it stays held. Untoggle to resume.");

    static const char* compareNames[] = { "Off", "Side by side", "Wipe" };
    int compare = (int) config->DlssNrCompare.value_or_default();
    if (ImGui::Combo("Compare", &compare, compareNames, IM_ARRAYSIZE(compareNames)))
        config->DlssNrCompare = (uint32_t) compare;

    HelpMarker("Shows the pass against itself, so the two can be seen at once rather than"
                   "\ntoggled and remembered."
                   "\n\nSide by side puts the whole frame in each half, untouched on the left and"
                   "\nedited on the right. Both halves are squeezed horizontally to fit, so it is"
                   "\nfor looking at rather than playing in."
                   "\n\nWipe cuts a single frame at the split and resamples nothing, so the picture"
                   "\nis the right shape and can be played normally. Drag the split below; it is a"
                   "\nstored setting and stays put once the menu is closed."
                   "\n\nNeither needs the menu open to keep working. A hairline marks the join.");

    if (compare != 0)
    {
        bool swap = config->DlssNrCompareSwap.value_or_default();
        if (ImGui::Checkbox("Swap sides", &swap))
            config->DlssNrCompareSwap = swap;

        bool tags = config->DlssNrCompareTags.value_or_default();
        if (ImGui::Checkbox("Label the sides", &tags))
            config->DlssNrCompareTags = tags;

        HelpMarker("Writes which side is which onto the frame itself, so a screenshot still"
                       "\nsays so after it has left this machine. Drawn into the picture's own"
                       "\nplane: in the wipe the split reveals and hides the label exactly as it"
                       "\ndoes the images, and there is nothing to drag. Swap sides moves the"
                       "\nlabels with their pictures.");

        if (tags)
        {
            float tagScale = config->DlssNrTagScale.value_or_default();
            if (ImGui::SliderFloat("Label size", &tagScale, 0.5f, 5.0f, "%.1fx"))
                config->DlssNrTagScale = std::clamp(tagScale, 0.5f, 5.0f);
        }

        HelpMarker("Puts the edited frame on the other side."
                       "\n\nWorth doing once you have decided which you prefer: the eye is not"
                       "\neven-handed about left and right, and a difference can read as an"
                       "\nimprovement purely from where it sits. If the same side still wins after"
                       "\nswapping, it is the pass you are seeing and not the placement.");
    }

    if (compare == 1)
    {
        float zoom = config->DlssNrCompareZoom.value_or_default();
        if (ImGui::SliderFloat("Zoom", &zoom, 1.0f, 2.0f, "%.2f"))
            config->DlssNrCompareZoom = std::clamp(zoom, 1.0f, 2.0f);

        HelpMarker("How much of the frame each half shows."
                       "\n\nA half is half as wide as the frame and just as tall, so the frame"
                       "\ncannot fill it and keep its shape."
                       "\n\nAt 1 the whole frame is there at its right proportions, with bars above"
                       "\nand below. At 2 the half is filled and the sides are cropped away"
                       "\ninstead. Anything between trades one for the other.");
    }

    if (compare == 2)
    {
        float split = config->DlssNrCompareSplit.value_or_default();
        if (ImGui::SliderFloat("Split", &split, 0.0f, 1.0f, "%.2f"))
            config->DlssNrCompareSplit = std::clamp(split, 0.0f, 1.0f);

        HelpMarker("Where the wipe cuts. Left of it is the frame as the upscaler produced it,"
                       "\nright of it is the frame the model edited.");
    }

    static const char* debugNames[] = { "Off", "Proxy (what the model sees)", "Model output (raw)",
                                        "Difference (amplified)" };
    int debugView = (int) config->DlssNrDebugView.value_or_default();
    if (ImGui::Combo("Debug view", &debugView, debugNames, IM_ARRAYSIZE(debugNames)))
        config->DlssNrDebugView = (uint32_t) debugView;

    HelpMarker("Proxy is the picture handed to the model -- if that looks wrong, the white point"
                   "\nis wrong and nothing downstream can be judged."
                   "\n\nDifference shows what the model actually changed, amplified twenty times and"
                   "\ncentred on grey. A flat grey frame there means it is doing nothing.");
}

// Advanced cache settings: the edit cache's tolerances and gains.
static void GroupAdvancedCache(Config* config)
{
    if (CacheNeeded(config))
        return;

    const bool adaptive = config->DlssNrCacheAdaptive.value_or_default();

    if (adaptive)
    {
        float thr = config->DlssNrCacheAdaptiveThreshold.value_or_default();

        if (ImGui::SliderFloat("Fast-motion threshold", &thr, 0.01f, 0.5f, "%.2f",
                               ImGuiSliderFlags_Logarithmic))
            config->DlssNrCacheAdaptiveThreshold = std::clamp(thr, 0.001f, 1.0f);

        HelpMarker("The share of each frame that has to be newly revealed for the fast-motion"
                   "\nregime; a twentieth of it counts as standing still. Lower switches to the fast"
                   "\nregime sooner.");
    }

    float farMerge = config->DlssNrCacheFarMerge.value_or_default();

    if (ImGui::SliderFloat("Far scenery as one", &farMerge, 0.0f, 1.0f, farMerge <= 0.0f ? "Off" : "%.2f"))
        config->DlssNrCacheFarMerge = std::clamp(farMerge, 0.0f, 1.0f);

    HelpMarker("Against dark dots on distant trees in fog, at Speed above 1: far scenery counts as one surface,"
               "\nso leaves and the sky behind them share their edit. Higher starts closer to the camera. If edits"
               "\nslide off things in the middle distance, lower it. Off compares every depth, as before.");

    float depthTol = config->DlssNrCacheDepthTolerance.value_or_default();

    if (ImGui::SliderFloat("Depth tolerance", &depthTol, 0.01f, 0.5f, "%.2f", ImGuiSliderFlags_Logarithmic))
        config->DlssNrCacheDepthTolerance = std::clamp(depthTol, 0.005f, 1.0f);

    HelpMarker("How far a pixel's depth may move between frames and still count as the same"
               "\nsurface. Relative: 0.10 is ten percent. A pixel that fails takes the edit of"
               "\nits own surface from its neighbours instead of its own history."
               "\n\nToo low and everything close to the camera fails while you walk; too high"
               "\nand an edit can slide off a silhouette onto what is behind it.");

    float colourTol = config->DlssNrCacheColourTolerance.value_or_default();

    if (ImGui::SliderFloat("Colour tolerance", &colourTol, 0.1f, 4.0f, "%.2f stops",
                           ImGuiSliderFlags_Logarithmic))
        config->DlssNrCacheColourTolerance = std::clamp(colourTol, 0.05f, 8.0f);

    HelpMarker("How much the frame under a pixel may change brightness and still keep the"
               "\nmodel's fine detail. Swaying grass, water, particles and hair fail this and"
               "\nkeep only the broad edit -- which is what keeps them from smearing.");

    float decay = config->DlssNrCacheHighDecay.value_or_default();

    if (ImGui::SliderFloat("Detail persistence", &decay, 0.5f, 1.0f, "%.2f"))
        config->DlssNrCacheHighDecay = std::clamp(decay, 0.0f, 1.0f);

    HelpMarker("How much of the fine detail's confidence survives each frame without the"
               "\nmodel. Lower fades it toward the broad edit faster, which is steadier but"
               "\nsofter between runs -- and too low makes the detail visibly pulse at the"
               "\nrefresh rate.");

    float blend = config->DlssNrCacheRefreshBlend.value_or_default();

    if (ImGui::SliderFloat("Refresh blend", &blend, 0.1f, 1.0f, "%.2f"))
        config->DlssNrCacheRefreshBlend = std::clamp(blend, 0.05f, 1.0f);

    HelpMarker("When the model runs, how much of its new edit replaces the carried one."
               "\n1 takes it whole. Lower softens the step you may see each time it runs, at"
               "\nthe cost of the edit lagging a little behind the picture.");

    static const char* historyNames[] = { "The game's vectors", "Accumulated motion",
                                          "Reset every run" };
    int history = (int) config->DlssNrCacheModelHistory.value_or_default();

    if (history < 0 || history > 2)
        history = 1;

    if (ImGui::Combo("Model history", &history, historyNames, IM_ARRAYSIZE(historyNames)))
        config->DlssNrCacheModelHistory = (uint32_t) history;

    HelpMarker("The model keeps its own temporal history and moves it along the motion"
               "\nvectors it is handed. Run one frame in N, it has missed N-1 frames of motion."
               "\n\nAccumulated motion hands it the motion since it last ran, so its history"
               "\nlands where the scene went. The game's vectors tell it one frame's worth."
               "\nReset discards its history every run, which is stable but noisier.");

    bool bilateral = config->DlssNrCacheBilateral.value_or_default();

    if (ImGui::Checkbox("Borrow from the same surface", &bilateral))
        config->DlssNrCacheBilateral = bilateral;

    HelpMarker("Where a pixel's own history was rejected, borrow the edit only from neighbours"
               "\nat a similar depth and brightness, rather than from whatever is nearest. Keeps"
               "\na character's edit off the wall behind them.");

    float lowGain = config->DlssNrCacheLowGain.value_or_default();

    if (ImGui::SliderFloat("Lighting gain", &lowGain, 0.0f, 3.0f, "%.2f"))
        config->DlssNrCacheLowGain = std::clamp(lowGain, 0.0f, 4.0f);

    float highGain = config->DlssNrCacheHighGain.value_or_default();

    if (ImGui::SliderFloat("Detail gain", &highGain, 0.0f, 3.0f, "%.2f"))
        config->DlssNrCacheHighGain = std::clamp(highGain, 0.0f, 4.0f);

    if (ImGui::SmallButton("Reset##cachegains"))
    {
        config->DlssNrCacheLowGain = 1.0f;
        config->DlssNrCacheHighGain = 1.0f;
    }

    HelpMarker("Multi-pass, approximated: amplifies the model's single-pass edit instead of"
               "\nrunning it twice, for free. The lighting (broad) and detail (fine) parts get"
               "\nseparate gains, in log space, so 2 doubles the edit's effect in stops rather than"
               "\nits brightness. 1 and 1 is one pass; tools/dlssnr_cache/calibrate_multipass.py"
               "\nfits them to real one-pass and two-pass captures.");
}

// Developer tools: model creation, the cache's debug views and the measurement dump.
static void GroupDeveloper(Config* config)
{
    bool privateCreate = config->DlssNrPrivateCreate.value_or_default();

    if (ImGui::Checkbox("Create the model on our own queue", &privateCreate))
        config->DlssNrPrivateCreate = privateCreate;

    HelpMarker("The model is built on a command list and a queue of OptiScaler's own, and finished"
               "\nbefore the game's frame uses it, instead of inside the game's frame. Built inside the"
               "\nframe it could hang the GPU, above all with frame generation running. Off is as before.");

    static const char* cacheDebugNames[] = { "Off",           "Confidence",   "Lighting band", "Detail band",
                                             "Rejection mask", "Age of the edit", "Staleness" };
    int cacheDebug = (int) config->DlssNrCacheDebugView.value_or_default();

    if (cacheDebug < 0 || cacheDebug > 6)
        cacheDebug = 0;

    if (ImGui::Combo("Cache debug view", &cacheDebug, cacheDebugNames, IM_ARRAYSIZE(cacheDebugNames)))
        config->DlssNrCacheDebugView = (uint32_t) cacheDebug;

    HelpMarker("Confidence: green where a pixel keeps its own carried detail, red where it was"
               "\nrejected and borrows its surface's broad edit. Lighting and Detail show the two"
               "\nbands of the edit, centred on grey."
               "\n\nRejection mask (needs the fingerprint): green believed, red rejected by the"
               "\nfingerprint, orange rejected by depth (revealed, another surface)."
               "\nAge of the edit: frames since the model ran. Staleness: the motion it has travelled."
               "\nBoth black, blue, green, yellow, red at 8.");

    int dumpFrames = (int) config->DlssNrCacheDumpFrames.value_or_default();

    if (ImGui::SliderInt("Dump length", &dumpFrames, 2, 32))
        config->DlssNrCacheDumpFrames = (uint32_t) std::clamp(dumpFrames, 2, 32);

    const auto st = DlssNr::GetCacheStatus();

    if (st.dumpActive)
        ImGui::BeginDisabled();

    if (ImGui::Button("Dump frames for measurement"))
        DlssNr::RequestCacheDump();

    if (st.dumpActive)
        ImGui::EndDisabled();

    HelpMarker("Writes this many consecutive frames to dlssnr-cachedump beside OptiScaler: the"
               "\nframe, the model's frame, motion and depth. The model runs on every one of them,"
               "\nso each has its own ground truth. tools/dlssnr_cache/measure_reprojection.py then"
               "\nmeasures how well a carried edit matches the real one 1, 2, 4 and 8 frames on."
               "\n\nUses a lot of memory (about 120 MB per frame at 1440p) and stutters while it"
               "\nwrites. Move the camera while it records -- a still frame measures nothing.");

    if (st.dumpActive)
        ImGui::TextDisabled("Recording...");
    else if (st.dumpWritten > 0)
        ImGui::TextDisabled("Last dump: %u frames written.", st.dumpWritten);
}

// ---- Periphery tab ------------------------------------------------------------------------------

using PeripheryPreset = DlssNrPeriphery_Dx12::Preset;
static constexpr auto& kPeripheryPresets = DlssNrPeriphery_Dx12::kPresets;

// What a slider is being moved to. The setting itself changes on release: a new size rebuilds the model.
static std::unordered_map<const void*, float> g_sliderMoving;

static DlssNrPeriphery_Dx12::Axis PeripheryAxis(Config* config, bool vertical)
{
    auto shown = [](CustomOptional<float>& option)
    {
        const auto it = g_sliderMoving.find(&option);
        return it != g_sliderMoving.end() ? it->second : option.value_or_default();
    };

    return DlssNrPeriphery_Dx12::Resolve(
        shown(vertical ? config->DlssNrPeripheryCenterY : config->DlssNrPeripheryCenter),
        shown(vertical ? config->DlssNrCoverageY : config->DlssNrCoverage),
        shown(vertical ? config->DlssNrEdgeQualityY : config->DlssNrEdgeQuality));
}

// The share of the screen's detail DLSS 5 works at, at the rim of what it covers. In the middle it is 1.
static float RimDetail(const DlssNrPeriphery_Dx12::Axis& a)
{
    const float k = (a.work - a.center) / (1.0f - a.center);
    return k * k;
}

// How far from the middle that share is down to detail, 0 to 1 of what it covers. 1 where it never gets that low.
static float DetailReach(const DlssNrPeriphery_Dx12::Axis& a, float detail)
{
    const float k = (a.work - a.center) / (1.0f - a.center);

    if (k > 0.999f || detail <= k * k)
        return detail >= 0.999f && k <= 0.999f ? a.center : 1.0f;

    const float t = (k / sqrtf(detail) - k) / (1.0f - k);
    return a.center + (1.0f - a.center) * std::clamp(t, 0.0f, 1.0f);
}

// Green: all the detail. Yellow: about 70%. Orange: 30% and less.
static ImU32 DetailColour(float detail, int alpha)
{
    const float g = std::clamp((detail - 0.3f) / 0.7f, 0.0f, 1.0f);
    const float low[3] = { 255, 95, 35 }, middle[3] = { 250, 205, 50 }, high[3] = { 50, 215, 100 };
    int c[3];

    for (int i = 0; i < 3; ++i)
        c[i] = (int) (g < 0.6f ? low[i] + (middle[i] - low[i]) * g / 0.6f
                               : middle[i] + (high[i] - middle[i]) * (g - 0.6f) / 0.4f);

    return IM_COL32(c[0], c[1], c[2], alpha);
}

// Off = 0, presets = 1..3, Custom = 4.
static int PeripheryMode(Config* config)
{
    if (!config->DlssNrPeriphery.value_or_default())
        return 0;

    auto same = [](float a, float b) { return fabsf(a - b) < 0.005f; };

    for (int i = 0; i < 3; ++i)
    {
        const auto& p = kPeripheryPresets[i];

        if (same(config->DlssNrPeripheryCenter.value_or_default(), p.full) &&
            same(config->DlssNrPeripheryCenterY.value_or_default(), p.full) &&
            same(config->DlssNrCoverage.value_or_default(), p.coverage) &&
            same(config->DlssNrCoverageY.value_or_default(), p.coverage) &&
            same(config->DlssNrEdgeQuality.value_or_default(), p.edge) &&
            same(config->DlssNrEdgeQualityY.value_or_default(), p.edge))
            return i + 1;
    }

    return 4;
}

static void ApplyPeripheryPreset(Config* config, const PeripheryPreset& p)
{
    config->DlssNrPeripheryCenter = p.full;
    config->DlssNrPeripheryCenterY = p.full;
    config->DlssNrCoverage = p.coverage;
    config->DlssNrCoverageY = p.coverage;
    config->DlssNrEdgeQuality = p.edge;
    config->DlssNrEdgeQualityY = p.edge;
}

// Over the game: how much of the screen's detail DLSS 5 works at. A light tint, and a few lines with their share.
static void DrawDetailMap(Config* config)
{
    // Asked for by the menu and by the option in one frame: once is enough.
    static int drawn = -1;

    if (drawn == ImGui::GetFrameCount())
        return;

    drawn = ImGui::GetFrameCount();

    const auto x = PeripheryAxis(config, false);
    const auto y = PeripheryAxis(config, true);
    const ImVec2 size = ImGui::GetIO().DisplaySize;
    const float rim = std::min(RimDetail(x), RimDetail(y));
    constexpr int kTint = 72;
    ImDrawList* draw = ImGui::GetBackgroundDrawList();

    // Half of a rectangle's size, in whole pixels: the bands of the tint must neither overlap nor leave a gap.
    auto half = [&](float detail)
    {
        return ImVec2(floorf(size.x * 0.5f * x.zone * DetailReach(x, detail)),
                      floorf(size.y * 0.5f * y.zone * DetailReach(y, detail)));
    };
    const ImVec2 mid(floorf(size.x * 0.5f), floorf(size.y * 0.5f));
    auto band = [&](const ImVec2& in, const ImVec2& out, ImU32 colour)
    {
        if (out.y > in.y)
        {
            draw->AddRectFilled(ImVec2(mid.x - out.x, mid.y - out.y), ImVec2(mid.x + out.x, mid.y - in.y), colour);
            draw->AddRectFilled(ImVec2(mid.x - out.x, mid.y + in.y), ImVec2(mid.x + out.x, mid.y + out.y), colour);
        }

        if (out.x > in.x)
        {
            draw->AddRectFilled(ImVec2(mid.x - out.x, mid.y - in.y), ImVec2(mid.x - in.x, mid.y + in.y), colour);
            draw->AddRectFilled(ImVec2(mid.x + in.x, mid.y - in.y), ImVec2(mid.x + out.x, mid.y + in.y), colour);
        }
    };

    ImVec2 in = half(1.0f);
    draw->AddRectFilled(ImVec2(mid.x - in.x, mid.y - in.y), ImVec2(mid.x + in.x, mid.y + in.y),
                        DetailColour(1.0f, kTint));
    constexpr int kBands = 48;

    for (int i = 1; i <= kBands; ++i)
    {
        const float detail = 1.0f + (rim - 1.0f) * (float) i / (float) kBands;
        const ImVec2 out = i == kBands ? half(0.0f) : half(detail);
        band(in, out, DetailColour(detail, kTint));
        in = out;
    }

    // Beyond what DLSS 5 covers the picture is the game's own.
    const bool partly = x.zone < 0.999f || y.zone < 0.999f;

    if (partly)
        band(in, ImVec2(mid.x + 1.0f, mid.y + 1.0f), IM_COL32(120, 120, 120, kTint));

    ImFont* font = ImGui::GetFont();
    const float letters = std::max(16.0f, floorf(size.y / 38.0f));
    auto text = [&](ImVec2 at, const char* words)
    {
        for (const ImVec2 o : { ImVec2(-1, -1), ImVec2(1, -1), ImVec2(-1, 1), ImVec2(1, 1), ImVec2(0, 2) })
            draw->AddText(font, letters, ImVec2(at.x + o.x, at.y + o.y), IM_COL32(0, 0, 0, 230), words);

        draw->AddText(font, letters, at, IM_COL32(255, 255, 255, 255), words);
    };
    char words[128];

    // Few enough to be read at a glance.
    const float step = rim > 0.65f ? 0.1f : rim > 0.3f ? 0.2f : 0.25f;
    float free = 1e9f;

    for (int i = 0; i < 5; ++i)
    {
        const float detail = 1.0f - step * (float) i;

        if (i > 0 && detail < rim + 0.03f)
            break;

        const ImVec2 h = half(detail);
        const ImVec2 a(mid.x - h.x, mid.y - h.y);
        draw->AddRect(a, ImVec2(mid.x + h.x, mid.y + h.y), IM_COL32(255, 255, 255, i == 0 ? 235 : 190), 0.0f, 0,
                      i == 0 ? 3.0f : 2.0f);
        snprintf(words, sizeof(words), "%d%%", (int) lroundf(detail * 100.0f));

        if (a.y + 4.0f + letters < free)
        {
            text(ImVec2(mid.x - font->CalcTextSizeA(letters, FLT_MAX, 0.0f, words).x * 0.5f, a.y + 4.0f), words);
            free = a.y + 4.0f;
        }
    }

    if (partly)
    {
        const ImVec2 h = half(0.0f);
        draw->AddRect(ImVec2(mid.x - h.x, mid.y - h.y), ImVec2(mid.x + h.x, mid.y + h.y), IM_COL32(255, 150, 40, 230),
                      0.0f, 0, 3.0f);
    }

    snprintf(words, sizeof(words), Lang::T(partly ? "DLSS 5 detail: %d%% at its edge, none beyond" : "DLSS 5 detail: %d%% at the edge"),
             (int) lroundf(rim * 100.0f));
    text(ImVec2(size.x - font->CalcTextSizeA(letters, FLT_MAX, 0.0f, words).x - letters, size.y - letters * 2.0f), words);
}

// Small picture of the three zones, with its legend.
static void DrawZoneDiagram(Config* config, float scale)
{
    const auto x = PeripheryAxis(config, false);
    const auto y = PeripheryAxis(config, true);
    const ImVec2 size(256.0f * scale, 144.0f * scale);
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    ImDrawList* draw = ImGui::GetWindowDrawList();

    auto box = [&](float fx, float fy, ImU32 colour)
    {
        draw->AddRectFilled(
            ImVec2(origin.x + size.x * (1 - fx) * 0.5f, origin.y + size.y * (1 - fy) * 0.5f),
            ImVec2(origin.x + size.x * (1 + fx) * 0.5f, origin.y + size.y * (1 + fy) * 0.5f), colour);
    };

    box(1.0f, 1.0f, IM_COL32(80, 80, 80, 255));

    // The same colours as the detail map over the game, from the rim to the middle.
    const float rim = std::min(RimDetail(x), RimDetail(y));

    for (int i = 0; i <= 24; ++i)
    {
        const float detail = i == 0 ? 0.0f : rim + (1.0f - rim) * (float) i / 24.0f;
        box(x.zone * DetailReach(x, detail), y.zone * DetailReach(y, detail), DetailColour(std::max(detail, rim), 255));
    }

    ImGui::Dummy(size);

    ImGui::TextColored(ImVec4(0.35f, 0.9f, 0.5f, 1.0f), "Green: all the detail");
    ImGui::TextColored(ImVec4(1.0f, 0.65f, 0.25f, 1.0f), "Yellow to orange: less, %.0f%% at the edge", rim * 100.0f);

    if (x.zone < 0.999f || y.zone < 0.999f)
        ImGui::TextDisabled("Grey: no DLSS 5");
}

// Percent slider written on release (size changes rebuild the model). True while being dragged.
static bool PercentSlider(const char* label, CustomOptional<float>& option, int mn, int mx, const char* tip)
{
    static std::unordered_map<std::string, int> pending;

    ImGui::PushID(label);
    const auto id = std::to_string(ImGui::GetID("v"));
    auto it = pending.find(id);
    int value = it != pending.end() ? it->second : (int) lroundf(option.value_or_default() * 100.0f);

    if (ImGui::SliderInt(label, &value, mn, mx, "%d%%", ImGuiSliderFlags_AlwaysClamp))
        pending[id] = value;

    const bool active = ImGui::IsItemActive();

    if (active)
        g_sliderMoving[&option] = value / 100.0f;
    else
        g_sliderMoving.erase(&option);

    if (ImGui::IsItemDeactivatedAfterEdit() && pending.count(id) != 0)
    {
        option = pending[id] / 100.0f;
        pending.erase(id);
    }

    HelpMarker(tip);
    ImGui::PopID();
    return active;
}

// ---- DLSS 5 Lab ----------------------------------------------------------------------------------------------------------

static std::string LabPercent(int v) { return std::to_string(v) + "%"; }

static std::string LabName(const DlssNrLab::Step& s)
{
    if (s.size == 0)
        return Lang::T("without DLSS 5");

    char text[96];
    snprintf(text, sizeof(text), s.again ? Lang::T("%d%%, once more") : "%d%%", s.size);
    std::string name = text;

    if (s.passes > 0)
    {
        char passes[64];
        snprintf(passes, sizeof(passes), Lang::T(s.passes < 2 ? "%d pass" : "%d passes"), s.passes);
        name = std::string(passes) + ", " + name;
    }

    if (s.first != s.size)
        snprintf(text, sizeof(text), Lang::T(", first pass at %d%%"), s.first), name += text;

    return name;
}

// The row that was clicked, of the results shown: what Calibrate can be told to start from.
static std::string g_labRowOf;
static int g_labRow = -1;

// least, most: of an average, how far apart what it is made of lies.
static void LabTable(Config* config, const DlssNrLab::Run& run, const char* id, const DlssNrLab::Run* least = nullptr, const DlssNrLab::Run* most = nullptr)
{
    using namespace DlssNrLab;
    double whole = -1.0;
    bool first = false;

    for (const auto& r : run.rows)
    {
        if (Whole(r))
            whole = r.ms;

        first = first || (r.size > 0 && r.first != r.size);
    }

    ImGui::TextDisabled(Lang::T("%d x %d, passes: %d"), run.width, run.height, run.passes);
    ImGui::SameLine();
    ImGui::TextDisabled("%s", run.model.c_str());

    struct Head
    {
        const char *name, *tip;
    };
    std::vector<Head> heads;

    if (first)
    {
        heads.push_back({ "First pass", "The size of the first pass." });
        heads.push_back({ run.passes > 2 ? "The others" : "Last pass", "The size of the passes after it. The last one draws the fine detail." });
    }
    else
        heads.push_back({ "Size", "Width and height of what the model is given, against the picture's. At 70% it has half the pixels." });

    heads.push_back({ "Cost", "On the GPU, a frame, with every pass on every frame." });
    heads.push_back({ "Saved", "Against everything whole." });
    heads.push_back({ "Detail", "Of the detail that DLSS 5 draws with everything whole, how much is still there, in the same places. Some pixels wide: wrinkles, folds, grain of wood." });
    heads.push_back({ "Finest", "The same of the finest detail, a pixel or two wide. It is hard to see from where one sits." });
    heads.push_back({ "Brightness", "How much of the picture is at least a tenth lighter or darker. Another mood, and not always a worse one." });
    heads.push_back({ "Colour", "How much of it has a colour at least a twentieth away." });
    heads.push_back({ "Unsteady", "How much what DLSS 5 adds changes from one frame to the next. Lower is steadier." });
    heads.push_back({ "Memory", "Of the video memory in use then, the game included." });
    auto begin = [&] { return ImGui::BeginTable(id, (int) heads.size(), ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_PadOuterX); };

    if (!begin())
        return;

    ImGui::TableNextRow();

    for (const auto& h : heads)
    {
        ImGui::TableNextColumn();
        ImGui::TextDisabled("%s", h.name);

        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", Lang::T(h.tip));
    }

    const std::string mine = run.folder + run.when;

    for (size_t i = 0; i < run.rows.size(); ++i)
    {
        const Row& r = run.rows[i];

        if (r.size == 0)
            continue;

        auto cell = [&](double Row::*number, const char* format)
        {
            ImGui::TableNextColumn();
            const double v = r.*number;

            if (v < 0.0)
            {
                ImGui::TextDisabled("-");
                return;
            }

            ImGui::Text(format, v);

            if (least != nullptr && most != nullptr && ImGui::IsItemHovered())
            {
                char low[32], high[32];
                snprintf(low, sizeof(low), format, least->rows[i].*number);
                snprintf(high, sizeof(high), format, most->rows[i].*number);
                ImGui::SetTooltip(Lang::T("From %s to %s, one place against another"), low, high);
            }
        };

        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::PushID((int) i);
        char text[96];
        snprintf(text, sizeof(text), r.again ? Lang::T("%d%%, once more") : "%d%%", first ? r.first : r.size);
        const bool chosen = g_labRow == (int) i && g_labRowOf == mine;

        if (r.again)
            ImGui::TextUnformatted(text);
        else if (ImGui::Selectable(text, chosen, ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap))
            g_labRow = chosen ? -1 : (int) i, g_labRowOf = mine;

        ImGui::PopID();

        if (first)
        {
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(LabPercent(r.size).c_str());
        }

        cell(&Row::ms, "%.1f ms");
        ImGui::TableNextColumn();

        if (whole > 0.0 && r.ms > 0.0 && !Whole(r) && !r.again)
            ImGui::Text("%.1f ms", whole - r.ms);
        else
            ImGui::TextDisabled("-");

        if (Whole(r))
        {
            // Held against itself.
            for (int n = 0; n < 4; ++n)
            {
                ImGui::TableNextColumn();
                ImGui::TextDisabled(n < 2 ? "100%%" : "-");
            }
        }
        else
        {
            cell(&Row::detail, "%.0f%%");
            cell(&Row::fine, "%.0f%%");
            cell(&Row::light, "%.1f%%");
            cell(&Row::tint, "%.1f%%");
        }

        cell(&Row::flicker, "%.2f%%");
        cell(&Row::memory, Lang::T("%.1f GB"));

        // Right under it.
        if (chosen && g_labRow == (int) i)
        {
            ImGui::EndTable();
            const bool used = config->DlssNrCalibrateScale.value_or_default() == r.size && config->DlssNrCalibratePasses.value_or_default() == run.passes &&
                              (run.passes < 2 || config->DlssNrCalibrateFirst.value_or_default() == r.first);

            if (used)
            {
                ImGui::TextColored(ImVec4(0.45f, 0.95f, 0.5f, 1.0f), "The calibration starts from this one.");
                ImGui::SameLine();

                if (ImGui::SmallButton("Not any more##lab"))
                    config->DlssNrCalibrateScale = 0;
            }
            else
            {
                if (ImGui::Button("Use for Calibrate"))
                {
                    config->DlssNrCalibrateScale = r.size;
                    config->DlssNrCalibrateFirst = r.first;
                    config->DlssNrCalibratePasses = run.passes;
                }

                HelpMarker("Calibrate then leaves these sizes and the number of passes as they are, and looks for the rest: Speed, Periphery, passes cut in two."
                           "\nYou start it yourself, in the DLSS 5 tab. It can be taken back here or there.");
            }

            if (!begin())
                return;
        }
    }

    ImGui::EndTable();

    // Of the detail: the finest is lost first and seen last.
    for (const double most_ : { 95.0, 90.0 })
        if (const int at = Lightest(run, most_); at >= 0 && whole > 0.0)
            ImGui::TextWrapped(Lang::T("At least %.0f%% of the detail: down to %s, %.1f ms saved."), most_, LabName(run.rows[(size_t) at]).c_str(),
                               std::max(whole - run.rows[(size_t) at].ms, 0.0));
}

// Which picture is on the screen, and the way back and forth from it to the whole size.
static int g_labAt = -1;
static bool g_menuOpen = false;
static bool g_labWaits = false; // "Help me choose", or the one of the style, while the menu is open over it
static bool g_labStop = false;  // and it is given up from there
static double g_backUntil = -1.0; // Calibrate is done and the game is smooth: said over the game until then, and the menu stays closed
static std::vector<int> g_labList; // the ones that are gone through, in that order. Empty: all of them
static bool g_labFlip = false;
static double g_labFlipAt = 0.0;

static int LabWhole(const LabStatus& lab)
{
    for (size_t i = 0; i < lab.pictures.size(); ++i)
        if (DlssNrLab::Whole(lab.pictures[i]))
            return (int) i;

    return -1;
}

static bool g_labPad = false; // the gamepad is what is played with: its buttons are said, not the keys

// What is played with, and since when nothing of it is touched.
struct Hands
{
    bool padUsed = false; // it was, and later than any key
    double still = 0.0;   // since
    double moved = 0.0;   // seconds it was touched, since Forget
    double last = 0.0;
    WORD buttons = 0;

    void Forget() { still = last = ImGui::GetTime(), moved = 0.0; }

    void Tick(bool ours, bool there, const XINPUT_GAMEPAD& pad)
    {
        const double now = ImGui::GetTime(), span = std::min(now - last, 0.25);
        last = now;
        buttons = there ? pad.wButtons : 0;

        constexpr int kStick = 8500, kTrigger = 40;
        const auto far_ = [](SHORT v) { return std::abs((int) v) > kStick; };
        const bool padBusy = there && (pad.wButtons != 0 || pad.bLeftTrigger > kTrigger || pad.bRightTrigger > kTrigger || far_(pad.sThumbLX) || far_(pad.sThumbLY) ||
                                       far_(pad.sThumbRX) || far_(pad.sThumbRY));
        bool keyBusy = false;

        if (ours)
            for (int vk = 1; vk < 0xBF && !keyBusy; ++vk)
                keyBusy = OptiInput::KeyDown(vk);

        if (padBusy)
            padUsed = true;
        else if (keyBusy)
            padUsed = false, g_labPad = false;

        // One that is only plugged in counts until a key is pressed.
        static bool was = false;

        if (!there)
            padUsed = g_labPad = false;
        else if (padUsed || !was)
            g_labPad = true;

        was = there;

        // The mouse is left out of it while the gamepad is in the hands: one on a table that shakes would never be still.
        LASTINPUTINFO input { sizeof(input) };
        const bool mouseBusy = !padUsed && GetLastInputInfo(&input) && GetTickCount() - input.dwTime < 150;

        if (!ours || padBusy || keyBusy || mouseBusy)
        {
            still = now;

            if (ours)
                moved += span;
        }
    }

    double Still() const { return ImGui::GetTime() - still; }
};

static Hands g_hands;

// ---- "Help me choose" (DlssNr_Choose.h has the rounds) ----

struct Choosing
{
    enum class At
    {
        Off,
        Walk,      // to where the pictures are to be of; the game has its gamepad
        Pictures,  // are being made
        Ready,     // what to press is said
        Round,     // two pictures, and not a word
        Price,     // the one chosen and one that costs much less, and this time what they cost is said
        LiveReady, // what was chosen is on, in the game itself
        Live,      // two Speeds of it, while playing
        Town,      // to where Calibrate is to measure
        Result,
        Street     // first of all, where there is much on the screen: what is chosen has to hold there
    };
    At at = At::Off;
    DlssNrChoose::Combo cheap;
    int offers = 0;     // how many cheaper ones were shown at this place
    bool offer = false; // the pictures being made are for the next one
    DlssNrChoose::Speeds speeds;
    DlssNrChoose::Keeps keeps;          // of the one that is on, while playing
    int gaveUp = 0;                     // how many were too heavy when they were played
    double game = 0.0;                  // what the game was seen to take then, where that is more than when the pictures were made
    double looked[2] {};                // seconds, at each of the two
    DlssNrChoose::Combo speedOf;        // what the Speed was chosen with
    DlssNrChoose::Combo own;            // the choice as it stands: by eye, or taken from the list since
    DlssNrChoose::Combo from;           // by eye: what is listed is what is next to that one, whatever is taken of it
    int invite = 0;                     // frames left of it: one was taken while looking at them: what is left to do is steered to
    DlssNrChoose::Combo dear;           // liked better, and given up for what it costs
    bool even = false;                  // of the two that are on while playing, not the Speed alone is another one: both cost the same
    DlssNrChoose::Combo rival;          // the second one then
    int pace[2] {};                     // of the two
    bool armed = false;                 // nothing is touched: the next press is for Calibrate, not for the game
    DlssNrChoose::Duels duels;
    bool second = false;                // which of the two is on the screen
    bool seen[2] {};
    bool turned = false;                // the first of the two is not always the one on the left
    double since = 0.0;
    std::vector<DlssNrChoose::Combo> chosen; // at every place
    std::vector<DlssNrChoose::Combo> all;    // that fit, at the first one
    DlssNrChoose::Combo best, other;    // the two that are left
    bool two = false;
};

static Choosing g_choosing;
static constexpr double kChooseLook = 2.5; // seconds each of two Speeds is to be looked at
static constexpr bool kChooseThorough = true; // every size there is room for, and the last two once more

static bool g_chooseSpeed = true; // the Speed too, while playing

// The tutorial: who plays with this for the first time is asked, in the game itself, whether DLSS 5 is to be set up; then the same for the
// style. It only leads to what the menu has too.
struct Tutor
{
    enum class At
    {
        Off,
        AskLab,
        Wait,     // DLSS 5 was off, or is not measured yet
        AskFps,   // how many frames a second it is to be; what the game takes is known by then
        AskLeast, // without a limit: how many there are to be at least, for DLSS 5 to go by
        AskLoad,  // how hard the graphics card may work
        AskMade,  // whether one plays with frame generation, where none is on
        SwitchOn, // yes, and it is not on yet
        TooMany,  // DLSS 5 does not fit at that rate
        Lab,
        AskStyle,
        Style
    };
    At at = At::Off;
    double since = 0.0, last = 0.0, span = 0.0; // span: of this frame
    double walked = 0.0, holding = 0.0; // seconds one has walked: in the game, then, and not in its menus
    double styleAt = -1.0;              // when the style is to be asked for
    double doneUntil = -1.0;            // that all of it is done is said until then
    bool armed = false;                 // nothing is touched: the next press is an answer, not for the game
    bool never = false;                 // the box in it
    bool asked = false, askedStyle = false; // once each time the game is started
    bool styled = false;                // the style was gone through to its end
    bool stay = false;                  // it was a no: the menu stays closed
    double answered = -10.0;            // the last press that was one
    double away = 0.0;                  // seconds one has walked with a question on the screen
    int passed = 0;                     // how many times one was left like that
    std::vector<int> rates;             // to choose from
    int rate = 0;                       // of these; one past the last while it is asked for: without a limit
    bool unlimited = false;
    int load = 95;                      // percent
    int other = 0;                      // the highest that would do instead
    bool pending = false;               // it goes on by itself once frame generation is on
    int refused = 0;                    // measured: DLSS 5 does not fit from there on, with that many frames for each one drawn
    int refusedTimes = 1;
    int calibrated = -1;
};
static Tutor g_tutor;
static bool TutorAsks() { return g_tutor.at != Tutor::At::Off && g_tutor.at != Tutor::At::Lab && g_tutor.at != Tutor::At::Style; }

static bool StylingOn();
bool LabLooking() { return g_labAt >= 0 || g_choosing.at != Choosing::At::Off || StylingOn() || TutorAsks(); }

static DlssNrLab::Step ChooseStep(const DlssNrChoose::Combo& c)
{
    DlssNrLab::Step s;
    s.size = c.size, s.first = c.passes < 2 ? c.size : c.first, s.passes = c.passes;
    return s;
}

// Milliseconds a frame with it, the game included, at the Speed that is wanted: what is left of a difference between two of them for who
// plays. Negative: not known.
static double ChooseFrame(const LabStatus& lab, const DlssNrChoose::Combo& c)
{
    if (lab.cost.pixels <= 0.0 || lab.room.game <= 0.0 || c.ms <= 0.0)
        return -1.0;

    return lab.room.game + lab.room.At(c, lab.cost, DlssNrChoose::PaceOf(c, Config::Instance()->DlssNrMaxPace.value_or_default()));
}

// Percent more frames than with the other one.
static double ChooseGain(const LabStatus& lab, const DlssNrChoose::Combo& c, const DlssNrChoose::Combo& than)
{
    const double mine = ChooseFrame(lab, c), other = ChooseFrame(lab, than);
    return mine > 0.0 && other > 0.0 ? 100.0 * (other / mine - 1.0) : 0.0;
}

static ImVec4 GainColour(double gain)
{
    return Panel::Tone(gain >= 1.0 ? ImVec4(0.45f, 0.95f, 0.5f, 1.0f) : gain <= -1.0 ? ImVec4(1.0f, 0.65f, 0.3f, 1.0f) : ImVec4(0.8f, 0.8f, 0.8f, 1.0f));
}

static void GainText(double gain, const char* more, const char* same)
{
    if (std::fabs(gain) < 1.0)
        ImGui::TextColored(GainColour(gain), "%s", Lang::T(same));
    else
        ImGui::TextColored(GainColour(gain), Lang::T(more), gain);
}

static double DrawnWanted(Config* config);

// Milliseconds there are for each frame the game draws itself, for it to stay smooth: with frame generation the ones that are made up
// take none of them. What frame generation costs is in the time of the game.
static double ChooseWhole(const LabStatus& lab)
{
    const auto config = Config::Instance();
    return config->DlssNrCalibrateScreenFps.value_or_default() > 0 ? 1000.0 / std::max(DrawnWanted(config), 1.0) : lab.room.whole;
}

// "26.7 / 33.3 ms a frame": what it takes, and what there is. Green with room left, as Calibrate wants it; red: too much.
static void FrameOfText(const LabStatus& lab, double takes)
{
    const double whole = ChooseWhole(lab), most = std::clamp(Config::Instance()->DlssNrAutoMaxLoad.value_or_default() * 0.01, 0.5, 0.99);

    if (whole <= 0.0)
        ImGui::Text(Lang::T("%.1f ms a frame"), takes);
    else
        ImGui::TextColored(Panel::Tone(takes <= whole * most ? ImVec4(0.45f, 0.95f, 0.5f, 1.0f) : takes <= whole ? ImVec4(1.0f, 0.65f, 0.3f, 1.0f) : ImVec4(1.0f, 0.4f, 0.35f, 1.0f)),
                           Lang::T("%.1f / %.1f ms a frame"), takes, whole);
}

// The new one, the other one beside it.
static void FramesText(const LabStatus& lab, double mine, double other)
{
    FrameOfText(lab, mine);
    ImGui::SameLine(0.0f, ImGui::GetFontSize() * 0.4f);
    ImGui::TextDisabled(Lang::T("instead of %.1f"), other);
}

// What the second number is.
static void WholeText(const LabStatus& lab)
{
    const double whole = ChooseWhole(lab);

    if (whole <= 0.0)
        return;

    const auto config = Config::Instance();
    const int chosen = std::clamp(config->DlssNrCalibrateFrameGen.value_or_default(), 0, 4), times = std::max(chosen == 0 ? FrameGenFound() : chosen, 1);

    if (times > 1)
        ImGui::TextDisabled(Lang::T("%.1f ms: the most a frame may take for a smooth %.0f fps, with frame generation x%d"), whole, 1000.0 / whole * times, times);
    else
        ImGui::TextDisabled(Lang::T("%.1f ms: the most a frame may take for a smooth %.0f fps"), whole, 1000.0 / whole);
}

static int ChoosePicture(const LabStatus& lab, const DlssNrChoose::Combo& c)
{
    const auto s = ChooseStep(c);

    for (size_t i = 0; i < lab.pictures.size(); ++i)
        if (lab.pictures[i].passes == s.passes && lab.pictures[i].size == s.size && lab.pictures[i].first == s.first)
            return (int) i;

    return -1;
}

// What the game is to draw itself, a second: as Calibrate is told to.
static double DrawnWanted(Config* config)
{
    const int chosen = std::clamp(config->DlssNrCalibrateFrameGen.value_or_default(), 0, 4);
    const int times = chosen == 0 ? FrameGenFound() : chosen;
    const auto frames = DlssNr::GetAutoStatus().frames;

    if (const int screen = config->DlssNrCalibrateScreenFps.value_or_default(); screen > 0)
        return (double) screen / std::max(times, 1);

    return frames.valid ? frames.fps : 60.0;
}

// What a press has done, said for a moment: two that are alike are followed by two others that are, and nothing seems to have happened.
static const char* g_note = nullptr;
static double g_noteUntil = -1.0;

static void Note(const char* text) { g_note = text, g_noteUntil = ImGui::GetTime() + 2.5; }

// 1 and 2, and the one on the screen lit. Not what it is. What follows comes beside it.
static void TwoText(bool second)
{
    const float side = Panel::g.unit * 1.32f, wide = side * 1.5f, gap = side * 0.2f;
    const ImVec2 from = ImGui::GetCursorScreenPos();
    auto* d = ImGui::GetWindowDrawList();
    ImGui::PushFont(Panel::Face(true), side * 0.72f);

    for (int i = 0; i < 2; ++i)
    {
        const bool on = second == (i == 1);
        const ImVec2 at(from.x + (float) i * (wide + gap), from.y);
        const char* const name = i == 0 ? "1" : "2";
        const ImVec2 s = ImGui::CalcTextSize(name);
        d->AddRectFilled(at, ImVec2(at.x + wide, at.y + side), Panel::Colour(on ? Panel::kGreen : Panel::kWhite, on ? 1.0f : 0.10f), side * 0.3f);
        d->AddText(ImVec2(at.x + (wide - s.x) * 0.5f, at.y + side * 0.48f - s.y * 0.5f), on ? IM_COL32(12, 24, 12, 255) : Panel::Colour(Panel::kFaint), name);
    }

    ImGui::PopFont();
    ImGui::Dummy(ImVec2(wide * 2.0f + gap, side));
    ImGui::SameLine(0.0f, Panel::g.unit * 0.8f);
}

// The same for more than two, and with what each of them is. Those that are not made yet are faint.
static void BoxesText(const std::vector<std::string>& names, int on, unsigned int there, unsigned int seen)
{
    const float side = Panel::g.unit * 1.32f, gap = side * 0.2f, room = side * 0.45f;
    const ImVec2 from = ImGui::GetCursorScreenPos();
    auto* d = ImGui::GetWindowDrawList();
    ImGui::PushFont(Panel::Face(true), side * 0.72f);
    float x = from.x;

    for (int i = 0; i < (int) names.size(); ++i)
    {
        const bool lit = i == on, made = (there >> i & 1u) != 0;
        const ImVec2 s = ImGui::CalcTextSize(names[(size_t) i].c_str());
        const float wide = std::max(s.x + room * 2.0f, side * 1.5f);
        d->AddRectFilled(ImVec2(x, from.y), ImVec2(x + wide, from.y + side), Panel::Colour(lit ? Panel::kGreen : Panel::kWhite, lit ? 1.0f : made ? 0.16f : 0.05f), side * 0.3f);
        d->AddText(ImVec2(x + (wide - s.x) * 0.5f, from.y + side * 0.48f - s.y * 0.5f),
                   lit ? IM_COL32(12, 24, 12, 255) : Panel::Colour(made ? Panel::kWhite : Panel::kFaint, made ? 0.9f : 0.45f), names[(size_t) i].c_str());

        // Not looked at yet.
        if (!lit && (seen >> i & 1u) == 0)
            d->AddCircleFilled(ImVec2(x + wide - side * 0.16f, from.y + side * 0.16f), side * 0.13f, Panel::Colour(Panel::kOrange));

        x += wide + gap;
    }

    ImGui::PopFont();
    ImGui::Dummy(ImVec2(x - gap - from.x, side));
}

static void WhichText(int question, bool second)
{
    char text[96];
    snprintf(text, sizeof(text), Lang::T("Question %d"), question);
    const float top = ImGui::GetCursorPosY();
    ImGui::SetCursorPosY(top + Panel::g.unit * 0.1f);
    Panel::Words(text, 1.0f, Panel::kSoft);
    ImGui::SameLine(0.0f, Panel::g.unit * 0.8f);
    ImGui::SetCursorPosY(top);
    TwoText(second);
    ImGui::SetCursorPosY(top + Panel::g.unit * 0.1f);
    // Its line is as long with a note as without.
    Panel::Words(g_note != nullptr && ImGui::GetTime() < g_noteUntil ? Lang::T(g_note) : " ", 1.0f, Panel::kGreen, true);
}

static void ChooseRound(bool live = false)
{
    auto& c = g_choosing;
    c.at = live ? Choosing::At::Live : Choosing::At::Round;
    c.second = false;
    c.seen[0] = true, c.seen[1] = false;
    c.looked[0] = c.looked[1] = 0.0;
    c.turned = (GetTickCount64() / 7 + (unsigned long long) (live ? c.speeds.Round() : c.duels.Round()) * 3) % 2 == 1;
    c.since = ImGui::GetTime();
}

static void ChooseWalk(Choosing::At to)
{
    g_choosing.at = to;
    g_choosing.since = ImGui::GetTime();
    g_choosing.armed = false;
    g_hands.Forget();
}

static constexpr double kChooseStreet = 15.0; // seconds one is to move about

// The guide from its beginning.
static void ChooseBegin()
{
    g_choosing = {};
    g_labAt = -1;
    ShowLab(-1);
    HeavyAnew();
    ChooseWalk(Choosing::At::Street);
}

static void ChooseOff()
{
    EndLabLive();
    ShowLab(-1);
    g_choosing.at = Choosing::At::Off;
}

// How long nothing is to be touched before it begins by itself, and what is left of it. At first there is something to read; and to another
// place one has to have gone.
static double LeftToBegin(bool elsewhere)
{
    const bool went = g_hands.moved > 2.0;
    return !went && elsewhere ? 1000.0 : (went ? 5.0 : 9.0) - g_hands.Still();
}

static double ChooseLeft() { return LeftToBegin(g_choosing.at == Choosing::At::Walk && !g_choosing.chosen.empty()); }

// The one or the other of the two, in the game itself.
static bool ChooseLive(bool high)
{
    auto& c = g_choosing;
    c.keeps.Anew();
    return c.even ? LabLive(high ? c.rival : c.best, c.pace[high]) : LabLive(c.best, high ? c.speeds.High() : c.speeds.Low());
}

// Pictures stand still, and the Speed is chosen with what they said. But for the same time on the GPU there is more of DLSS 5 less often, or
// less of it more often: that is asked once, where there is something to it.
// What there is room for, by what was seen since.
static DlssNrChoose::Room ChooseRoom(const LabStatus& lab)
{
    auto room = lab.room;
    room.game = std::max(room.game, g_choosing.game);
    return room;
}

static void ChooseEven(const LabStatus& lab)
{
    const auto room = ChooseRoom(lab);
    auto& c = g_choosing;
    c.at = Choosing::At::Result;
    c.even = false;
    const int most = Config::Instance()->DlssNrMaxPace.value_or_default();
    auto lowest = [&](const DlssNrChoose::Combo& o)
    {
        const auto fit = DlssNrChoose::SpeedsOf(o, lab.cost, room);
        return fit.empty() ? 0 : fit[0];
    };
    const int own = lowest(c.best);

    if (own == 0)
        return;

    // The dearer one that was liked better, at the Speed where it costs no more.
    if (c.dear.ms > c.best.ms * 1.05)
    {
        const double same = room.At(c.best, lab.cost, own) * 1.08;

        for (int pace : DlssNrChoose::SpeedsOf(c.dear, lab.cost, room))
            if (pace > own && pace <= most && room.At(c.dear, lab.cost, pace) <= same)
            {
                c.rival = c.dear, c.pace[0] = own, c.pace[1] = pace, c.even = true;
                break;
            }
    }

    // Or, where what was chosen only runs at a high Speed, the finest one that runs at a lower one.
    if (!c.even && own > 2)
        for (const auto& o : c.all)
            if (const int pace = lowest(o); pace > 0 && pace < own && o.ms < c.best.ms && (!c.even || o.ms > c.rival.ms))
                c.rival = o, c.pace[0] = own, c.pace[1] = pace, c.even = true;

    if (c.even)
    {
        LOG_INFO("DLSS 5 Lab: for the same time: passes {}, {}% at x{}, or passes {}, {}% at x{}", c.best.passes, c.best.size, c.pace[0], c.rival.passes, c.rival.size, c.pace[1]);
        ShowLab(-1);
        c.even = ChooseLive(false);

        if (c.even)
            c.at = Choosing::At::LiveReady;
    }
}

// The Speed, with what was chosen: only what the GPU can carry, and not when it was asked already.
static void ChooseSpeed(const LabStatus& lab)
{
    auto& c = g_choosing;
    c.at = Choosing::At::Result;

    if (!g_chooseSpeed || (c.speedOf == c.best && c.speedOf.ms > 0.0))
        return;

    const auto fit = DlssNrChoose::SpeedsOf(c.best, lab.cost, ChooseRoom(lab));
    c.speeds.Start(fit);
    c.even = false;

    if (!c.speeds.On())
    {
        if (!fit.empty())
        {
            Config::Instance()->DlssNrMaxPace = fit[0], c.speedOf = c.best;
            ChooseEven(lab);
        }

        return;
    }

    ShowLab(-1);

    if (LabLive(c.best, c.speeds.Low()))
        c.at = Choosing::At::LiveReady;
}

static void ChoosePictures(const std::vector<DlssNrChoose::Combo>& only)
{
    Config* config = Config::Instance();
    g_labAt = -1;
    ShowLab(-1);
    g_choosing.at = StartLabChoose(g_chooseSpeed ? std::max(config->DlssNrMaxPace.value_or_default(), 4) : std::max(config->DlssNrMaxPace.value_or_default(), 1), DrawnWanted(config), kChooseThorough, only) ? Choosing::At::Pictures
                                                                                                                                     : Choosing::At::Off;
}

static void ChooseUse(Config* config, const DlssNrChoose::Combo& c)
{
    config->DlssNrCalibrateScale = c.size;
    config->DlssNrCalibrateFirst = c.passes < 2 ? c.size : c.first;
    config->DlssNrCalibratePasses = c.passes;
}

static int ChoosePicture(const LabStatus& lab, const DlssNrChoose::Combo& c);

static void ChooseNext(const LabStatus& lab);

static constexpr double kWorthIt = 7.0; // percent more frames

static void ChooseDone(const LabStatus& lab)
{
    auto& c = g_choosing;
    c.at = Choosing::At::Result;
    c.chosen.push_back(c.duels.Best());
    const auto before = c.best, beforeOther = c.other;
    const bool had = c.two;
    c.best = DlssNrChoose::Most(c.chosen);
    c.two = c.duels.HasOther() || had;

    // The one it is to meet at the next place.
    if (c.duels.HasOther() && !(c.duels.Other() == c.best))
        c.other = c.duels.Other();
    else if (!(c.duels.Best() == c.best))
        c.other = c.duels.Best();
    else if (had && !(before == c.best))
        c.other = before;
    else if (had)
        c.other = beforeOther;

    c.two = c.two && !(c.other == c.best);
    c.since = ImGui::GetTime();

    // Chosen without a word, and now once with the price: of those that make the game faster and that there is a picture of, the one that looks most
    // like it, in colour and in light. Mostly it has as many passes, each of them changes both. Where two are as like it, the finer one.
    if (c.chosen.size() == 1)
    {
        const DlssNrChoose::Combo* cheap = nullptr;
        double closest = 0.0;
        const int mine = ChoosePicture(lab, c.best);

        for (const auto& o : c.all)
        {
            const int picture = ChoosePicture(lab, o);
            const double unlike = LabUnlike(mine, picture);
            LOG_INFO("  against the choice, passes {}, last {}%, first {}%: {:.1f} ms, {:+.1f}% frames, another look on {:.0f}% of it", o.passes, o.size, o.first, o.ms,
                     ChooseGain(lab, o, c.best), unlike);

            if (picture < 0 || ChooseGain(lab, o, c.best) < kWorthIt || (unlike < 0.0 ? o.passes != c.best.passes : unlike > DlssNrLab::kCloseLook))
                continue;

            // Another number of passes is another look, however little of it is measured.
            const double apart = std::max(unlike, 0.0) + (o.passes == c.best.passes ? 0.0 : 10.0);

            if (cheap == nullptr || apart < closest - 1.0 || (apart < closest + 1.0 && o.ms > cheap->ms))
                cheap = &o, closest = apart;
        }

        if (cheap != nullptr)
            c.cheap = *cheap, c.second = false, c.offers = 1, c.at = Choosing::At::Price;
    }

    LOG_INFO("DLSS 5 Lab: chosen after {} rounds: passes {}, last {}%, first {}%, {:.1f} ms", c.duels.Round(), c.duels.Best().passes, c.duels.Best().size,
             c.duels.Best().first, c.duels.Best().ms);

    if (c.at == Choosing::At::Result)
        ChooseNext(lab);
}

// After the busy place a landscape, with only the two that are left: the one shows the look of DLSS 5, the other how fine it is.
static void ChooseNext(const LabStatus& lab)
{
    auto& c = g_choosing;
    c.offers = 0;

    // One place is enough; another one can be asked for at the end.
    ChooseSpeed(lab);
}

// What is on does not keep up, while playing: it was reckoned to, but the game takes more here, or the video memory is full. Nobody is to
// judge that by eye: it goes.
static void ChooseTooHeavy(const LabStatus& lab, const AutoStatus& seen)
{
    using At = Choosing::At;
    auto& c = g_choosing;
    const bool high = c.second != c.turned;
    const double takes = GetCosts().game;
    LOG_INFO("DLSS 5 Lab: too heavy while playing, passes {}, last {}%, Speed x{}: {:.1f} fps, {:.0f} / {:.0f} ms, GPU {:.0f}%, the game {:.1f} ms and not {:.1f}, video memory {:.1f} of {:.1f} GB",
             c.best.passes, c.best.size, c.even ? c.pace[high] : high ? c.speeds.High() : c.speeds.Low(), seen.frames.fps, seen.frames.slowMs, seen.frames.fastMs, seen.load, takes, lab.room.game,
             seen.memory.usedGb, seen.memory.totalGb);

    // Two that cost the same: the other one, then, and Calibrate sees to it.
    if (c.even)
    {
        if (!high)
        {
            c.other = c.best, c.two = true;
            c.best = c.speedOf = c.rival;
            c.chosen.assign(1, c.best);
        }

        c.even = false;
        EndLabLive();
        c.at = At::Result;
        return;
    }

    // The heavier of two Speeds.
    if (!high && c.speeds.Drop())
    {
        if (c.speeds.On())
        {
            ChooseRound(true);
            ChooseLive(c.turned);
            Note("Not fluid here: that one is set aside");
            return;
        }

        Config::Instance()->DlssNrMaxPace = c.speeds.Best();
        c.speedOf = c.best;
        EndLabLive();
        c.at = At::Result;
        return;
    }

    // The lighter one even: another version, by what the game takes now.
    ++c.gaveUp;
    c.game = std::max({ c.game, takes, lab.room.game });
    auto next = c.best;
    bool fits = false;

    for (int i = 0; i < 20 && !fits && DlssNrChoose::Lower(next, lab.cost, true, next); ++i)
        fits = next.ms < c.best.ms * 0.9 && !DlssNrChoose::SpeedsOf(next, lab.cost, ChooseRoom(lab)).empty();

    if (!fits || c.gaveUp > 3)
    {
        // Calibrate goes on from here, and says so where nothing holds.
        EndLabLive();
        c.at = At::Result;
        return;
    }

    c.other = c.dear = c.best, c.two = true;
    c.best = next;
    c.chosen.assign(1, c.best);
    LOG_INFO("DLSS 5 Lab: a lighter one: passes {}, last {}%, first {}%, {:.1f} ms", c.best.passes, c.best.size, c.best.first, c.best.ms);
    c.speeds.Start(DlssNrChoose::SpeedsOf(c.best, lab.cost, ChooseRoom(lab)));
    c.dear = {}; // it was seen not to go

    if (!c.speeds.On())
    {
        Config::Instance()->DlssNrMaxPace = c.speeds.Best(), c.speedOf = c.best;
        EndLabLive();
        c.at = At::Result;
        return;
    }

    ChooseRound(true);
    ChooseLive(c.turned);
    Note("Not fluid here: a lighter version is tried");
}

// hit: left, right, this one, no difference, back.
static void ChooseTick(const LabStatus& lab, const bool (&hit)[5])
{
    using At = Choosing::At;
    auto& c = g_choosing;
    const double now = ImGui::GetTime();
    static double before = now;
    const double span = std::clamp(now - before, 0.0, 0.25);
    before = now;

    switch (c.at)
    {
    case At::Street:
        if (g_hands.moved >= kChooseStreet)
        {
            LOG_INFO("DLSS 5 Lab: walked about, the game takes {:.1f} ms where it is heavy, {:.1f} now", GetCosts().heavy, GetCosts().game);
            ChooseWalk(At::Walk);
        }

        return;

    case At::Walk:
        if (ChooseLeft() <= 0.0)
            ChoosePictures(c.chosen.empty() ? std::vector<DlssNrChoose::Combo> {} : std::vector<DlssNrChoose::Combo> { c.best, c.other });

        return;

    // The menu stays closed, and comes back with what Calibrate found.
    case At::Town:
        if (c.armed && hit[2])
        {
            Config* config = Config::Instance();
            ChooseUse(config, c.best);
            StartCalibration(c.best.passes, DrawnWanted(config), ReportNow());
            c.at = At::Off;
        }

        return;

    case At::Pictures:
        if (lab.on)
        {
            if (hit[4])
                CancelMeasure(), c.at = At::Off;

            return;
        }

        if (c.offer)
        {
            c.offer = false;
            c.second = false;

            // Not made: then without it.
            if (ChoosePicture(lab, c.best) >= 0 && ChoosePicture(lab, c.cheap) >= 0)
                c.at = At::Price;
            else
                ChooseNext(lab);

            return;
        }

        // It did not come to anything: the menu comes back and says why.
        if (lab.combos.empty())
        {
            c.at = At::Off;
            return;
        }

        if (c.chosen.empty())
            c.all = lab.combos, c.duels.Start(lab.combos, kChooseThorough);
        else
            c.duels.Again(c.best, c.other, kChooseThorough);

        c.at = At::Ready;
        return;

    default: break;
    }

    if (hit[4] && c.at != At::Price)
    {
        ChooseOff();
        return;
    }

    if (c.at == At::LiveReady || c.at == At::Live)
    {
        // DLSS 5 went off meanwhile.
        if (!lab.live)
        {
            ChooseOff();
            return;
        }

        if (c.at == At::LiveReady)
        {
            if (hit[2] && lab.liveReady)
            {
                ChooseRound(true);
                ChooseLive(c.turned);
            }

            return;
        }

        // One of another size has to be built first.
        if (lab.liveReady)
            c.looked[c.second] += span;

        if (const auto seen = GetAutoStatus(); lab.liveReady && c.keeps.Slow(span, seen.frames.valid, seen.frames.fps, DrawnWanted(Config::Instance()), seen.frames.uneven))
        {
            ChooseTooHeavy(lab, seen);
            return;
        }

        const bool enough = c.looked[0] >= kChooseLook && c.looked[1] >= kChooseLook;
        const bool high = c.second != c.turned; // the higher Speed is on

        // Only once both were looked at for a while.
        if (hit[2] && enough)
        {
            if (c.even)
            {
                const bool rival = high;
                LOG_INFO("DLSS 5 Lab: for the same time, the {} one", rival ? "second" : "first");

                if (rival)
                {
                    c.other = c.best, c.two = true;
                    c.best = c.speedOf = c.rival;
                    c.chosen.assign(1, c.best);
                }

                c.even = false;
                EndLabLive();
                c.at = At::Result;
                return;
            }

            c.speeds.Say(!high);

            if (c.speeds.On())
            {
                ChooseRound(true);
                ChooseLive(c.turned);
                return;
            }

            Config::Instance()->DlssNrMaxPace = c.speeds.Best();
            c.speedOf = c.best;
            LOG_INFO("DLSS 5 Lab: Speed up to x{}, after {} rounds", c.speeds.Best(), c.speeds.Round());
            ChooseEven(lab);

            if (c.at == At::Result)
                EndLabLive();
        }
        else if (hit[0] || hit[1] || (hit[2] && c.looked[c.second] >= kChooseLook)) // an answer too early is none, and goes nowhere
        {
            c.second = !c.second;
            ChooseLive(c.second != c.turned);
        }

        return;
    }

    if (c.at == At::Ready)
    {
        if (!c.duels.On())
            ChooseDone(lab);
        else if (hit[2])
            ChooseRound();

        return;
    }

    if (c.at == At::Price)
    {
        if (hit[0] || hit[1])
            c.second = !c.second;

        ShowLab(ChoosePicture(lab, c.second ? c.cheap : c.best));

        // Back: the one there was, and on with what is left.
        if (hit[4])
            c.second = false, c.offers = 2;

        if (hit[2] || hit[4])
        {
            if (c.second)
            {
                c.other = c.dear = c.best, c.two = true;
                c.best = c.cheap;
                c.chosen.assign(1, c.best);
            }

            LOG_INFO("DLSS 5 Lab: with the price: passes {}, last {}%, first {}%, {:.1f} ms", c.best.passes, c.best.size, c.best.first, c.best.ms);

            // Too much was lost for it: one between the two then, that costs less all the same. Its picture has to be made.
            DlssNrChoose::Combo between;

            if (!c.second && c.offers == 1 && DlssNrChoose::Between(c.best, c.cheap, lab.cost, lab.room, Config::Instance()->DlssNrMaxPace.value_or_default(), between))
            {
                LOG_INFO("DLSS 5 Lab: one between the two: passes {}, last {}%, first {}%, {:.1f} ms", between.passes, between.size, between.first, between.ms);
                c.offers = 2, c.offer = true, c.cheap = between;
                ChoosePictures({ c.best, between });

                if (c.at == At::Pictures)
                    return;

                c.offer = false;
            }

            ChooseNext(lab);
        }

        return;
    }

    if (c.at == At::Result)
    {
        c.own = c.from = c.best;
        ShowLab(ChoosePicture(lab, ChoosePicture(lab, c.best) >= 0 ? c.best : c.duels.Best()));

        if (hit[2])
        {
            ShowLab(-1);
            ChooseWalk(At::Town);
        }
        else if (hit[3] && c.two && c.chosen.size() < 3)
        {
            ShowLab(-1);
            ChooseWalk(At::Walk);
        }

        return;
    }

    if (hit[0] || hit[1])
        c.second = !c.second, c.seen[c.second] = true;

    const bool two = c.second != c.turned; // which one is on the screen

    // Only once both were looked at.
    if (hit[2] && !c.seen[1])
        c.second = c.seen[1] = true, Note("Look at this one too, then answer");
    else if (hit[2])
    {
        Note("Noted. Here are two others");
        c.duels.Say(two ? DlssNrChoose::Answer::Two : DlssNrChoose::Answer::One);

        if (!c.duels.On())
        {
            ChooseDone(lab);
            return;
        }

        ChooseRound();
    }

    const int picture = ChoosePicture(lab, c.second != c.turned ? c.duels.Two() : c.duels.One());

    // One that is not there: nothing can be asked about it.
    if (picture < 0)
        c.duels.Say(ChoosePicture(lab, c.duels.One()) >= 0 ? DlssNrChoose::Answer::One : DlssNrChoose::Answer::Two), c.duels.On() ? ChooseRound() : ChooseDone(lab);
    else
        ShowLab(picture);
}

// The picture of what was chosen by eye. -1: there is none.
static int LabOwn(const LabStatus& lab) { return g_choosing.own.ms > 0.0 ? ChoosePicture(lab, g_choosing.own) : -1; }

// What the others are held against, for as long as a button is held: that one, or the one that is whole.
static void ChooseTake(const DlssNrChoose::Combo& o)
{
    auto& c = g_choosing;

    // Of the two that may meet at another place it is one.
    if (!(o == c.best))
        c.other = c.best, c.two = true;

    c.best = c.own = o;
    c.chosen.assign(1, o);
}

static int LabAgainst(const LabStatus& lab)
{
    const int own = LabOwn(lab);
    return own >= 0 ? own : LabWhole(lab);
}

static void LabLook(const LabStatus& lab)
{
    g_labList.clear();
    g_labAt = std::max(LabWhole(lab), 0);
    g_labFlip = false;
    ShowLab(g_labAt);
}

static void TooMuchTick();
static void HeavyLearn();

// The letters are those that are where W, A, S and D are.
static std::string MoveKeys(bool pad)
{
    if (pad)
        return Lang::T("Right stick");

    auto letter = [](UINT scan) { return (char) (MapVirtualKeyW(MapVirtualKeyW(scan, MAPVK_VSC_TO_VK), MAPVK_VK_TO_CHAR) & 0x7F); };
    return std::string { letter(0x11), '|', letter(0x1E), '|', letter(0x1F), '|', letter(0x20) };
}

static int g_labZoomed = 1; // how much larger the picture is

// On one line while two pictures are compared, all the time and the picture larger too: which button does what.
static void RoundKeys(bool pad, const char* back, bool several = false)
{
    Panel::Small(Lang::T("No difference to be seen? Take whichever you like."));
    const std::string closer = std::string(pad ? "RT" : Lang::T("Enter"));
    const std::string larger = std::string(Lang::T("closer")) + (g_labZoomed > 1 ? " (x" + std::to_string(g_labZoomed) + ")" : "");
    std::vector<Panel::Press> keys = { { pad ? "LB|RB" : "<|>", Lang::T(several ? "the other pictures" : "the other picture") },
                                       { pad ? "A" : "^", Lang::T("I like this one"), true },
                                       { closer, larger.c_str() } };

    if (g_labZoomed > 1)
        keys.push_back({ MoveKeys(pad), Lang::T("move it") });

    keys.push_back({ pad ? "B" : Lang::T("Backspace"), Lang::T(back) });
    Panel::Row(keys, 0.9f);
}

// The picture larger, to look at a face from a sofa. It stays so from one picture to the other, and where it was moved to: the face is there.
static void LabZoom(bool ours, const XINPUT_GAMEPAD& pad)
{
    static int times = 1;
    static float x = 0.5f, y = 0.4f; // a little above the middle, where a face mostly is
    static bool before = false;
    static double last = 0.0;
    const double now = ImGui::GetTime(), span = std::clamp(now - last, 0.0, 0.1);

    // Nothing was looked at for a while: whole again.
    if (now - last > 5.0)
        times = 1;

    last = now;
    const bool down = ours && (pad.bRightTrigger > 100 || OptiInput::KeyDown(VK_RETURN));

    if (down && !before)
        times = times % 3 + 1;

    before = down;

    if (times > 1)
    {
        auto stick = [](SHORT v) { return std::abs((int) v) < 8500 ? 0.0f : (float) v / 32767.0f; };
        // Where W, A, S and D are, whatever is written on them.
        auto key = [&](UINT scan) { return ours && OptiInput::KeyDown((int) MapVirtualKeyW(scan, MAPVK_VSC_TO_VK)) ? 1.0f : 0.0f; };
        const float dx = std::clamp((ours ? stick(pad.sThumbRX) : 0.0f) + key(0x20) - key(0x1E), -1.0f, 1.0f);
        const float dy = std::clamp((ours ? -stick(pad.sThumbRY) : 0.0f) + key(0x1F) - key(0x11), -1.0f, 1.0f);
        const float edge = 0.5f / (float) times, speed = 0.8f / (float) times * (float) span;
        x = std::clamp(x + dx * speed, edge, 1.0f - edge);
        y = std::clamp(y + dy * speed, edge, 1.0f - edge);
    }

    g_labZoomed = times;
    ZoomLab(times, x, y);
}

// ---- "Help me choose the style" (DlssNr_StyleQuest.h has the rounds) ----

struct Styling
{
    enum class At
    {
        Off,
        Walk,   // to where the pictures are to be of; the game has its gamepad
        First,  // the first two are being made
        Ready,  // what to press is said
        Round,  // a few pictures, and what each of them is set to
        Result
    };
    At at = At::Off;
    bool faces = false; // only them
    DlssNrStyle::Quest quest;
    DlssNrStyle::Look yours, found;
    int on = 0;                 // which of them is on the screen, from the left
    unsigned int seen = 0;      // a bit each
    bool turned = false;        // of the last question the first of the two is not always what was found
    bool shown = false;         // two of them are there: enough to begin with
    bool whole = false;         // all of them are
    bool old = false;           // at the end: what there was is on
    int choice = 0;             // rounds asked
    double since = 0.0;
};

static Styling g_styling;
static std::optional<DlssNrStyle::Look> g_styleBefore; // what the last choice has replaced
static std::optional<DlssNrStyle::Look> g_styleFound;  // and not decided on: it was stopped before the end

static DlssNrStyle::Look LookNow(Config* config)
{
    DlssNrStyle::Look l;
    l.style = (int) std::min(config->DlssNrStyle.value_or_default(), 2u);
    l.passes = config->DlssNrPasses.value_or_default() > 1 ? config->DlssNrPassStyles.value_or_default() : std::string();
    l.strength = config->DlssNrTransferStrength.value_or_default(), l.tone = config->DlssNrLocalTone.value_or_default();
    l.colour = config->DlssNrColourStrength.value_or_default(), l.structure = config->DlssNrLocalStructure.value_or_default();
    l.skin = config->DlssNrSkinStructure.value_or_default(), l.outlines = config->DlssNrCleanOutlines.value_or_default();
    l.skinStrength = config->DlssNrSkinStrength.value_or_default(), l.skinColour = config->DlssNrSkinColour.value_or_default();
    l.skinSoft = config->DlssNrSkinSoftness.value_or_default();
    return l;
}

// Only what is another one: what was never set stays so.
static void LookPut(Config* config, const DlssNrStyle::Look& l)
{
    const auto now = LookNow(config);

    if (l.style != now.style) config->DlssNrStyle = (uint32_t) l.style;
    if (l.passes != now.passes) config->DlssNrPassStyles = l.passes;
    if (l.strength != now.strength) config->DlssNrTransferStrength = l.strength;
    if (l.tone != now.tone) config->DlssNrLocalTone = l.tone;
    if (l.colour != now.colour) config->DlssNrColourStrength = l.colour;
    if (l.structure != now.structure) config->DlssNrLocalStructure = l.structure;
    if (l.skin != now.skin) config->DlssNrSkinStructure = l.skin;
    if (l.outlines != now.outlines) config->DlssNrCleanOutlines = l.outlines;
    if (l.skinStrength != now.skinStrength) config->DlssNrSkinStrength = l.skinStrength;
    if (l.skinColour != now.skinColour) config->DlssNrSkinColour = l.skinColour;
    if (l.skinSoft != now.skinSoft) config->DlssNrSkinSoftness = l.skinSoft;

    config->SaveIni();
    ProfileKeeps(config);
    RequestSettleReset();
}

static std::string LookSaid(const DlssNrStyle::Look& l)
{
    static const char* const kStyle[] = { "Default", "Natural", "Cinematic" };
    auto part = [](const char* name, float v) { return std::string(Lang::T(name)) + " " + std::to_string((int) lroundf(v * 100.0f)) + "%"; };
    std::string s = std::string(Lang::T(kStyle[std::clamp(l.style, 0, 2)])) + ", " + part("strength", l.strength) + ", " + part("contrast", l.tone) + ", " +
                    part("colour", l.colour) + ", " + part("relief", l.structure);

    if (l.skin >= 0.0f)
        s += ", " + part("skin", l.skin);

    if (std::fabs(l.skinStrength - 1.0f) > 0.005f)
        s += ", " + part("strength on the skin", l.skinStrength);

    if (std::fabs(l.skinColour - 1.0f) > 0.005f)
        s += ", " + part("colours of the skin", l.skinColour);

    if (l.skinSoft > 0.005f)
        s += ", " + part("softness of the skin", l.skinSoft);

    if (l.outlines > 0.0f)
        s += std::string(", ") + Lang::T("outlines cleaned");

    return s;
}

// How far one has come. Where it was never written down, what is set says it.
static int TutorStep()
{
    const Config& c = *Config::Instance();

    if (const int step = c.MenuTutorialStep.value_or_default(); step >= 0)
        return std::min(step, 2);

    const bool styled = c.DlssNrStyle.has_value() || c.DlssNrTransferStrength.has_value() || c.DlssNrLocalTone.has_value() || c.DlssNrColourStrength.has_value() ||
                        c.DlssNrLocalStructure.has_value() || c.DlssNrSkinStructure.has_value();
    return c.DlssNrCalibrateScale.value_or_default() <= 0 ? 0 : styled ? 2 : 1;
}

static void TutorProgress(int step)
{
    Config* config = Config::Instance();

    if (TutorStep() >= step && config->MenuTutorialStep.value_or_default() >= 0)
        return;

    config->MenuTutorialStep = std::max(step, TutorStep());
    config->SaveTutorial();
}

static void StyleOff()
{
    if (g_styling.at == Styling::At::Off)
        return;

    EndLabStyle();
    g_styling.at = Styling::At::Off;
}

static void StyleWalk()
{
    auto& s = g_styling;
    s.at = Styling::At::Walk;
    s.since = ImGui::GetTime();
    g_hands.Forget();
}

// Of Options(), from the left. Which one is which is not said of the last two.
static int StyleOption(int place) { return g_styling.quest.Asking() == DlssNrStyle::Ask::Whole && g_styling.turned ? 1 - place : place; }

// What one of them is set to. Of the last two only a number.
static std::string StyleValue(int place)
{
    using Ask = DlssNrStyle::Ask;
    const auto& q = g_styling.quest;
    static const char* const kStyle[] = { "Default", "Natural", "Cinematic" };

    if (place < 0 || place >= (int) q.Options().size())
        return "";

    const auto& l = q.Options()[(size_t) StyleOption(place)];

    switch (q.Asking())
    {
    case Ask::Style: return Lang::T(kStyle[std::clamp(l.style, 0, 2)]);
    case Ask::Outlines: return Lang::T(l.outlines > 0.0f ? "cleaned" : "as they are");
    case Ask::Whole:
    case Ask::Done: return std::to_string(place + 1);
    default: return std::to_string((int) lroundf(q.ValueOf(l) * 100.0f)) + "%";
    }
}

// The skin can be told from the rest here.
static bool SkinApart(Config* config)
{
    const auto state = GetSkinState();
    return !IsRunningVk() && !config->DlssNrPeriphery.value_or_default() && !config->DlssNrPreSr.value_or_default() && state != SkinState_Periphery && state != SkinState_Not &&
           state != SkinState_Unknown;
}

static bool StyleThere(int place) { return LabStyleThere(g_styling.quest.Options()[(size_t) StyleOption(place)]); }

static void StyleRound()
{
    auto& s = g_styling;
    s.at = Styling::At::Round;
    s.shown = s.whole = false;
    s.turned = (GetTickCount64() / 7 + (unsigned long long) s.choice * 3) % 2 == 1;
    s.on = StyleOption(s.quest.KeptIndex());
    s.seen = 1u << s.on;
    s.since = ImGui::GetTime();
    WantLabStyle(s.quest.Wants());
}

// Everything of this place was asked.
static void StyleDone()
{
    auto& s = g_styling;

    s.found = s.quest.Kept();
    g_styleFound = s.found == s.yours ? std::nullopt : std::optional(s.found);
    LOG_INFO("DLSS 5 style: {} rounds: {}", s.choice, LookSaid(s.found));
    s.at = Styling::At::Result;
    s.old = false;
    WantLabStyle({ s.found, s.yours });
}

static bool StyleWalks() { return g_styling.at == Styling::At::Walk; }

// The first pass at the size it really has.
static DlssNrChoose::Combo ComboNow(Config* config, bool own);

static DlssNrChoose::Combo StyleSizes(Config* config)
{
    const int passes = std::clamp((int) config->DlssNrPasses.value_or_default(), 1, 3);
    const float pace = !config->DlssNrCacheEnabled.value_or_default() ? 1.0f : std::max(config->DlssNrPace.value_or_default(), (float) config->DlssNrCacheInterval.value_or_default());
    return ComboNow(config, config->DlssNrSpreadPasses.value_or_default() && config->DlssNrSharePasses.value_or_default() == 0 && pace >= (float) passes);
}

static bool g_facesNext = false; // the whole style was just set: the faces are what comes after it

// hit: left, right, this one, no difference, back.
static void StyleTick(const LabStatus& lab, const bool (&hit)[5])
{
    using At = Styling::At;
    auto& s = g_styling;

    if (s.at == At::Walk)
    {
        if (LeftToBegin(false) > 0.0)
            return;

        s.quest.Start(s.yours, s.faces, SkinApart(Config::Instance()));

        if (StartLabStyle(StyleSizes(Config::Instance()), s.quest.Wants()))
            s.at = At::First, s.since = ImGui::GetTime();
        else
            StyleOff();

        return;
    }

    // It came to nothing: the menu comes back and says why.
    if (!lab.style)
    {
        StyleOff();
        return;
    }

    if (s.at == At::First)
    {
        if (hit[4])
            StyleOff();
        else if (const auto& o = s.quest.Options(); LabStyleThere(s.quest.Kept()) && std::count_if(o.begin(), o.end(), LabStyleThere) >= 2)
        {
            s.at = At::Ready;
        }

        return;
    }

    if (s.at == At::Ready)
    {
        ShowLabStyle(s.quest.Kept());

        if (hit[4])
            StyleOff();
        else if (hit[2])
            StyleRound();

        return;
    }

    if (s.at == At::Result)
    {
        if (hit[0] || hit[1])
            s.old = !s.old;

        ShowLabStyle(s.old ? s.yours : s.found);

        // A: the one that is on the screen.
        if (hit[2] || hit[4])
            TutorProgress(2), g_tutor.styled = true, g_facesNext = !s.faces;

        if (hit[2])
        {
            const auto take = s.old ? s.yours : s.found, yours = s.yours;
            StyleOff();
            g_styleFound.reset();

            if (!(take == yours))
            {
                g_styleBefore = yours;
                LookPut(Config::Instance(), take);
                LOG_INFO("DLSS 5 style: taken: {}", LookSaid(take));
            }
        }
        else if (hit[4])
            StyleOff(), g_styleFound.reset();

        return;
    }

    // Enough of it: what was found so far is held against what there was.
    if (hit[4])
    {
        s.quest.Enough();
        s.quest.On() ? StyleRound() : StyleDone();
        return;
    }

    const auto& options = s.quest.Options();
    const int count = (int) options.size(), there = (int) std::count_if(options.begin(), options.end(), LabStyleThere);

    if (!s.shown)
    {
        ShowLabStyle(s.quest.Kept());

        if (there < 2 || !LabStyleThere(s.quest.Kept()))
            return;

        s.shown = true;
        s.since = ImGui::GetTime();
        ++s.choice;
    }

    // Nobody can choose between pictures that are the same.
    if (!s.whole && there == count)
    {
        s.whole = true;
        const double differs = LabStyleDiffers(options.front(), options.back());
        LOG_INFO("DLSS 5 style: question {}.{}, {} pictures, {} to {}: something to see on {:.2f}% of the picture", (int) s.quest.Asking() + 1, s.quest.Turn() + 1, count,
                 LookSaid(options.front()), LookSaid(options.back()), differs);

        if (differs >= 0.0 && differs < DlssNrStyle::kSeen)
        {
            s.quest.Say(DlssNrStyle::Quest::kUnseen);
            s.quest.On() ? StyleRound() : StyleDone();
            return;
        }
    }

    // Those that are made already: the others are passed over until they are there.
    if (const int way = hit[1] ? 1 : hit[0] ? -1 : 0; way != 0)
        for (int to = s.on + way; to >= 0 && to < count; to += way)
            if (StyleThere(to))
            {
                s.on = to, s.seen |= 1u << to;
                // What comes after this one, should it be the one.
                WantLabStyle(s.quest.Wants(StyleOption(to)));
                break;
            }

    // Only once all of them were looked at.
    if (hit[2] && s.seen != (1u << count) - 1)
        Note(there < count ? "One moment: one more is being made" : "Look at the ones with a dot too, then answer"), g_noteUntil += 2.0;
    else if (hit[2])
    {
        static char kept[160];

        if (s.quest.Asking() != DlssNrStyle::Ask::Whole)
            snprintf(kept, sizeof(kept), Lang::T("Kept: %s"), StyleValue(s.on).c_str()), Note(kept);
        else
            Note("Noted");

        LOG_INFO("DLSS 5 style: question {}.{}: {}", (int) s.quest.Asking() + 1, s.quest.Turn() + 1, LookSaid(options[(size_t) StyleOption(s.on)]));
        s.quest.Say(StyleOption(s.on));
        s.quest.On() ? StyleRound() : StyleDone();
        return;
    }

    ShowLabStyle(options[(size_t) StyleOption(s.on)]);
}

// Of the size of the screen, to be read from a sofa.
static float PanelText() { return std::max(ImGui::GetMainViewport()->WorkSize.y * 0.0255f, 17.0f); }

// By itself, once nothing is touched: seen coming, and any movement puts it off.
static void BeginsText(double left)
{
    if (left <= 3.0)
    {
        char text[16];
        snprintf(text, sizeof(text), "%d", std::max((int) std::ceil(left), 1));
        Panel::Words(text, 2.6f, Panel::kGreen, true);
        return;
    }

    Panel::Plain(Lang::T("Let go of the controls: it begins by itself."));
    Panel::Small(Lang::T("Opening the menu only makes it wait."));
}

static void PreparedText(float part, bool pad)
{
    Panel::Title(Lang::T("The pictures of your game are being prepared"));
    Panel::Gap(0.1f);
    Panel::Bar(part, 26.0f);
    Panel::Gap(0.1f);
    Panel::Small(Lang::T("The game does not get your controls meanwhile."), Panel::kSoft);
    Panel::Key(pad ? "B" : Lang::T("Backspace"), Lang::T("stop"), false, false, 0.85f);
}

static void DrawStyling()
{
    using At = Styling::At;
    using Ask = DlssNrStyle::Ask;
    const auto& s = g_styling;
    const bool pad = g_labPad;

    if (s.at == At::Off)
        return;

    const bool above = s.at == At::Walk || s.at == At::First;
    const bool below = s.at == At::Round || s.at == At::Result;
    Panel::g.pad = pad;

    if (Panel::Begin("DlssNrStyling", above ? 0.07f : below ? 0.975f : 0.5f, below ? 0.9f : 0.5f, PanelText(), s.at == At::Round, s.at == At::Round ? 0.72f : 0.93f))
    {
        auto say = [](const char* text) { return Lang::T(text); };
        auto key = [pad](const char* button, const char* arrow) { return std::string(pad ? button : arrow); };

        if (s.at == At::Round && !s.shown)
            Panel::Plain(say("One moment..."));
        else if (s.at == At::Round)
        {
            // Where to look, and nothing of what they are.
            static const char* const kWhere[] = { "the character of the picture", "how much DLSS 5 changes", "light and shade", "the colours",      "the relief: folds, pores, stone, bark",
                                                  "the edges of the characters", "how much DLSS 5 changes, with all the rest as you chose it", "the colours, with all the rest as you chose it", "the skin: how marked it is", "the skin: how much DLSS 5 changes it", "the skin: its colours", "the skin: how soft it is", "the whole picture" };
            // How far one is, and how near already.
            char text[64];
            snprintf(text, sizeof(text), Lang::T("Step %d of %d: "), s.quest.Step(), s.quest.Steps());
            Panel::Words(text, 1.1f, Panel::kSoft);
            ImGui::SameLine(0.0f, 0.0f);

            Panel::Words(say(kWhere[std::min((int) s.quest.Asking(), (int) Ask::Whole)]), 1.1f, Panel::kWhite, true);

            if (const bool noted = g_note != nullptr && ImGui::GetTime() < g_noteUntil; noted || (s.quest.Turn() > 0 && s.quest.Asking() != Ask::StrengthAgain && s.quest.Asking() != Ask::ColourAgain))
            {
                ImGui::SameLine(0.0f, Panel::g.unit * 1.2f);
                Panel::Words(noted ? Lang::T(g_note) : say("closer around what you chose"), 1.0f, noted ? Panel::kGreen : Panel::kSoft, noted);
            }

            std::vector<std::string> names;
            unsigned int there = 0;

            for (int i = 0; i < (int) s.quest.Options().size(); ++i)
                names.push_back(StyleValue(i)), there |= StyleThere(i) ? 1u << i : 0u;

            BoxesText(names, s.on, there, s.seen);

            if (s.quest.Asking() != Ask::Whole)
                Panel::Small(say(s.faces ? "Look at the face only: move the larger one onto it." : "Look at the whole picture, not at the faces: they are calibrated on their own."));

            RoundKeys(pad, "enough", s.quest.Options().size() > 2);
        }
        else if (s.at == At::Walk)
        {
            Panel::Title(say(s.faces ? "Show a face on the screen, close and well lit, then touch nothing." : "Choose a beautiful place, with light and colours, then touch nothing."));
            Panel::Plain(say(s.faces ? "A close conversation or the photo mode of the game are ideal." : "A landscape or a well lit room: anything that looks like your game."));
            BeginsText(LeftToBegin(false));
        }
        else if (s.at == At::First)
        {
            // Some eight seconds: the moment, then two of them.
            const float t = (float) (ImGui::GetTime() - s.since);
            PreparedText(1.0f - std::exp(-t / 5.0f), pad);
        }
        else if (s.at == At::Ready)
        {
            Panel::Title(say("You will see the same picture in a few versions. Which one do you like best?"));
            Panel::Plain(say("From the lowest to the highest, then closer and closer around the one you chose. It all begins at 100%: at the end you compare with what you had before."));
            Panel::Gap();
            Panel::List({ { key("LB|RB", "<|>"), say("from one to the other") }, { key("A", "^"), say("the one on the screen") },
                          { key("RT", say("Enter")), say("closer") }, { MoveKeys(pad), say("move it") }, { key("B", Lang::T("Backspace")), say("enough, on to the last question") } });
            Panel::Rule();
            Panel::Key(key("A", "^"), say("begin"), false, true, 1.15f);
        }
        else if (s.found == s.yours)
        {
            // None of the pictures were different enough to be asked about.
            if (s.quest.Round() == 0)
            {
                Panel::Words(say(s.faces ? "No skin was seen on this picture." : "No difference was seen on this picture."), 1.25f, Panel::kOrange, true);
                Panel::Plain(say(s.faces ? "Nothing changes. Show a face closer, and try again." : "Nothing changes. Try again in another place."));
            }
            else
            {
                Panel::Words(say("You preferred the settings you began with: nothing changes."), 1.25f, Panel::kGreen, true);
                Panel::Plain(LookSaid(s.yours).c_str());
            }

            Panel::Key(key("A", "^"), say("back to the menu"), false, true);
        }
        else
        {
            Panel::Words(say(s.old ? "What you had before:" : "What you found:"), 1.25f, s.old ? Panel::kWhite : Panel::kGreen, true);
            Panel::Plain(LookSaid(s.old ? s.yours : s.found).c_str());

            Panel::Row({ { key("LB|RB", "<|>"), say("before, after") }, { key("A", "^"), say("keep the one on the screen"), true }, { key("B", Lang::T("Backspace")), say("change nothing") } });
        }
    }

    Panel::End();
}

// In the tab DLSS 5 Style, on top of it.
static void StyleBegin(Config* config, bool faces = false)
{
    auto& s = g_styling;
    g_labAt = -1;
    ShowLab(-1);
    s = {};
    s.faces = faces;
    s.yours = s.found = LookNow(config);
    g_styleFound.reset();
    StyleWalk();
}

static void StyleHelp(Config* config, const CostStatus& costs, const LabStatus& lab)
{
    auto& s = g_styling;
    ImGui::TextWrapped("%s", Lang::T("Your game is shown in several versions, and you choose the most beautiful one each time. The sliders below are then set for you."));
    // With DLSS 5 off the whole page says so.
    if (Config::Instance()->DlssNrEnabled.value_or_default())
        WhyGrey(WhyIdle(costs));

    ImGui::BeginDisabled(costs.measuring || !costs.valid || LabLooking());

    if (ImGui::Button("Calibrate everything##style"))
        StyleBegin(config);

    ImGui::EndDisabled();
    HelpMarker("Style, strength, contrast, colours, relief and outlines, one after the other. 17 questions at most, a few minutes.\n"
               "For each one: four pictures, from the lowest to the highest, then three closer around your choice, then three closer still.\n"
               "It all begins at 100%, whatever you had set. At the end you compare with what you had, and keep the one you like.\n"
               "It does not slow the game down. Do \"Help me choose\" first, in the tab DLSS 5 Lab: it changes the picture too.");
    ImGui::SameLine();
    ImGui::BeginDisabled(costs.measuring || !costs.valid || LabLooking());

    if (ImGui::Button("Calibrate the faces##style"))
        g_facesNext = false, StyleBegin(config, true);

    if (g_facesNext && !LabLooking())
        CallsFor(Next::Faces);

    ImGui::EndDisabled();
    HelpMarker("Only the skin: its relief, how strong DLSS 5 is on it, its colours, and how soft it is. 13 questions at most, some two minutes.\n"
               "You show a face on the screen, close and well lit. Do it after \"Calibrate everything\".");

    if (g_styleBefore.has_value())
    {
        ImGui::SameLine();

        if (ImGui::Button("Undo##style"))
            LookPut(config, *g_styleBefore), g_styleBefore.reset();
    }

    if (!SkinApart(config))
        WhyGrey(config->DlssNrPeriphery.value_or_default() && !IsRunningVk()
                    ? "\"Calibrate the faces\" only sets the relief of the skin while Periphery is on. Turn it off to set strength, colours and softness too."
                    : "\"Calibrate the faces\" only sets the relief of the skin here.");

    if (g_styleFound.has_value() && !LabLooking())
    {
        ImGui::TextWrapped(Lang::T("Found, but not in use yet: %s"), LookSaid(*g_styleFound).c_str());

        if (ImGui::Button("Use it"))
        {
            g_styleBefore = LookNow(config);
            LookPut(config, *g_styleFound);
            g_styleFound.reset();
        }
        else
            CallsFor(Next::UseStyle);
    }

    if (!lab.said.empty())
        ImGui::TextWrapped("%s", Lang::T(lab.said.c_str()));
}

static bool StylingOn() { return g_styling.at != Styling::At::Off; }

// What the game is not given. Never let go of while a button is down: the one that ended it is not for the game.
static bool LabPressed()
{
    for (int vk : { VK_LEFT, VK_RIGHT, VK_UP, VK_DOWN, VK_BACK, VK_SPACE })
        if (OptiInput::KeyDown(vk))
            return true;

    return g_hands.buttons != 0;
}

static void LabHold(OptiInput::Hold hold)
{
    static OptiInput::Hold now = OptiInput::Hold::None;

    if (hold == now || (hold == OptiInput::Hold::None && LabPressed()))
        return;

    now = hold;
    OptiInput::HoldGamepad(hold);
    // Before a picture there is nothing to walk to: the keys of that move the larger one.
    OptiInput::HoldKeyboard(hold == OptiInput::Hold::None ? OptiInput::HoldKeys::None : hold == OptiInput::Hold::All ? OptiInput::HoldKeys::All : OptiInput::HoldKeys::Arrows);
}

// ---- The tutorial ---------------------------------------------------------------------------------------------------------

static void TutorOff(Config* config)
{
    config->MenuTutorial = false;
    config->SaveTutorial();
}

// Without its file there is nothing to propose.
static bool ModelThere()
{
    static const bool there = Util::FindFilePath(Util::DllPath().remove_filename(), "nvngx_dlssnr.dll").has_value() ||
                              Util::FindFilePath(Util::ExePath().remove_filename(), "nvngx_dlssnr.dll").has_value();
    return there;
}

static bool TutorWalks(bool there, bool ours, const XINPUT_GAMEPAD& pad)
{
    constexpr int kStick = 14000;
    bool walks = there && (std::abs((int) pad.sThumbLX) > kStick || std::abs((int) pad.sThumbLY) > kStick);

    for (const UINT scan : { 0x11u, 0x1Eu, 0x1Fu, 0x20u })
        walks = walks || (ours && OptiInput::KeyDown((int) MapVirtualKeyW(scan, MAPVK_VSC_TO_VK)));

    return walks;
}

static int TutorTimes()
{
    const int chosen = std::clamp(Config::Instance()->DlssNrCalibrateFrameGen.value_or_default(), 0, 4);
    return std::max(chosen == 0 ? FrameGenFound() : chosen, 1);
}

// How good DLSS 5 can be at that rate on the screen (DlssNrChoose::Level), as "Help me choose" will find it.
static int TutorLevel(int rate, int times)
{
    const auto& t = g_tutor;
    const auto config = Config::Instance();
    const auto& costs = Costs();
    const auto lab = GetLab();

    if (t.refused > 0 && times <= t.refusedTimes && rate >= t.refused)
        return 0;

    const float pace = config->DlssNrPace.value_or_default();
    const int turn = !config->DlssNrCacheEnabled.value_or_default() ? 1 : std::clamp((int) lroundf(pace > 1.0f ? pace : (float) config->DlssNrCacheInterval.value_or_default()), 1, 16);
    const auto cost = lab.cost.pixels > 0.0 ? lab.cost : DlssNrChoose::CostOf(StyleSizes(config), turn, std::max(costs.mean, 0.1), config->DlssNrLighter.value_or_default());
    DlssNrChoose::Room room;
    room.lighter = config->DlssNrLighter.value_or_default();
    // Frames that are made up cost something too, and what the game takes was read without them.
    room.game = std::max(costs.heavy, 0.0) + (times > 1 && TutorTimes() == 1 ? 1.5 : 0.0);
    room.frame = 1000.0 * times / rate * std::clamp(config->DlssNrAutoMaxLoad.value_or_default() * 0.01, 0.5, 0.99);
    // As the guide is begun.
    room.pace = std::max(config->DlssNrMaxPace.value_or_default(), g_chooseSpeed ? 4 : 1);
    return DlssNrChoose::Level(cost, room);
}

// The rates this screen can show, 60 to begin with: what does not go there is seen to afterwards.
static void TutorRates()
{
    auto& t = g_tutor;
    // The one the game is on.
    const int now = Util::GetActiveRefreshRate(MenuCommon::Handle()), screen = now > 24 ? now : 60;
    const int set = Config::Instance()->DlssNrCalibrateScreenFps.value_or_default(), first = set > 0 ? set : 60;
    // One that a screen of a pace of its own cannot show evenly is left out.
    const bool fixed = Vrr::Now(MenuCommon::Handle()) == Vrr::State::Off;
    t.rates.clear();

    for (const int rate : { 30, 40, 48, 50, 60, 72, 75, 90, 120, 144, 165, 240 })
        if (rate <= std::max(screen + 1, 30) && (rate == 30 || rate == 60 || (fixed ? std::abs(std::lround((double) screen / rate) * rate - screen) <= 1 : rate != 48 && rate != 72)))
            t.rates.push_back(rate);

    if (set > 0 && std::find(t.rates.begin(), t.rates.end(), set) == t.rates.end())
        t.rates.push_back(set), std::sort(t.rates.begin(), t.rates.end());

    t.rate = 0;

    for (int i = 0; i < (int) t.rates.size(); ++i)
        if (t.rates[(size_t) i] <= first)
            t.rate = i;

    LOG_INFO("DLSS 5 tutorial: the game takes {:.1f} ms, {:.1f} where it is heavy, DLSS 5 {:.1f}, frame generation x{}, the screen {} Hz; of 5, 30: {}, 60: {}, 60 with frame generation: {}", Costs().game, Costs().heavy, Costs().mean,
             TutorTimes(), screen, TutorLevel(30, TutorTimes()), TutorLevel(60, TutorTimes()), TutorLevel(60, 2));
}

// The limit that goes with it, and V-Sync where the screen has a pace of its own that the rate fits. Not where frames are made that are not
// OptiScaler's: what the limit counts is not known there.
static bool TutorSyncs(int rate, bool& sync)
{
    const auto config = Config::Instance();
    const auto& state = State::Instance();
    const bool ours = state.currentFG != nullptr && state.currentFG->IsActive() && !state.currentFG->IsPaused();
    const int screen = Util::GetActiveRefreshRate(MenuCommon::Handle());
    sync = state.swapchainApi != Vulkan && !state.dxgiOnVulkan && !config->ForceVsync.has_value() && Vrr::Now(MenuCommon::Handle()) == Vrr::State::Off && rate > 0 &&
           std::abs(std::lround((double) screen / rate) * rate - screen) <= 1;
    return ours || TutorTimes() == 1;
}

static void TutorPace(Config* config, int rate)
{
    bool sync = false;

    // As fast as it goes: no limit, and no V-Sync of ours, which would be one. Said in the box.
    if (g_tutor.unlimited)
    {
        const bool waits = config->ForceVsync.value_or(false);
        config->FramerateLimit = 0.0f;

        if (waits)
        {
            config->ForceVsync.reset();

            if (auto& state = State::Instance(); state.activeFgOutput == FGOutput::XeFG && state.currentFG != nullptr)
                state.WAR_xefgRequestFGToggle = true;
        }

        config->SaveIni();
        LOG_INFO("DLSS 5 tutorial: without a limit, {} at least{}", rate, waits ? ", V-Sync as the game does" : "");
        return;
    }

    if (!TutorSyncs(rate, sync))
        return;

    config->FramerateLimit = (float) rate;

    if (sync)
    {
        config->ForceVsync = true;

        // As the menu does it, for XeLL.
        if (auto& state = State::Instance(); state.activeFgOutput == FGOutput::XeFG && state.currentFG != nullptr)
            state.WAR_xefgRequestFGToggle = true;
    }

    config->SaveIni();
    LOG_INFO("DLSS 5 tutorial: limited to {}{}", rate, sync ? ", V-Sync on" : "");
}

static void TutorGuide()
{
    ChooseBegin();
    g_tutor.at = Tutor::At::Lab, g_tutor.pending = false;
}

// The rate is chosen: on with it, or what it takes is said.
static void TutorGo()
{
    auto& t = g_tutor;
    const int rate = t.rates[(size_t) t.rate];

    if (TutorLevel(rate, TutorTimes()) > 0)
    {
        TutorGuide();
        return;
    }

    t.other = 0;

    for (const int r : t.rates)
        if (r < rate && TutorLevel(r, TutorTimes()) > 0)
            t.other = r;

    t.at = Tutor::At::TooMany, t.since = ImGui::GetTime(), t.armed = false;
    LOG_INFO("DLSS 5 tutorial: {} does not go with frame generation x{}, with x2 it would be {} of 5, {} would do", rate, TutorTimes(), TutorLevel(rate, 2), t.other);
}

static void TutorTake(int rate)
{
    Config* config = Config::Instance();
    config->DlssNrCalibrateScreenFps = rate;
    LOG_INFO("DLSS 5 tutorial: {} frames a second", rate);
    TutorPace(config, rate);
}

static void TutorFps()
{
    TutorRates();
    g_tutor.unlimited = false;
    g_tutor.at = Tutor::At::AskFps, g_tutor.since = ImGui::GetTime(), g_tutor.armed = false;
}

// Whether it is time to ask, and the answer.
static void TutorTick(bool menuOpen, bool idle)
{
    using At = Tutor::At;
    auto& t = g_tutor;
    Config* config = Config::Instance();
    const double now = ImGui::GetTime(), span = std::clamp(now - t.last, 0.0, 0.25);
    const auto& costs = Costs();
    t.last = now, t.span = span;

    if (t.calibrated < 0)
        t.calibrated = costs.calibrated;

    // From what is set, once: a choice that is not calibrated yet is no step.
    if (config->MenuTutorialStep.value_or_default() < 0)
        config->MenuTutorialStep = TutorStep();

    // Whoever began it.
    if (costs.calibrated != t.calibrated)
    {
        t.calibrated = costs.calibrated;

        if (config->DlssNrCalibrateScale.value_or_default() > 0)
            TutorProgress(1);

        if (costs.good && !t.askedStyle)
            t.styleAt = now + 7.0;
    }

    // Begun from the menu it closes a moment later.
    if (menuOpen && !((t.at == At::AskFps || t.at == At::TooMany) && now - t.since < 0.5))
    {
        if (TutorAsks())
            t.at = At::Off, t.asked = true;

        t.styleAt = -1.0, t.doneUntil = -1.0;
        t.walked = std::min(t.walked, 100.0);
        return;
    }

    if (t.at == At::Wait)
    {
        // The first seconds are those of a model that is being made.
        if (costs.valid && costs.game >= 0.0 && !costs.measuring && now - t.since > 5.0)
            TutorFps();

        return;
    }

    if (!config->MenuTutorial.value_or_default() || TutorAsks() || !idle || costs.measuring)
        return;

    const int step = TutorStep();
    const bool style = step == 1 && t.styleAt > 0.0 && now > t.styleAt, lab = step == 0 && !t.asked;
    // Frame generation was missing, and is there now.
    const bool go = t.pending && t.rate < (int) t.rates.size() && TutorTimes() > 1 && TutorLevel(t.rates[(size_t) t.rate], TutorTimes()) > 0;

    if (!style && !lab && !go)
        return;

    // Off it can be switched on. On and not running there is something else to be seen to first, and the menu says what.
    if (UpscalerInstances::Primary() == nullptr || (config->DlssNrEnabled.value_or_default() ? !costs.valid || costs.game < 0.0 : style || !ModelThere()))
        return;

    DWORD foreground = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &foreground);
    XINPUT_GAMEPAD pad {};
    const bool there = OptiInput::ReadGamepad(pad), ours = foreground == GetCurrentProcessId();
    g_hands.Tick(ours, there, pad);

    // In the menus of a game a direction is not held for long.
    t.holding = TutorWalks(there, ours, pad) ? t.holding + span : 0.0;

    if (t.holding > 0.7)
        t.walked += span;

    if ((!style && t.walked < (go ? 1.5 : 4.0)) || g_hands.Still() < 1.0)
        return;

    if (go)
    {
        LOG_INFO("DLSS 5 tutorial: frame generation is on, and it goes on");
        TutorGuide();
        return;
    }

    t.at = style ? At::AskStyle : At::AskLab;
    t.since = now, t.armed = false, t.never = false;
    (style ? t.askedStyle : t.asked) = true;
    t.styleAt = -1.0;
    g_backUntil = -1.0;
    LOG_INFO("DLSS 5 tutorial: asked about {}", style ? "the style" : "DLSS 5 Lab");
}

// One question is on the screen.
static void TutorAnswer()
{
    using At = Tutor::At;
    auto& t = g_tutor;
    Config* config = Config::Instance();
    const double now = ImGui::GetTime();

    DWORD foreground = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &foreground);
    const bool ours = foreground == GetCurrentProcessId();
    XINPUT_GAMEPAD pad {};
    const bool there = OptiInput::ReadGamepad(pad);
    g_hands.Tick(ours, there, pad);

    if (t.at == At::Wait)
    {
        LabHold(OptiInput::Hold::None);

        // It does not come: the menu says why.
        if (now - t.since > 40.0)
            t.at = At::Off, g_tabWanted = "DLSS 5";

        return;
    }

    // One walks on: not now, then. It comes back at another stop, twice at most.
    {
        t.away = TutorWalks(there, ours, pad) ? t.away + t.span : 0.0;

        if (t.away > 1.2)
        {
            LOG_INFO("DLSS 5 tutorial: walked on");
            const bool again = ++t.passed < 3;

            if (t.at == At::AskStyle)
                t.askedStyle = !again, t.styleAt = again ? now + 5.0 : -1.0;
            else if (t.at == At::SwitchOn)
                t.pending = true, --t.passed;
            else
                t.asked = !again;

            t.at = At::Off, t.stay = true, t.walked = t.away = 0.0;
            return;
        }
    }

    auto on = [&](int vk, int mask) { return ours && (OptiInput::KeyDown(vk) || (there && (pad.wButtons & mask) != 0)); };
    const bool down[5] = { on(VK_UP, XINPUT_GAMEPAD_A), on(VK_BACK, XINPUT_GAMEPAD_B), on(VK_DOWN, XINPUT_GAMEPAD_Y),
                           on(VK_LEFT, XINPUT_GAMEPAD_LEFT_SHOULDER | XINPUT_GAMEPAD_DPAD_LEFT), on(VK_RIGHT, XINPUT_GAMEPAD_RIGHT_SHOULDER | XINPUT_GAMEPAD_DPAD_RIGHT) };
    static bool before[5] = { true, true, true, true, true };
    bool hit[5] {}, any = false;

    for (int i = 0; i < 5; ++i)
        hit[i] = t.armed && down[i] && !before[i], before[i] = down[i], any = any || down[i];

    // Anything but these gives the game its buttons back. After one of them the next may come at once.
    if (hit[0] || hit[1] || hit[2] || hit[3] || hit[4])
        t.answered = now;

    if (!any)
        t.armed = g_hands.Still() > 0.6 || now - t.answered < 1.5;

    LabHold(t.armed ? OptiInput::Hold::Buttons : OptiInput::Hold::None);

    if (t.at == At::AskFps || t.at == At::AskLeast)
    {
        const bool least = t.at == At::AskLeast;
        const int count = (int) t.rates.size();

        if (hit[3] || hit[4])
            t.rate = std::clamp(t.rate + (hit[4] ? 1 : -1), 0, least ? count - 1 : count);

        if (hit[0] && t.rate >= count)
        {
            TutorRates();
            t.unlimited = true;
            t.at = At::AskLeast, t.since = now;
        }
        else if (hit[0])
        {
            t.unlimited = least;
            TutorTake(t.rates[(size_t) t.rate]);

            t.load = std::clamp((int) lroundf(config->DlssNrAutoMaxLoad.value_or_default()), 60, 99);

            // Without a limit the graphics card is always full: how hard it may work is no question then.
            if (!least)
                t.at = At::AskLoad;
            else if (TutorTimes() > 1)
                TutorGo();
            else
                t.at = At::AskMade;

            t.since = now;
        }
        else if (hit[1] && least)
            t.at = At::AskFps, t.since = now, t.rate = count, t.unlimited = false;
        else if (hit[1])
            t.at = At::Off, t.stay = true;

        return;
    }

    // Back to where the number was chosen.
    const At number = t.unlimited ? At::AskLeast : At::AskFps;

    if (t.at == At::AskLoad)
    {
        // In fives, and 99 at the end of them.
        if (hit[3])
            t.load = std::max((t.load + 4) / 5 * 5 - 5, 60);
        else if (hit[4])
            t.load = std::min(t.load / 5 * 5 + 5, 99);

        if (hit[1])
            t.at = number, t.since = now;
        else if (hit[0])
        {
            config->DlssNrAutoMaxLoad = (float) t.load;
            LOG_INFO("DLSS 5 tutorial: the graphics card at {}% at most", t.load);

            // Seen to be on, there is nothing to ask.
            if (TutorTimes() > 1)
                TutorGo();
            else
                t.at = At::AskMade, t.since = now;
        }

        return;
    }

    if (t.at == At::AskMade)
    {
        if (hit[0])
            t.at = At::SwitchOn, t.since = now;
        else if (hit[1])
            TutorGo();

        return;
    }

    if (t.at == At::SwitchOn)
    {
        // It is seen to come on meanwhile.
        if (TutorTimes() > 1)
        {
            TutorGo();
            return;
        }

        // Some cannot be seen from here: Smooth Motion, Lossless Scaling. They double what the game hands out, and it is that which the
        // limit counts.
        if (hit[2])
        {
            config->DlssNrCalibrateFrameGen = 2;

            if (!t.unlimited)
                config->FramerateLimit = (float) t.rates[(size_t) t.rate] * 0.5f;

            config->SaveIni();
            LOG_INFO("DLSS 5 tutorial: frame generation is on with another tool, it is said; limited to {:.0f}", config->FramerateLimit.value_or_default());
            TutorGo();
        }
        else if (hit[0])
            t.at = At::Off, t.stay = t.pending = true, t.walked = 0.0;
        else if (hit[1])
            t.at = number, t.since = now;

        return;
    }

    if (t.at == At::TooMany)
    {
        if (hit[1])
            t.at = number, t.since = now;
        else if (hit[0] && t.other > 0)
        {
            t.rate = (int) (std::find(t.rates.begin(), t.rates.end(), t.other) - t.rates.begin());
            TutorTake(t.other), TutorGo();
        }
        else if (hit[0])
            t.at = At::Off, t.stay = true;

        return;
    }

    if (hit[2])
        t.never = !t.never;

    if (!hit[0] && !hit[1] && now - t.since < 60.0)
        return;

    if (t.never)
        TutorOff(config);

    LOG_INFO("DLSS 5 tutorial: {}{}", hit[0] ? "yes" : hit[1] ? "no" : "no answer", t.never ? ", and never again" : "");

    if (!hit[0])
        t.at = At::Off, t.stay = true;
    else if (t.at == At::AskStyle)
    {
        StyleBegin(config);
        t.at = At::Style;
    }
    else
    {
        if (!config->DlssNrEnabled.value_or_default())
        {
            config->DlssNrEnabled = true;
            config->SaveIni();
        }

        t.at = At::Wait, t.since = now;
    }
}

int AfterLooking()
{
    using At = Tutor::At;
    auto& t = g_tutor;
    static int seen = 0;
    const auto costs = GetCosts();
    const bool news = costs.calibrated != seen, good = news && costs.good;
    const At was = std::exchange(t.at, At::Off);
    seen = costs.calibrated;

    if (good)
    {
        g_backUntil = ImGui::GetTime() + 14.0;
        return 1;
    }

    if (std::exchange(t.stay, false))
        return 1;

    // It was measured, and DLSS 5 does not fit at that rate: another one is asked for. The menu would not help anybody there.
    if (was == At::Lab && g_choosing.chosen.empty() && GetLab().noFit)
    {
        t.refused = std::max(Config::Instance()->DlssNrCalibrateScreenFps.value_or_default(), 1), t.refusedTimes = TutorTimes();
        LOG_INFO("DLSS 5 tutorial: measured, and it does not fit at {}", t.refused);
        TutorRates();
        TutorGo();
        return 1;
    }

    if (was == At::Style && std::exchange(t.styled, false))
    {
        t.doneUntil = ImGui::GetTime() + 12.0;
        return 1;
    }

    t.styled = false;

    if (was == At::Off)
        return g_tabWanted != nullptr ? 2 : 0;

    g_tabWanted = was == At::Style ? "DLSS 5 Style" : news || !costs.problem.empty() ? "DLSS 5" : "DLSS 5 Lab";
    return 2;
}

// Which tab of the menu is next.
bool TabCalls(const char* tab)
{
    if (!Config::Instance()->MenuTutorial.value_or_default())
        return false;

    const int step = TutorStep();
    return step < 2 && strcmp(tab, step == 0 ? "DLSS 5 Lab" : "DLSS 5 Style") == 0;
}

// Below the languages.
void TutorialBox(Config* config)
{
    bool on = config->MenuTutorial.value_or_default();

    if (ImGui::Checkbox("Tutorial", &on))
    {
        config->MenuTutorial = on;

        // From the beginning, and without a walk: one is in the game.
        if (on)
            config->MenuTutorialStep = 0, g_tutor = {}, g_tutor.walked = 100.0;

        config->SaveTutorial();
    }

    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("%s", Lang::T("Guides you through setting up DLSS 5: first how strong it is, then its colours and light.\n"
                                        "The next tab to open blinks gently. Untick it to be left alone, tick it again to start over."));
}

static void DrawTutor()
{
    using At = Tutor::At;
    const auto& t = g_tutor;
    const bool pad = g_labPad;
    auto say = [](const char* text) { return Lang::T(text); };
    auto key = [pad](const char* button, const char* arrow) { return pad ? button : arrow; };

    Panel::g.pad = pad;

    if (Panel::Begin("DlssNrTutorial", 0.5f, 0.42f, PanelText()))
    {
        Panel::g.ready = t.armed;

        if (t.at == At::Wait)
            Panel::Title(say("DLSS 5 is starting..."));
        else if (t.at == At::AskFps || t.at == At::AskLeast || t.at == At::AskLoad)
        {
            const int count = (int) t.rates.size();
            const bool least = t.at == At::AskLeast, none = t.at == At::AskFps && t.rate >= count;
            const bool load = t.at == At::AskLoad;
            Panel::Steps(load || least ? 1 : 0, 3);
            Panel::Gap(0.2f);
            Panel::Title(say(load ? "How hard may your graphics card work?" : least ? "No limit, but how many at least?" : "How smooth do you want the game?"));
            const std::string value = load ? std::to_string(t.load) + "%" : none ? std::string(say("Unlimited")) : std::to_string(t.rates[(size_t) std::min(t.rate, count - 1)]);
            Panel::Choose(value.c_str(), say(load ? "at most" : none ? "as many as the game can make: no limit, no V-Sync added" : "frames per second, as you see them"), load ? t.load > 60 : t.rate > 0,
                          load ? t.load < 99 : t.rate < (least ? count - 1 : count));
            Panel::Gap();
            Panel::Key(key("LB|RB", "<|>"), say("change"), false);
            Panel::Key(key("A", "^"), say("that is fine"), true, true);
            Panel::Key(key("B", Lang::T("Backspace")), say(load || least ? "back" : "later"), true);
        }
        else if (t.at == At::AskMade)
        {
            Panel::Steps(2, 3);
            Panel::Gap(0.2f);
            Panel::Title(say("Do you play with frame generation?"));
            Panel::Plain(say("The option of the game that makes up one frame in two. It is off right now."));
            Panel::Gap();
            Panel::Key(key("A", "^"), say("Yes"), false, true);
            Panel::Key(key("B", Lang::T("Backspace")), say("No"), true, true);
        }
        else if (t.at == At::SwitchOn)
        {
            Panel::Title(say("Switch it on in the options of the game"));
            Panel::Plain(say("Then come back and walk a little: it goes on by itself from here. If the game has none: menu of OptiScaler, tab Frame Gen."));
            // Whoever has it on already sees here that it is not.
            Panel::Words(say("Seen so far: no made-up frame. It is off, or it does not work in this game."), 1.0f, Panel::kOrange);
            Panel::Gap();
            Panel::List({ { key("A", "^"), say("all right, I switch it on"), true }, { key("Y", "v"), say("I use another tool: Smooth Motion, Lossless Scaling") },
                          { key("B", Lang::T("Backspace")), say("back") } });
        }
        else if (t.at == At::TooMany)
        {
            const int rate = t.rates[(size_t) t.rate];
            char text[256];
            snprintf(text, sizeof(text), say("%d with DLSS 5: too much for your graphics card here"), rate);
            Panel::Title(text);

            if (TutorTimes() == 1 && TutorLevel(rate, 2) > 0)
                Panel::Plain(say("With frame generation it would go."));

            snprintf(text, sizeof(text), say("%d would do."), t.other);
            Panel::Plain(t.other > 0 ? text : say("Lower the resolution of the game, or its settings, and it will fit."));
            Panel::Gap();
            snprintf(text, sizeof(text), say("take %d"), t.other);
            Panel::Key(key("A", "^"), t.other > 0 ? text : say("all right"), false, true);
            Panel::Key(key("B", Lang::T("Backspace")), say("another number"), true);
        }
        else
        {
            const bool style = t.at == At::AskStyle;
            Panel::Title(say(style ? "The game is smooth! Shall we choose the look too?" : "Shall we set up DLSS 5 for this game?"));
            Panel::Plain(say(style ? "Colours, light, contrast, skin: your game in a few versions again, and you say which is the most beautiful. It does not slow the game down. A few minutes."
                                   : "DLSS 5 makes the light, the skin and the materials of your game look more real. You are shown pictures of your own game and say which ones you like best: the settings "
                                     "are then made for you. Five to ten minutes."));

            if (!Config::Instance()->DlssNrEnabled.value_or_default())
                Panel::Plain(say("DLSS 5 is off for now: \"Yes\" switches it on."));

            Panel::Gap();
            Panel::Key(key("A", "^"), say("Yes"), false, true);
            Panel::Key(key("B", Lang::T("Backspace")), say("No, not now"), true);
            Panel::Gap(0.1f);
            Panel::Box(t.never, key("Y", "v"), say("switch the tutorial off for this game"));
        }

        if (!t.armed && t.at != At::Wait)
            Panel::Small(say("Let go of everything for a second, then answer."), Panel::kOrange);
    }

    Panel::End();
}

void LabKeys(bool menuOpen)
{
    using At = Choosing::At;
    g_menuOpen = menuOpen;
    TooMuchTick();
    HeavyLearn();

    if (menuOpen)
        g_backUntil = -1.0;

    static bool closed = false; // the menu, since they are looked at
    static bool letting = false;
    static bool before[5] {};

    const bool choosing = g_choosing.at != At::Off, styling = StylingOn();
    TutorTick(menuOpen, g_labAt < 0 && !choosing && !styling);

    if (TutorAsks())
    {
        letting = true;
        TutorAnswer();
        return;
    }

    if (g_labAt < 0 && !choosing && !styling)
    {
        closed = false;

        if (letting)
        {
            XINPUT_GAMEPAD pad {};
            g_hands.buttons = OptiInput::ReadGamepad(pad) ? pad.wButtons : 0;
            letting = LabPressed();
            LabHold(OptiInput::Hold::None);
        }

        return;
    }

    letting = true;
    const auto lab = GetLab();
    closed = closed || !menuOpen;

    DWORD foreground = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &foreground);
    const bool ours = !menuOpen && foreground == GetCurrentProcessId();
    XINPUT_GAMEPAD pad {};
    const bool there = OptiInput::ReadGamepad(pad);
    g_hands.Tick(ours, there, pad);

    // Opened again over a picture from the list: that is the end of it. So is what is being made on its own, from the menu.
    const bool own = choosing && (g_choosing.at == At::Pictures || g_choosing.at == At::LiveReady || g_choosing.at == At::Live);
    const bool without = own || g_choosing.at == At::Street || g_choosing.at == At::Walk || g_choosing.at == At::Town || styling; // the pictures are not needed

    if ((lab.on && !own && !styling) || (lab.pictures.empty() && !without) || (menuOpen && closed && !choosing && !styling) || std::exchange(g_labStop, false))
    {
        if (g_choosing.at == At::Pictures && lab.on)
            CancelMeasure();

        StyleOff();
        ChooseOff();
        g_labAt = -1;
        g_labWaits = false;
        LabHold(OptiInput::Hold::None);
        return;
    }

    // Between two questions something else may have to be set: it waits, and goes on where it was once the menu is closed.
    if (menuOpen && closed)
    {
        if (!std::exchange(g_labWaits, true))
        {
            LOG_INFO("DLSS 5 Lab: it waits while the menu is open");
            ShowLab(-1);
            LabHold(OptiInput::Hold::None);
        }

        return;
    }

    if (std::exchange(g_labWaits, false))
    {
        LOG_INFO("DLSS 5 Lab: it goes on");
        g_hands.Forget();
        std::fill(std::begin(before), std::end(before), true); // what closed the menu is no answer
    }

    const bool live = g_choosing.at == At::LiveReady || g_choosing.at == At::Live;
    const bool walks = g_choosing.at == At::Street || g_choosing.at == At::Walk || g_choosing.at == At::Town || StyleWalks();
    LabHold(g_choosing.at == At::Town && g_choosing.armed && !menuOpen ? OptiInput::Hold::Buttons : walks || menuOpen ? OptiInput::Hold::None : live ? OptiInput::Hold::Buttons : OptiInput::Hold::All);

    auto key = [&](int vk) { return ours && OptiInput::KeyDown(vk); };
    auto button = [&](int mask) { return ours && (pad.wButtons & mask) != 0; };
    constexpr int kStick = 16000;
    const bool stick = ours && !live && !walks; // while playing it is what one walks with
    const bool down[5] = { key(VK_LEFT) || button(XINPUT_GAMEPAD_DPAD_LEFT | XINPUT_GAMEPAD_LEFT_SHOULDER) || (stick && pad.sThumbLX < -kStick),
                           key(VK_RIGHT) || button(XINPUT_GAMEPAD_DPAD_RIGHT | XINPUT_GAMEPAD_RIGHT_SHOULDER) || (stick && pad.sThumbLX > kStick),
                           key(VK_UP) || button(XINPUT_GAMEPAD_A | XINPUT_GAMEPAD_DPAD_UP),
                           key(VK_DOWN) || button((choosing || styling ? XINPUT_GAMEPAD_Y : XINPUT_GAMEPAD_X) | XINPUT_GAMEPAD_DPAD_DOWN), key(VK_BACK) || button(XINPUT_GAMEPAD_B) };
    bool hit[5] {};

    for (int i = 0; i < 5; ++i)
        hit[i] = down[i] && !before[i], before[i] = down[i];

    // Anything but that press gives the game its buttons back.
    if (g_choosing.at == At::Town && !down[2])
        g_choosing.armed = g_hands.Still() > 1.5;

    if (!live && !walks)
        LabZoom(ours, pad);

    if (styling)
    {
        StyleTick(lab, hit);
        return;
    }

    if (choosing)
    {
        ChooseTick(lab, hit);
        return;
    }

    const int last = (int) lab.pictures.size() - 1, whole = LabAgainst(lab);
    g_labAt = std::min(g_labAt, last);

    if (hit[4])
    {
        g_labAt = -1;
        ShowLab(-1);
        return;
    }

    static bool took = true; // held since before
    const bool take = key(VK_SPACE) || button(XINPUT_GAMEPAD_Y);

    // This one, then: back to the list, and to what is left to do with it.
    if (take && !took && g_choosing.own.ms > 0.0)
    {
        auto& c = g_choosing;
        const auto& step = lab.pictures[(size_t) g_labAt];
        DlssNrChoose::Combo o { (int) step.passes, (int) step.first, (int) step.size };
        o.ms = lab.cost.Of(o);
        LOG_INFO("DLSS 5 Lab: taken while looking: passes {}, last {}%, first {}%, {:.1f} ms", o.passes, o.size, o.first, o.ms);
        ChooseTake(o);
        c.invite = 4;
        took = true;
        g_labAt = -1;
        ShowLab(-1);
        return;
    }

    took = take;

    if (hit[0] || hit[1])
    {
        const auto here = std::find(g_labList.begin(), g_labList.end(), g_labAt);

        if (here == g_labList.end())
            g_labAt = std::clamp(g_labAt + (hit[1] ? 1 : -1), 0, last);
        else if (hit[1] ? here + 1 != g_labList.end() : here != g_labList.begin())
            g_labAt = std::min(hit[1] ? *(here + 1) : *(here - 1), last);
    }

    if (hit[3]) g_labFlip = !g_labFlip, g_labFlipAt = ImGui::GetTime();

    const bool other = whole >= 0 && (down[2] || (g_labFlip && std::fmod(ImGui::GetTime() - g_labFlipAt, 2.0) < 1.0));
    ShowLab(other ? whole : g_labAt);
}

static void DrawLabLabel()
{
    const auto lab = GetLab();
    const bool own = LabOwn(lab) >= 0;

    if (lab.shown < 0 || lab.shown >= (int) lab.pictures.size())
        return;

    const bool whole = LabWhole(lab) >= 0, pad = g_labPad;
    Panel::g.pad = pad;

    if (Panel::Begin("DlssNrLabLabel", 0.98f, 0.92f, PanelText(), true, 0.8f))
    {
        auto say = [](const char* text) { return Lang::T(text); };
        const float gap = Panel::g.unit * 0.9f;
        char text[256];

        // Its place in the list. While the choice is held against it, that one's.
        const auto here = std::find(g_labList.begin(), g_labList.end(), lab.shown);
        snprintf(text, sizeof(text), "%d / %d", here != g_labList.end() ? (int) (here - g_labList.begin()) + 1 : lab.shown + 1,
                 here != g_labList.end() ? (int) g_labList.size() : (int) lab.pictures.size());
        Panel::Words(text, 1.1f, Panel::kFaint);
        ImGui::SameLine(0.0f, gap);
        snprintf(text, sizeof(text), "DLSS 5: %s", LabName(lab.pictures[(size_t) lab.shown]).c_str());
        Panel::Words(text, 1.1f, Panel::kWhite, true);

        if (g_labFlip)
        {
            ImGui::SameLine(0.0f, gap);
            Panel::Words(say("back and forth"), 1.1f, Panel::kGreen);
        }

        // From "Help me choose": what it brings against the one that was chosen.
        if (const auto& mine = g_choosing.own; mine.ms > 0.0 && ChooseFrame(lab, mine) > 0.0)
        {
            const auto& step = lab.pictures[(size_t) lab.shown];
            DlssNrChoose::Combo now { (int) step.passes, (int) step.first, (int) step.size };
            now.ms = lab.cost.Of(now);

            if (now == mine)
            {
                Panel::Words(say("Your choice"), 1.0f, Panel::kGreen, true);
                ImGui::SameLine(0.0f, gap);
                FrameOfText(lab, ChooseFrame(lab, mine));
            }
            else
            {
                GainText(ChooseGain(lab, now, mine), "%+.0f%% performance against your choice", "As fast as your choice");
                ImGui::SameLine(0.0f, gap);
                FramesText(lab, ChooseFrame(lab, now), ChooseFrame(lab, mine));
            }

            ImGui::PushFontSize(Panel::g.unit * 0.8f);
            WholeText(lab);
            ImGui::PopFontSize();
        }

        // One between two others was made later, and is of another moment.
        if (g_choosing.own.ms > 0.0 && !own)
            Panel::Small(say("Your choice was added later: there is no picture of it among these."));

        std::vector<Panel::Press> keys = { { pad ? "LB|RB" : "<|>", say(own || !whole ? "another picture" : "another size") } };

        if (g_choosing.own.ms > 0.0 && lab.shown != LabOwn(lab))
            keys.push_back({ pad ? "Y" : say("Space"), say("I take this one"), true });

        if (own || whole)
        {
            keys.push_back({ pad ? "A" : "^", say(own ? "held: your choice" : "held: 100%") });
            keys.push_back({ pad ? "X" : "v", say("back and forth") });
        }

        keys.push_back({ pad ? "RT" : say("Enter"), say("closer") });
        keys.push_back({ MoveKeys(pad), say("move it") });
        keys.push_back({ pad ? "B" : Lang::T("Backspace"), say("back to the menu") });
        Panel::Row(keys, 0.85f);
    }

    Panel::End();
}

// Before the first two pictures and after the last. In between only which button does what: a name would be chosen, and not a picture.
static void DrawChoosing()
{
    using At = Choosing::At;
    const auto& c = g_choosing;

    if (c.at == At::Off)
        return;

    const bool pad = g_labPad;

    // In the middle where it is read before anything is done; out of the way where the game or a picture is to be seen.
    const bool above = c.at == At::Street || c.at == At::Walk || c.at == At::Town || c.at == At::Pictures;
    const bool below = c.at == At::Round || c.at == At::Live || c.at == At::Result || c.at == At::Price;
    const bool light = c.at == At::Round || c.at == At::Live;
    Panel::g.pad = pad;

    if (Panel::Begin("DlssNrChoosing", above ? 0.07f : below ? 0.975f : 0.5f, below ? 0.9f : 0.5f, PanelText(), light, light ? 0.72f : 0.93f))
    {
        auto say = [](const char* text) { return Lang::T(text); };
        auto key = [pad](const char* button, const char* arrow) { return std::string(pad ? button : arrow); };
        char text[256];

        if (c.at == At::Round)
        {
            WhichText(c.duels.Round() + 1, c.second);
            RoundKeys(pad, "stop");
        }
        else if (c.at == At::Street)
        {
            Panel::Title(say("First, walk about in a busy place"));
            Panel::Plain(say("A street, a crowd, a forest: the more there is on the screen, the harder your graphics card works. DLSS 5 will be set to stay smooth there."));
            Panel::Small(say("Set in an empty place, the game would stutter everywhere else."), Panel::kOrange);
            Panel::Gap(0.15f);
            Panel::Bar((float) (g_hands.moved / kChooseStreet), 26.0f);

            if (const auto costs = GetCosts(); costs.valid && costs.heavy > 0.0)
            {
                snprintf(text, sizeof(text), say("Heaviest so far: %.0f ms a frame for the game alone"), costs.heavy);
                Panel::Small(text, Panel::kSoft);
            }

            Panel::Small(say("Opening the menu only makes it wait."));
        }
        else if (c.at == At::Walk)
        {
            Panel::Title(say(c.chosen.empty()       ? "Stay where there is much on the screen, and stand still."
                             : c.chosen.size() == 1 ? "Now a landscape: go where you can see far, and stand still."
                                                    : "Go somewhere dark, and stand still."));
            BeginsText(ChooseLeft());
        }
        else if (c.at == At::Town)
        {
            Panel::Title(say("Last step: keep the game smooth"));
            Panel::Plain(say("Go to a heavy place, a town or a crowd: what is smooth there is smooth everywhere."));

            if (c.armed)
            {
                Panel::Gap(0.2f);
                Panel::Key(key("A", "^"), say("start the test (2 to 3 minutes, without moving)"), false, true, 1.15f);
                Panel::Small(say("Not there yet? Just walk on."), Panel::kSoft);
            }
            else
            {
                Panel::Plain(say("Once you are there, let go of the controls."));
                Panel::Small(say("Opening the menu only makes it wait."));
            }
        }
        else if (c.at == At::Pictures)
        {
            const auto costs = GetCosts();
            PreparedText(costs.steps > 0 ? std::clamp((float) (costs.step - 1) / (float) costs.steps, 0.0f, 1.0f) : 0.0f, pad);
        }
        else if (c.at == At::Ready)
        {
            Panel::Title(say("You will see the same picture in two versions. Which one do you like better?"));
            Panel::Gap();
            Panel::List({ { key("LB|RB", "<|>"), say("from one to the other") }, { key("A", "^"), say("the one on the screen") },
                          { key("RT", say("Enter")), say("closer") }, { MoveKeys(pad), say("move it") }, { key("B", Lang::T("Backspace")), say("stop") } });
            Panel::Rule();
            Panel::Key(key("A", "^"), say("begin"), false, true, 1.15f);
        }
        else if (c.at == At::LiveReady)
        {
            if (c.even)
            {
                Panel::Title(say("One last question, this time while playing: which of the two versions do you like better?"));
                Panel::Plain(say("Walk, stop, look around. The game is just as fast with both: only your eyes decide."));
            }
            else
            {
                Panel::Title(say("Now in motion: play normally, walk, and turn the view. You go between a finer version and a lighter one."));
                Panel::Plain(say("Keep the lighter one if nothing bothers you in it, no trails and no flicker for example."));
            }

            Panel::Gap();

            Panel::List({ { key("LB|RB", "<|>"), say("from one to the other") }, { key("A", "^"), say("the one on the screen") }, { key("B", Lang::T("Backspace")), say("stop") } });

            Panel::Gap(0.1f);
            Panel::Plain(say(c.even ? "The game stutters for a moment at every change: DLSS 5 is loaded anew. That does not count."
                                    : "The lighter one makes the game smoother, and keeps some reserve for heavy scenes."));
            Panel::Small(say(pad ? "The sticks and triggers stay with the game, its buttons do not." : "The mouse and all other keys stay with the game."));
            Panel::Rule();

            if (GetLab().liveReady)
                Panel::Key(key("A", "^"), say("begin"), false, true, 1.15f);
            else
                Panel::Plain(say("One moment..."));
        }
        else if (c.at == At::Live)
        {
            const bool enough = c.looked[0] >= kChooseLook && c.looked[1] >= kChooseLook;
            TwoText(c.second);

            if (g_note != nullptr && ImGui::GetTime() < g_noteUntil)
                Panel::Words(Lang::T(g_note), 1.0f, Panel::kOrange, true);
            else if (!GetLab().liveReady)
                Panel::Plain(say("One moment..."));
            else if (!enough && c.looked[c.second] < kChooseLook)
            {
                snprintf(text, sizeof(text), say("Move, and look... %.0f"), std::ceil(kChooseLook - c.looked[c.second]));
                Panel::Plain(text);
            }
            else if (!enough)
                Panel::Key(key("LB|RB", "<|>"), say("now the other one"), false, true);
            else
                Panel::Row({ { key("LB|RB", "<|>"), say("the other one") }, { key("A", "^"), say("this one"), true }, { key("B", Lang::T("Backspace")), say("stop") } });

            // What the game makes of it meanwhile: which of the two is less fluid is not to be guessed.
            if (const auto now = GetAutoStatus(); GetLab().liveReady && now.frames.valid && now.frames.fps > 1.0)
            {
                const double wanted = DrawnWanted(Config::Instance());
                const bool behind = now.frames.fps < wanted * 0.93;
                snprintf(text, sizeof(text), say(behind ? "The game draws %.0f frames a second here, %.0f are wanted: not fluid." : "The game draws %.0f frames a second, of %.0f wanted."), now.frames.fps, wanted);
                Panel::Small(text, behind ? Panel::kOrange : Panel::kFaint);
                static double said = -10.0;

                if (const double at = ImGui::GetTime(); at - said > 4.0 || at < said)
                {
                    said = at;
                    LOG_INFO("DLSS 5 Lab: live, the {} one: {:.1f} fps of {:.0f}, uneven {}, GPU {:.0f}%, {:.1f} ms of DLSS 5, video memory {:.1f} of {:.1f} GB", c.second ? "second" : "first",
                             now.frames.fps, wanted, now.frames.uneven, now.load, GetCosts().mean, now.memory.usedGb, now.memory.totalGb);
                }
            }
        }
        else if (c.at == At::Price)
        {
            const auto lab = GetLab();
            const double gain = ChooseGain(lab, c.cheap, c.best);
            snprintf(text, sizeof(text), say(c.second ? "This one makes the game faster: %+.0f%%. Do you like it as well?" : "This is the one you chose. The other one makes the game faster: %+.0f%%."), gain);
            Panel::Words(text, 1.2f, c.second ? Panel::kGreen : Panel::kWhite, true);

            if (c.second)
                FramesText(lab, ChooseFrame(lab, c.cheap), ChooseFrame(lab, c.best));
            else
                FrameOfText(lab, ChooseFrame(lab, c.best));

            ImGui::PushFontSize(Panel::g.unit * 0.8f);
            WholeText(lab);
            ImGui::PopFontSize();

            if (c.offers > 1)
                Panel::Plain(say("A new version, closer to your choice."));

            Panel::Row({ { key("LB|RB", "<|>"), say("from one to the other") }, { key("A", "^"), say("keep the one on the screen"), true }, { key("B", Lang::T("Backspace")), say("keep mine, go on") },
                         { key("RT", say("Enter")), say("closer") }, { MoveKeys(pad), say("move it") } });
        }
        else
        {
            snprintf(text, sizeof(text), say("Your choice: %s"), LabName(ChooseStep(c.best)).c_str());
            Panel::Words(text, 1.25f, Panel::kGreen, true);

            if (c.speedOf == c.best && c.speedOf.ms > 0.0)
            {
                snprintf(text, sizeof(text), say("Speed: x%d at most"), Config::Instance()->DlssNrMaxPace.value_or_default());
                Panel::Words(text, 1.0f, Panel::kGreen);
            }

            Panel::Gap(0.1f);
            std::vector<Panel::Press> keys = { { key("A", "^"), say("last step: keep the game smooth"), true } };

            if (c.two && c.chosen.size() < 3)
                keys.push_back({ key("Y", "v"), say("compare again in another place first") });

            keys.push_back({ key("B", Lang::T("Backspace")), say("back to the menu") });
            Panel::Row(keys);
        }
    }

    Panel::End();
}

// What Speed Calibrate aims for.
static void MaxPaceCombo(Config* config)
{
    static constexpr int kPace[] = { 2, 3, 4, 6, 8 };
    static const char* const kName[] = { "x2", "x3", "x4", "x6", "x8" };
    int at = (int) std::size(kPace) - 1;

    for (int i = (int) std::size(kPace); i-- > 0;)
        if (config->DlssNrMaxPace.value_or_default() <= kPace[i])
            at = i;

    if (ImGui::Combo("Highest Speed of DLSS 5", &at, kName, IM_ARRAYSIZE(kName)))
        config->DlssNrMaxPace = kPace[at];

    HelpMarker("x4 means that DLSS 5 works on one frame in four, and its work is carried over to the three others. The higher, the lighter for your graphics\n"
               "card, but the more small faults are seen where things move.\n"
               "Neither Calibrate nor \"Adjust Speed by itself\" goes above this, unless the game is not smooth with all the rest done. Then it comes back.\n"
               "x4 is a good middle: it keeps some reserve. x8 keeps none.");
}

static void ChooseMenu(Config* config, const CostStatus& costs, const LabStatus& lab)
{
    auto& c = g_choosing;

    // All those of the first place, and not only the two that met again.
    if (c.at == Choosing::At::Off)
        LabAt(0);

    ImGui::SeparatorText("Help me choose");

    if (c.chosen.empty())
    {
        ImGui::TextWrapped("%s", Lang::T("The menu closes, and a picture of your game is shown on the whole screen, in two versions. You go from one to the other and say which one is more beautiful. After a few questions, the DLSS 5 settings you like best are known. Your graphics card can run every version you are shown."));
        ImGui::Checkbox("Then compare in motion too, while playing", &g_chooseSpeed);
        HelpMarker("DLSS 5 can work on every frame of the game, or only on one in two, three, four... That is its Speed. The higher it is, the lighter for your\n"
                   "graphics card, but the more small faults can be seen where things move.\n"
                   "Ticked: after the pictures you walk around in your game, a button goes from one Speed to another, and you say whether you mind.");

        if (!g_chooseSpeed)
            MaxPaceCombo(config);

        WhyGrey(WhyIdle(costs));
        ImGui::BeginDisabled(costs.measuring || !costs.valid);

        if (ImGui::Button("Help me choose##go"))
        {
            // What it is to be smooth at comes first: it is what decides what can be shown.
            if (config->DlssNrCalibrateScreenFps.value_or_default() <= 0 && costs.game >= 0.0)
                TutorFps();
            else
                ChooseBegin();
        }

        ImGui::EndDisabled();
        HelpMarker("The faces are for later: they are calibrated in the tab DLSS 5 Style.\n"
                   "Then everything is explained on the screen, and you answer with the gamepad or the arrow keys. The menu comes back at the end.\n"
                   "How many frames per second you want is set in the tab DLSS 5.");
        return;
    }

    if (const int same = (int) std::count(c.chosen.begin(), c.chosen.end(), c.best); c.chosen.size() > 1)
        ImGui::Text(Lang::T("You chose this version in %d of the %d places."), same, (int) c.chosen.size());

    // What is next to it, on both sides: two lighter ones, two heavier ones, and the one chosen by eye in green between them.
    c.own = c.best;

    if (c.from.ms <= 0.0)
        c.from = c.best;

    std::vector<DlssNrChoose::Combo> list = c.all;

    for (const auto& o : { c.from, c.best })
        if (std::find(list.begin(), list.end(), o) == list.end())
            list.push_back(o);

    // Of the lighter ones the two that look most like it, and of the heavier ones: what they cost alone says nothing of that.
    auto unlike = [&](const DlssNrChoose::Combo& o, const DlssNrChoose::Combo& than) { return LabUnlike(ChoosePicture(lab, than), ChoosePicture(lab, o)); };
    // By what is left of it for the game: three small passes cost less than two whole ones, and more is to be carried from frame to frame.
    const bool known = ChooseFrame(lab, c.from) > 0.0;
    auto frame = [&](const DlssNrChoose::Combo& o) { return known ? ChooseFrame(lab, o) : o.ms; };
    auto nearest = [&](bool lighter)
    {
        std::vector<std::pair<double, DlssNrChoose::Combo>> of;

        for (const auto& o : list)
            if (!(o == c.from) && (lighter ? frame(o) < frame(c.from) : frame(o) >= frame(c.from)))
            {
                const double far_ = unlike(o, c.from);
                // One that saves nothing is not worth another look; where it is not known the cost is all there is.
                of.push_back({ (far_ < 0.0 ? 50.0 : far_) + (std::fabs(ChooseGain(lab, o, c.from)) < 2.5 ? 30.0 : 0.0) + std::fabs(frame(o) - frame(c.from)) * 0.5, o });
            }

        std::stable_sort(of.begin(), of.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        of.resize(std::min<size_t>(of.size(), 2));
        return of;
    };
    std::vector<DlssNrChoose::Combo> rows { c.from };

    for (bool lighter : { true, false })
        for (const auto& o : nearest(lighter))
            rows.push_back(o.second);

    if (std::find(rows.begin(), rows.end(), c.best) == rows.end())
        rows.push_back(c.best);

    const bool heaviest = std::none_of(list.begin(), list.end(), [&](const auto& o) { return frame(o) > frame(c.from); });
    list = rows;
    std::stable_sort(list.begin(), list.end(), [&](const auto& a, const auto& b) { return frame(a) < frame(b); });
    const int own = (int) (std::find(list.begin(), list.end(), c.own) - list.begin());
    const ImVec4 green(0.45f, 0.95f, 0.5f, 1.0f);

    // From one to the next in the order they are listed in, the lightest first.
    auto look = [&](const std::vector<DlssNrChoose::Combo>& of, int first)
    {
        g_labList.clear();

        for (const auto& o : of)
            if (const int picture = ChoosePicture(lab, o); picture >= 0)
                g_labList.push_back(picture);

        g_labFlip = false, g_labAt = first, ShowLab(first);
    };
    std::optional<DlssNrChoose::Combo> taken;

    // What there is to do now, before all else.
    const Config& set = *Config::Instance();
    const bool on = !costs.chosen.empty() && (int) set.DlssNrCalibrateScale.value_or_default() == c.best.size && (int) set.DlssNrCalibratePasses.value_or_default() == c.best.passes &&
                    (c.best.passes < 2 || (int) set.DlssNrCalibrateFirst.value_or_default() == c.best.first);

    // Not for the one it was done with: there would be nothing new. In a heavier place, the DLSS 5 tab has it.
    if (on)
        c.invite = 0;
    else
    {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.45f, 0.95f, 0.5f, 0.10f));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.45f, 0.95f, 0.5f, 0.65f));

        if (ImGui::BeginChild("##laststep", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_NavFlattened))
        {
            ImGui::PushFontSize(ImGui::GetFontSize() * 1.25f);
            ImGui::PushStyleColor(ImGuiCol_Text, green);
            ImGui::TextWrapped(Lang::T("Your choice: %s"), LabName(ChooseStep(c.best)).c_str());
            ImGui::PopStyleColor();
            WhyGrey(WhyIdle(costs));
            ImGui::BeginDisabled(costs.measuring || !costs.valid);

            if (ImGui::Button("Last step: make the game smooth with my choice"))
            {
                g_labAt = -1;
                ShowLab(-1);
                ChooseWalk(Choosing::At::Town);
            }

            if (!costs.measuring && costs.valid)
                CallsFor(Next::LastStep);

            // Not once: the menu that has just come back puts it where it was before.
            if (c.invite > 0 && !costs.measuring && costs.valid)
            {
                ImGui::SetScrollHereY(0.3f);
                --c.invite;
                ImGui::SetNavID(ImGui::GetItemID(), ImGuiNavLayer_Main, ImGui::GetCurrentContext()->CurrentFocusScopeId, ImGui::WindowRectAbsToRel(ImGui::GetCurrentWindow(), ImGui::GetCurrentContext()->LastItemData.Rect));
                ImGui::SetNavCursorVisible(true);
            }

            ImGui::EndDisabled();
            ImGui::PopFontSize();
            ImGui::TextWrapped("%s", Lang::T("Your graphics card is tested for two to three minutes with this version, and what keeps the game smooth is set for you. This is what is called \"calibrating\". Then you are back in the game."));
        }

        ImGui::EndChild();
        ImGui::PopStyleColor(2);
    }

    ImGui::Spacing();
    ImGui::TextWrapped("%s", Lang::T("Your choice is in green. Above it, versions that make the game faster; below it, heavier ones."));
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ImGui::TextWrapped("%s", Lang::T("\"Same look\" means that colours and light are nearly those of your choice. It is measured, but trust your eyes: press \"See it\"."));
    ImGui::PopStyleColor();
    ImGui::PushFontSize(ImGui::GetFontSize() * 1.15f);

    // The buttons first: whatever is written beside them is broken into lines where it is too long, in any language.
    if (ImGui::BeginTable("##beside", 3, ImGuiTableFlags_BordersOuter | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingFixedFit))
    {
        ImGui::TableSetupColumn("##what", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("##see", ImGuiTableColumnFlags_WidthFixed);
        ImGui::TableSetupColumn("##take", ImGuiTableColumnFlags_WidthFixed);

        for (int i = 0; i < (int) list.size(); ++i)
        {
            const auto o = list[(size_t) i];
            const bool mine = i == own;
            ImGui::PushID(i);
            ImGui::TableNextRow();

            if (mine)
                ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0, ImGui::GetColorU32(ImVec4(0.45f, 0.95f, 0.5f, 0.16f)));

            if (mine)
                ImGui::PushStyleColor(ImGuiCol_Text, green);

            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::PushTextWrapPos(0.0f);

            if (mine)
                ImGui::TextUnformatted(Lang::T("Your choice"));
            else
                GainText(ChooseGain(lab, o, c.own), "%+.0f%% performance", "As fast");

            if (known)
            {
                ImGui::SameLine(0.0f, 14.0f);
                FrameOfText(lab, frame(o));
            }

            ImGui::PushFontSize(ImGui::GetFontSize() / 1.15f);
            ImGui::TextUnformatted(LabName(ChooseStep(o)).c_str());

            if (mine)
                ImGui::PopStyleColor();

            if (const double far_ = mine ? -1.0 : unlike(o, c.own); far_ >= 0.0)
            {
                // On the same line where there is room for it.
                if (ImGui::GetItemRectMax().x + ImGui::CalcTextSize(Lang::T("another look")).x + 24.0f < ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x)
                    ImGui::SameLine(0.0f, 16.0f);

                if (far_ <= DlssNrLab::kSameLook)
                    ImGui::TextColored(green, "%s", Lang::T("same look"));
                else if (far_ <= DlssNrLab::kCloseLook)
                    ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.35f, 1.0f), "%s", Lang::T("close look"));
                else
                    ImGui::TextDisabled("%s", Lang::T("another look"));
            }

            ImGui::PopFontSize();
            ImGui::PopTextWrapPos();
            ImGui::TableNextColumn();

            // From there the others are a press away.
            if (const int picture = ChoosePicture(lab, o); picture >= 0 && ImGui::Button("See it"))
                look(list, picture);

            ImGui::TableNextColumn();

            // After the table: what is drawn here is still about the one there was.
            if (!mine && ImGui::Button("Take it"))
                taken = o;

            ImGui::PopID();
        }

        ImGui::EndTable();
    }

    ImGui::PopFontSize();

    if (taken)
        ChooseTake(*taken), c.invite = 4;

    if (known)
    {
        ImGui::PushTextWrapPos(0.0f);
        WholeText(lab);
        ImGui::PopTextWrapPos();
    }

    if (heaviest)
        ImGui::TextWrapped("%s", Lang::T("Your graphics card cannot run a heavier version smoothly."));

    ImGui::Spacing();

    // All that there is a picture of, in the same order.
    if ((int) c.all.size() > (int) list.size())
    {
        char every[96];
        snprintf(every, sizeof(every), Lang::T("See all %d versions"), (int) c.all.size());

        if (ImGui::Button((std::string(every) + "##every").c_str()))
        {
            auto all = c.all;

            if (std::find(all.begin(), all.end(), c.best) == all.end())
                all.push_back(c.best);

            std::stable_sort(all.begin(), all.end(), [&](const auto& a, const auto& b) { return frame(a) < frame(b); });

            // At the choice, or at the lightest where that one has none.
            int picture = ChoosePicture(lab, c.best);

            for (const auto& o : all)
                if (picture < 0)
                    picture = ChoosePicture(lab, o);

            if (picture >= 0)
                look(all, picture);
        }

        ImGui::Spacing();
    }

    if (on)
    {
        ImGui::PushStyleColor(ImGuiCol_Text, green);
        ImGui::TextWrapped("%s", Lang::T("Your choice is on, and smooth: close the menu and play."));
        ImGui::PopStyleColor();
        ImGui::TextWrapped(Lang::T("In use: %s"), costs.chosen.c_str());

        if (!costs.verdict.empty())
            ImGui::TextWrapped("%s", costs.verdict.c_str());

    }

    ImGui::SeparatorText("Only if you want to");

    ImGui::BeginDisabled(costs.measuring || !costs.valid);

    if (c.two && c.chosen.size() < 3)
    {
        WhyGrey(WhyIdle(costs));

        if (ImGui::Button("Compare again in another place"))
            ChooseWalk(Choosing::At::Walk);

        ImGui::TextWrapped("%s", Lang::T(c.chosen.size() == 1 ? "The two versions you liked best, once more, this time in front of a landscape. Half a minute, to be sure." : "The two versions you liked best, once more, this time somewhere dark. Half a minute, to be sure."));
    }

    ImGui::EndDisabled();

    if (ImGui::Button("Start over##choose"))
        c = {};
}

// "Is the game laggy?", above every tab: what is next to DLSS 5 as it is, lighter and heavier, and nothing else changed.
struct Lightened
{
    decltype(Config::DlssNrPasses) passes;
    decltype(Config::DlssNrWorkingScale) scale;
    decltype(Config::DlssNrFirstPassSmall) small_;
    decltype(Config::DlssNrFirstPassHalf) half;
    decltype(Config::DlssNrFirstPassRatio) ratio;
};

static DlssNrChoose::Combo ComboNow(Config* config, bool own)
{
    DlssNrChoose::Combo now;
    now.passes = std::clamp((int) config->DlssNrPasses.value_or_default(), 1, 3);
    now.size = std::max((int) lroundf(config->DlssNrWorkingScale.value_or_default() * 100.0f), 25);
    const float ratio = config->DlssNrFirstPassRatio.value_or_default();
    const float first = !own || !config->DlssNrFirstPassSmall.value_or_default() ? 1.0f : ratio > 0.0f ? ratio : config->DlssNrFirstPassHalf.value_or_default() ? 0.5f : 2.0f / 3.0f;
    now.first = now.passes < 2 ? now.size : (int) lroundf(now.size * first);
    return now;
}

// Over every tab: what was begun is not lost by opening the menu.
void WaitsBox()
{
    if (!g_labWaits)
        return;

    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.45f, 0.95f, 0.5f, 0.10f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.45f, 0.95f, 0.5f, 0.65f));

    if (ImGui::BeginChild("##labwaits", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_NavFlattened))
    {
        ImGui::TextWrapped("%s", Lang::T(StylingOn() ? "The calibration of the style waits. Close the menu: it goes on where you were." : "\"Help me choose\" waits. Close the menu: it goes on where you were."));

        if (ImGui::Button("Give it up##lab"))
            g_labStop = true;
    }

    ImGui::EndChild();
    ImGui::PopStyleColor(2);
}

void RenderLighten(Config* config, float menuResScale)
{
    // Of where it was begun: a step to the right and one to the left is what there was before.
    static std::vector<DlssNrChoose::Combo> ladder;
    static size_t start = 0;
    static std::optional<Lightened> kept;
    static std::vector<double> fps; // of the game at each, 0: not known
    static double stepSince = 0.0, seenAt = 0.0, sum = 0.0;
    static int stepNow = -1, counted = 0;
    const auto& costs = Costs();

    if (!config->DlssNrEnabled.value_or_default() || !costs.valid || costs.measuring || LabLooking())
        return;

    // Of this graphics card where it was measured. Else what it is on others: only how the sizes compare matters.
    const auto lab = GetLab();
    DlssNrChoose::Cost cost = lab.cost;

    if (cost.pixels <= 0.0)
        cost.still = 2.2, cost.pixels = 13.9;

    const int passes = std::clamp((int) config->DlssNrPasses.value_or_default(), 1, 3);
    const float pace = !config->DlssNrCacheEnabled.value_or_default() ? 1.0f : std::max(config->DlssNrPace.value_or_default(), (float) config->DlssNrCacheInterval.value_or_default());
    const bool own = config->DlssNrSpreadPasses.value_or_default() && config->DlssNrSharePasses.value_or_default() == 0 && pace >= (float) passes;
    const auto now = ComboNow(config, own);
    auto here = std::find(ladder.begin(), ladder.end(), now);

    // Something else was set meanwhile, here or by Calibrate: from there.
    if (here == ladder.end())
    {
        ladder = DlssNrChoose::Ladder(now, cost, own, start);
        kept.emplace(Lightened { config->DlssNrPasses, config->DlssNrWorkingScale, config->DlssNrFirstPassSmall, config->DlssNrFirstPassHalf, config->DlssNrFirstPassRatio });
        here = ladder.begin() + (ptrdiff_t) start;
        fps.assign(ladder.size(), 0.0);
        sum = 0.0, counted = 0;
    }

    const int at = (int) (here - ladder.begin()), last = (int) ladder.size() - 1;

    // What the game draws at each step, for whether it helps at all: three seconds after it was set, for three seconds.
    {
        const double clock = ImGui::GetTime(), drawn = GetLiveStats().renderedFps;

        if (at != stepNow || clock - seenAt > 1.0)
            stepNow = at, stepSince = clock, sum = 0.0, counted = 0;

        seenAt = clock;

        if (const double on = clock - stepSince; on > 3.0 && drawn > 0.0)
        {
            sum += drawn, ++counted;

            if (on > 6.0)
                fps[(size_t) at] = sum / counted, stepSince = clock - 3.0, sum = 0.0, counted = 0;
        }
        else if (at == (int) start && fps[(size_t) at] <= 0.0 && drawn > 0.0)
            fps[(size_t) at] = drawn;
    }

    int go = -1;
    const ImVec4 orange(1.0f, 0.75f, 0.3f, 1.0f), green(0.45f, 0.95f, 0.5f, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(1.0f, 0.6f, 0.1f, 0.10f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1.0f, 0.7f, 0.2f, 0.65f));

    if (ImGui::BeginChild("##lighten", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_NavFlattened))
    {
        ImGui::PushFontSize(ImGui::GetFontSize() * 1.25f);
        ImGui::TextColored(orange, "%s", Lang::T("Is the game laggy, or stuttering?"));
        ImGui::PopFontSize();
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Choose a button further to the right: DLSS 5 gets lighter.");

        const float high = ImGui::GetTextLineHeight() * 2.0f + ImGui::GetStyle().FramePadding.y * 2.0f, arrow = 46.0f * menuResScale;
        ImGui::BeginDisabled(at == 0);

        if (ImGui::Button("<##back", ImVec2(arrow, high)))
            go = at - 1;

        ImGui::EndDisabled();

        if (at > 0 && ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", Lang::T("Back: finer, and heavier"));

        // Five of them, this one in the middle where there are as many on both sides.
        const int from = std::clamp(at - 2, 0, std::max(last - 4, 0)), to = std::min(from + 4, last);
        const float wide = std::max((ImGui::GetContentRegionAvail().x - arrow * 2.0f - ImGui::GetStyle().ItemSpacing.x * (float) (to - from + 3)) / (float) (to - from + 1), 80.0f * menuResScale);

        for (int i = from; i <= to; ++i)
        {
            const auto& o = ladder[(size_t) i];
            const bool on = i == at, first = i == (int) start;
            char name[64], text[128];
            snprintf(name, sizeof(name), Lang::T(o.passes < 2 ? "%d pass" : "%d passes"), o.passes);

            if (first)
                snprintf(text, sizeof(text), "%s, %d%%\n%s", name, o.size, Lang::T("start"));
            else
                snprintf(text, sizeof(text), "%s, %d%%\n%+.0f%%", name, o.size, 100.0 * (o.ms / std::max(ladder[start].ms, 0.1) - 1.0));

            ImGui::SameLine();
            ImGui::PushID(i);

            if (on)
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.75f, 0.45f, 0.05f, 1.0f)), ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.85f, 0.52f, 0.08f, 1.0f));

            if (first && !on)
                ImGui::PushStyleColor(ImGuiCol_Text, green);

            if (ImGui::Button(text, ImVec2(wide, high)) && !on)
                go = i;

            if (first && !on)
                ImGui::PopStyleColor();

            if (on)
                ImGui::PopStyleColor(2);

            if (ImGui::IsItemHovered())
            {
                std::string all = LabName(ChooseStep(o));

                if (o.passes != ladder[start].passes)
                    all += std::string("\n") + Lang::T("Another number of passes: the look changes too.");

                ImGui::SetTooltip("%s", all.c_str());
            }

            ImGui::PopID();
        }

        ImGui::SameLine();
        ImGui::BeginDisabled(at == last);

        if (ImGui::Button(">##forward", ImVec2(arrow, high)))
            go = at + 1;

        ImGui::EndDisabled();

        if (at < last && ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", Lang::T("Forward: lighter"));

        // No word on what does not go faster: held at its frame limit, a game never does.
        const auto status = GetAutoStatus();

        const double before = fps[start], since = fps[(size_t) at];

        if (at > (int) start && before > 0.0 && since > 0.0)
        {
            ImGui::Text(Lang::T("The game drew %.0f images a second at the start, and %.0f here."), before, since);
        }
        else if (at > (int) start && before > 0.0)
            ImGui::TextDisabled("%s", Lang::T("Counting for a few seconds whether it helps..."));
        else if (at > (int) start && status.load >= 0.0 && status.load < 75.0 && !status.memory.Short())
            ImGui::TextDisabled(Lang::T("Your graphics card is at %.0f%% only: something else than DLSS 5 may be slowing the game down."), status.load);
        else if (at == last)
            ImGui::TextDisabled("%s", Lang::T("DLSS 5 is as light as it gets. Lower the settings of the game itself."));
    }

    ImGui::EndChild();
    ImGui::PopStyleColor(2);

    if (go < 0)
        return;

    if (go == (int) start && kept.has_value())
    {
        config->DlssNrPasses = kept->passes, config->DlssNrWorkingScale = kept->scale;
        config->DlssNrFirstPassSmall = kept->small_, config->DlssNrFirstPassHalf = kept->half, config->DlssNrFirstPassRatio = kept->ratio;
    }
    else
    {
        const auto& next = ladder[(size_t) go];
        config->DlssNrPasses = (uint32_t) next.passes;
        config->DlssNrWorkingScale = next.size * 0.01f;
        const bool small_ = next.passes >= 2 && next.first < next.size;
        config->DlssNrFirstPassSmall = small_;
        config->DlssNrFirstPassHalf = false;
        config->DlssNrFirstPassRatio = small_ ? (float) next.first / (float) next.size : 0.0f;
    }

    LOG_INFO("DLSS-NR: the game at {:.1f} images a second at the start, {:.1f} at step {}, graphics card at {:.0f}%", fps[start], fps[(size_t) at], at, GetAutoStatus().load);
    LOG_INFO("DLSS-NR: from step {} to {} of {}: passes {}, {}%, first {}%", at, go, last, ladder[(size_t) go].passes, ladder[(size_t) go].size, ladder[(size_t) go].first);
    config->SaveIni();
    ProfileKeeps(config);
    RequestSettleReset();
}

void RenderLabMenu(Config* config, float menuResScale)
{
    const auto lab = GetLab();
    const auto& c = Costs();
    ImGui::PushItemWidth(260.0f * menuResScale);
    if (lab.on)
    {
        char text[256];
        snprintf(text, sizeof(text), Lang::T("%d of %d: %s"), c.step, c.steps, Lang::T(c.doing.c_str()));
        ImGui::ProgressBar((float) c.step / (float) std::max(c.steps, 1), ImVec2(ImGui::GetFontSize() * 24.0f, 0.0f), text);
        ImGui::SameLine();

        if (ImGui::SmallButton("Stop##lab"))
            CancelMeasure();

        ImGui::TextWrapped("Stand still. The menu closes meanwhile and comes back at the end; open it to stop.");
        ImGui::PopItemWidth();
        return;
    }

    ChooseMenu(config, c, lab);

    if (!lab.said.empty())
        ImGui::TextWrapped("%s", Lang::T(lab.said.c_str()));

    ImGui::Spacing();

    // For who wants to know more.
    if (!ImGui::CollapsingHeader("For the curious: measure every size of DLSS 5"))
    {
        ImGui::PopItemWidth();
        return;
    }

    ImGui::TextWrapped("%s", Lang::T("DLSS 5 can work on a smaller copy of the picture: that is lighter, but less fine. Here every size from 100% to 50% is tried on the same half second of your game, to see what each one costs and what it does to the picture. You do not need this to play."));
    static int passes = 1, which = 1, other = 75;
    ImGui::SliderInt("Passes##lab", &passes, 1, 3);
    HelpMarker("One is DLSS 5 by itself. With more of them each works on what the one before has made.");

    if (passes > 1)
    {
        const char* const kWhich[] = { "All of them", "The last pass", "The first pass" };
        ImGui::Combo("Gets smaller##lab", &which, kWhich, IM_ARRAYSIZE(kWhich));
        HelpMarker("From 100% to 50%, in steps of 5. With three passes, \"the last\" stands for the second and the third."
                   "\nThe first pass is never larger than the last one: it would be given more than is used.");

        if (which > 0)
        {
            if (ImGui::SliderInt(which == 1 ? "The first pass stays at##lab" : "The last pass stays at##lab", &other, 50, 100, "%d%%"))
                other = std::clamp((other + 2) / 5 * 5, 50, 100);
        }
    }

    WhyGrey(WhyIdle(c));
    ImGui::BeginDisabled(c.measuring || !c.valid);

    if (ImGui::Button("Measure every size"))
    {
        g_labAt = -1;
        ShowLab(-1);
        StartLab(passes, which, other, ModelFile::Describe());
    }

    ImGui::EndDisabled();
    HelpMarker("Two to three minutes, standing still. The game is slow meanwhile: the model runs on every frame."
               "\nThe pictures and the numbers also go to dlssnr-recordings, in a folder of their own, lab-01 and on."
               "\nThe same thing measured in several places is put together below, by itself.");

    ImGui::TextDisabled("%s", ModelFile::Describe().c_str());
    HelpMarker("The DLSS 5 file in use, nvngx_dlssnr.dll. For another one, close the game, put it in its place, and measure again: the results of each are kept.");

    if (!lab.pictures.empty())
    {
        ImGui::SeparatorText("Pictures");
        ImGui::BeginDisabled(g_labAt >= 0);

        if (ImGui::Button("Look at them on the whole screen"))
            LabLook(lab);

        ImGui::EndDisabled();
        HelpMarker("Every one is of the very same frame. The menu closes, and comes back when you are done."
                   "\nKeyboard: Left and Right for another size, Up held for the whole size, Down for back and forth between the two every second, Backspace to come back."
                   "\nGamepad: Left and Right, A held, X, and B to come back. The game is not given the gamepad meanwhile."
                   "\nThe game goes on behind them: stand still.");

        if (ImGui::SmallButton("Let go of them"))
            g_labAt = -1, LetGoLab();

        HelpMarker("They take some hundreds of megabytes of the computer's memory. The ones in the folder stay.");
    }

    if (!lab.runs.empty())
    {
        ImGui::SeparatorText("Results");

        // Each by itself, and what was measured the same way in several places as one.
        struct Shown
        {
            std::string name;
            DlssNrLab::Together all;
            const DlssNrLab::Run* one = nullptr;
        };
        auto kind = [](const DlssNrLab::Run& r)
        {
            // Of the lines between the two that are whole.
            const DlssNrLab::Row *from = nullptr, *to = nullptr;
            bool apart = false;

            for (const auto& row : r.rows)
                if (row.size > 0 && !row.again && !DlssNrLab::Whole(row))
                    from = from == nullptr ? &row : from, to = &row, apart = apart || row.first != row.size;

            char text[128];

            if (r.passes < 2 || !apart)
                snprintf(text, sizeof(text), Lang::T(r.passes < 2 ? "%d pass" : "%d passes"), r.passes);
            else if (from->size == to->size)
                snprintf(text, sizeof(text), Lang::T("%d passes, last at %d%%"), r.passes, from->size);
            else
                snprintf(text, sizeof(text), Lang::T("%d passes, first at %d%%"), r.passes, from->first);

            return std::string(text);
        };
        std::vector<Shown> shown;
        std::vector<bool> counted(lab.runs.size(), false);

        for (size_t i = 0; i < lab.runs.size(); ++i)
        {
            if (counted[i] || lab.runs[i].out)
                continue;

            std::vector<const DlssNrLab::Run*> alike;

            for (size_t j = i; j < lab.runs.size(); ++j)
                if (!lab.runs[j].out && DlssNrLab::Alike(lab.runs[i], lab.runs[j]))
                    alike.push_back(&lab.runs[j]), counted[j] = true;

            if (alike.size() < 2)
                continue;

            Shown s;
            char text[128];
            snprintf(text, sizeof(text), Lang::T("Average of %d places"), (int) alike.size());
            s.name = std::string(text) + "  " + kind(lab.runs[i]) + "  " + lab.runs[i].model.substr(0, 34);
            s.all = DlssNrLab::Average(alike);
            s.all.mean.folder = "average", s.all.mean.when = s.name;
            shown.push_back(std::move(s));
        }

        for (const auto& run : lab.runs)
        {
            Shown s;
            s.name = run.when + "  " + kind(run) + "  " + run.model.substr(0, 34) + (run.out ? std::string("  (") + Lang::T("left out") + ")" : "");
            s.one = &run;
            shown.push_back(std::move(s));
        }

        // By their name: a new measurement moves all of them.
        static std::string first, second;
        static size_t known = 0;
        auto find = [&](const std::string& name)
        {
            for (size_t i = 0; i < shown.size(); ++i)
                if (shown[i].name == name)
                    return (int) i;

            return -1;
        };

        // The newest one, as it comes.
        if (known != lab.runs.size() || find(first) < 0)
        {
            known = lab.runs.size();

            for (const auto& s : shown)
                if (s.one != nullptr)
                {
                    first = s.name;
                    break;
                }
        }

        auto choose = [&](const char* label, std::string& at, bool none)
        {
            const int now = find(at);

            if (ImGui::BeginCombo(label, now < 0 ? Lang::T("none") : shown[(size_t) now].name.c_str(), ImGuiComboFlags_HeightLarge))
            {
                for (int i = none ? -1 : 0; i < (int) shown.size(); ++i)
                {
                    ImGui::PushID(i);

                    if (ImGui::Selectable(i < 0 ? Lang::T("none") : shown[(size_t) i].name.c_str(), i == now))
                        at = i < 0 ? "" : shown[(size_t) i].name;

                    ImGui::PopID();
                }

                ImGui::EndCombo();
            }
        };
        auto show = [&](const std::string& name, const char* id)
        {
            const int i = find(name);

            if (i < 0)
                return;

            const auto& s = shown[(size_t) i];
            ImGui::PushID(id);

            if (s.one != nullptr)
                LabTable(config, *s.one, "##lab");
            else
                LabTable(config, s.all.mean, "##lab", &s.all.least, &s.all.most);

            if (s.one != nullptr && ImGui::SmallButton(s.one->out ? "Count it in the average again" : "Leave it out of the average"))
                LeaveOutLab(s.one->folder, !s.one->out);

            ImGui::PopID();
        };
        ImGui::PushItemWidth(std::max(260.0f * menuResScale, ImGui::GetContentRegionAvail().x * 0.7f));
        choose("Measured", first, false);

        if (shown.size() > 1)
            choose("Next to it", second, true);

        ImGui::PopItemWidth();
        show(first, "##lab1");

        if (second != first && find(second) >= 0)
        {
            ImGui::Spacing();
            show(second, "##lab2");
        }

        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        ImGui::TextWrapped("%s", Lang::T("Click a line to have Calibrate start from it. The line at the end is everything whole, measured twice: how far DLSS 5 is from itself."));
        ImGui::PopStyleColor();
    }

    ImGui::PopItemWidth();
}

void RenderPeripheryMenu(Config* config, float menuResScale)
{
    ImGui::PushItemWidth(220.0f * menuResScale);
    ImGui::TextDisabled("Make DLSS 5 cheaper by treating the screen edges differently. DX12 only.");

    if (config->DlssNrUseProxy.value_or_default())
        ImGui::TextDisabled("Inactive while the proxy path is in use.");

    WhyGrey(Costs().measuring ? "Wait for the test to end." : nullptr);
    ImGui::BeginDisabled(Costs().measuring);
    int mode = PeripheryMode(config);

    if (ImGui::Combo("Mode", &mode, "Off\0Quality\0Balanced\0Performance\0Custom\0"))
    {
        config->DlssNrPeriphery = mode != 0;

        if (mode >= 1 && mode <= 3)
            ApplyPeripheryPreset(config, kPeripheryPresets[mode - 1]);
    }

    HelpMarker("Pick one and you are done. Moving a slider under Advanced switches to Custom.");

    if (!MeasuredTag(DlssNrCosts::What::Periphery, mode > 3 ? 0 : mode) && mode != 0)
        GainTag(Gains().periphery);

    ImGui::EndDisabled();

    // What it takes away elsewhere.
    if (mode != 0 && !IsRunningVk())
    {
        const bool used = std::fabs(config->DlssNrSkinStrength.value_or_default() - 1.0f) > 0.005f || std::fabs(config->DlssNrSkinColour.value_or_default() - 1.0f) > 0.005f ||
                          config->DlssNrSkinSoftness.value_or_default() > 0.005f;

        if (used)
            WhyGrey("Your settings for the skin (tab DLSS 5 Style) do nothing while Periphery is on. They are kept, and come back when you turn it off.");
        else
            ImGui::TextDisabled("%s", Lang::T("While it is on, strength, colours and softness of the skin cannot be set (tab DLSS 5 Style)."));
    }

    ChangeLine();
    ImGui::PushID("periphery");
    MeasureButton();
    ImGui::PopID();
    ImGui::BeginDisabled(Costs().measuring);

    DrawZoneDiagram(config, menuResScale);

    const auto x = PeripheryAxis(config, false);
    const auto y = PeripheryAxis(config, true);

    if (config->DlssNrPeriphery.value_or_default())
        ImGui::Text("DLSS 5 computes about %.0f%% of the pixels", x.zone * x.work * y.zone * y.work * 100.0f);
    else
        ImGui::Text("Off: DLSS 5 computes the whole screen");

    bool outline = config->DlssNrPeripheryOutline.value_or_default();

    if (ImGui::Checkbox("Show detail map", &outline))
        config->DlssNrPeripheryOutline = outline;

    HelpMarker("Over the game: how much of the screen's detail DLSS 5 works at. Green in the middle, where it is all of it,"
               "\nthen yellow and orange towards the edges. Close the menu to see it whole."
               "\nIt also appears by itself while an Advanced slider is being moved, and follows it.");

    if (ImGui::TreeNodeEx("Advanced", ImGuiTreeNodeFlags_Framed | ImGuiTreeNodeFlags_SpanAvailWidth))
    {
        bool dragging = false;
        const char* fullTip = "Middle of the screen where DLSS 5 runs at full quality. From there it eases off to the edge: a smaller"
                              " middle makes the change softer, a larger one steeper.";
        const char* coverTip = "How far DLSS 5 reaches. Beyond it the picture is the game's own. 100%: everywhere.";
        const char* edgeTip = "Quality kept at the edges. Higher: better looking. Lower: more FPS.";

        ImGui::SeparatorText("Horizontal");
        ImGui::PushID("h");
        dragging |= PercentSlider("Full quality area", config->DlssNrPeripheryCenter, 10, 95, fullTip);
        dragging |= PercentSlider("DLSS 5 coverage", config->DlssNrCoverage, 60, 100, coverTip);
        dragging |= PercentSlider("Edge quality", config->DlssNrEdgeQuality, 0, 100, edgeTip);
        ImGui::PopID();

        ImGui::SeparatorText("Vertical");
        ImGui::PushID("v");
        dragging |= PercentSlider("Full quality area", config->DlssNrPeripheryCenterY, 10, 95, fullTip);
        dragging |= PercentSlider("DLSS 5 coverage", config->DlssNrCoverageY, 60, 100, coverTip);
        dragging |= PercentSlider("Edge quality", config->DlssNrEdgeQualityY, 0, 100, edgeTip);
        ImGui::PopID();

        ImGui::SeparatorText("Transition");
        dragging |= PercentSlider("Fade", config->DlssNrCentreFade, 5, 50,
                                  "Width of the blend inside the orange border. Larger: less visible.");
        dragging |= PercentSlider("Edge colour match", config->DlssNrEdgeMatch, 0, 100,
                                  "Carries DLSS 5's light and colour shift to the area it does not cover."
                                  " An estimate: lower it if colours bleed. 0%: off.");

        if (dragging)
            DrawDetailMap(config);

        ImGui::TreePop();
    }

    if (ImGui::Button("Reset"))
    {
        config->DlssNrPeriphery = true;
        ApplyPeripheryPreset(config, kPeripheryPresets[1]);
        config->DlssNrCentreFade = 0.15f;
        config->DlssNrEdgeMatch = 0.7f;
        config->DlssNrPeripheryOutline = false;
    }

    HelpMarker("Back to the Balanced settings.");
    ImGui::EndDisabled();
    ImGui::PopItemWidth();
}

// ---- A setting that would be too much, before it is on -------------------------------------------------------------------------
// Set by hand in this page: what it would do, in numbers, and whoever wants it all the same has it. Asked once for the same setting.

struct TooHeavy
{
    FlipState before, asked; // all the settings, as they were and as they were asked for
    DlssNrTooHeavy::Set set;
    DlssNrTooHeavy::Answer answer;
    double drawn = 0.0, wanted = 0.0, left = -1.0; // images a second now, and the ones that are wanted; GB of video memory
    bool automatic = false;                         // Speed is
    float part = 1.0f;                              // HeavyPart
    std::vector<DlssNrTooHeavy::Set> had;           // that were wanted all the same
};

static TooHeavy g_tooHeavy;

// What a pass costs here, and the game without it. What is read is the mean of the last three hundred frames: right after a change it is
// still that of before, and three passes looked as cheap as one. So it is only taken down once the settings have stayed.
struct HeavyKnown
{
    DlssNrTooHeavy::Set ran;
    DlssNrChoose::Cost cost;
    double around = 1.0, game = 0.0, at = -1.0; // when it was last right; below 0: never
    unsigned int width = 0, height = 0;
    double since = 0.0, next = 0.0;
};

static HeavyKnown g_heavyKnown;

// The size goes down to there by itself.
static float HeavyPart(Config* config)
{
    const bool can = config->DlssNrAutoSize.value_or_default() && !config->DlssNrPreSr.value_or_default() && config->DlssNrWorkingScale.value_or_default() <= 1.0f;
    return can ? DlssNrAuto::SizeController::kPart[DlssNrAuto::SizeController::FloorFor(config->DlssNrWorkingScale.value_or_default())] : 1.0f;
}

// As heavy as it stays once what goes by itself has gone as far as it can.
static DlssNrTooHeavy::Set HeavySet(Config* config)
{
    const auto c = StyleSizes(config);
    // By itself it goes as high as it has to.
    const int pace = config->DlssNrAuto.value_or_default() ? DlssNrFits::kMostSpeed : kPaces[std::max(PaceIndex(config), 0)];
    const float part = HeavyPart(config);
    return { c.passes, (int) lroundf(c.first * part), (int) lroundf(c.size * part), pace };
}

static bool HeavyHad(const DlssNrTooHeavy::Set& s) { return std::find(g_tooHeavy.had.begin(), g_tooHeavy.had.end(), s) != g_tooHeavy.had.end(); }

// What it is set to for that.
static DlssNrTooHeavy::Set HeavyAsSet(DlssNrTooHeavy::Set s, float part)
{
    if (part < 1.0f)
        for (int* of : { &s.first, &s.size })
            *of = std::min((int) lroundf(*of / part / 5.0f) * 5, 100);

    return s;
}

static std::string HeavyName(const DlssNrTooHeavy::Set& s, bool automatic)
{
    char text[160];
    const char* const passes = Lang::T(s.passes > 1 ? "%d passes" : "%d pass");
    const int n = snprintf(text, sizeof(text), passes, s.passes);
    const std::string speed = automatic ? std::string() : std::format(", {} x{}", Lang::T("Speed"), s.pace);
    return std::string(text, (size_t) std::clamp(n, 0, (int) sizeof(text) - 1)) + (s.first < s.size ? std::format(", {}% + {}%", s.first, s.size) : std::format(", {}%", s.size)) + speed;
}

// What runs just now: Speed and the size may be going by themselves.
static DlssNrTooHeavy::Set HeavyRuns(Config* config, const AutoStatus& status)
{
    const auto c = StyleSizes(config);
    DlssNrTooHeavy::Set s { c.passes, c.first, c.size, config->DlssNrAuto.value_or_default() && status.active ? std::max(status.pace, 1) : (int) kPaces[std::max(PaceIndex(config), 0)] };

    if (status.size > 0 && c.size > 0)
        s.first = c.first * status.size / c.size, s.size = status.size;

    return s;
}

static void HeavyLearn()
{
    auto& k = g_heavyKnown;
    const double now = ImGui::GetTime();

    if (now < k.next)
        return;

    k.next = now + 0.5;
    Config* config = Config::Instance();
    SetWanted(config->DlssNrCalibrateScreenFps.value_or_default() > 0 ? DrawnWanted(config) : 0.0);
    const auto& c = Costs();
    const auto status = GetAutoStatus();
    const auto ran = HeavyRuns(config, status);

    if (!(ran == k.ran) || !config->DlssNrEnabled.value_or_default() || !c.valid || c.measuring || LabLooking() || status.starting || c.width == 0 || c.mean <= 0.0 || c.game <= 0.0 ||
        !status.frames.valid || status.frames.fps <= 1.0)
    {
        k.ran = ran, k.since = now;
        return;
    }

    if (now - k.since < 2.0 + std::min(300.0 / status.frames.fps, 30.0))
        return;

    const DlssNrChoose::Combo combo { ran.passes, ran.first, ran.size };
    const auto lab = GetLab();
    k.cost = lab.cost;

    // Measured here, and with this picture; else from what runs.
    if (k.cost.pixels <= 0.0 || (unsigned int) k.cost.picture.w != c.width || (unsigned int) k.cost.picture.h != c.height)
        k.cost = DlssNrChoose::CostOf(combo, ran.pace, c.mean, config->DlssNrLighter.value_or_default());

    k.cost.picture = { (decltype(k.cost.picture.w)) c.width, (decltype(k.cost.picture.h)) c.height };
    DlssNrChoose::Room room;
    room.lighter = config->DlssNrLighter.value_or_default();
    room.Measured(combo, k.cost, ran.pace, c.mean);
    k.around = room.around, k.game = c.game, k.width = c.width, k.height = c.height, k.at = now;
}

// true: it would be too much, and the settings are as before until there is an answer.
static bool HeavyLook(Config* config, const FlipState& before, const DlssNrTooHeavy::Set& was)
{
    const auto set = HeavySet(config);
    const auto& c = Costs();

    if (set == was || HeavyHad(set) || !config->DlssNrEnabled.value_or_default() || c.measuring || LabLooking())
        return false;

    const auto& k = g_heavyKnown;

    // Not known of this picture: nothing is said.
    if (k.at < 0.0 || ImGui::GetTime() - k.at > 300.0 || k.width != c.width || k.height != c.height)
        return false;

    auto& h = g_tooHeavy;
    const auto status = GetAutoStatus();
    DlssNrTooHeavy::Here here;
    here.cost = k.cost, here.around = k.around, here.lighter = Config::Instance()->DlssNrLighter.value_or_default(), here.game = k.game;
    here.wanted = config->DlssNrCalibrateScreenFps.value_or_default() > 0 ? DrawnWanted(config) : c.budget > 0.0 ? 1000.0 / c.budget : 30.0;
    here.now = was;

    if (const auto& m = status.memory; m.totalGb > 0.0)
        here.memory = std::max(m.given > 0.0 ? m.given - m.taken : m.totalGb - m.usedGb, 0.0);

    const auto answer = DlssNrTooHeavy::Look(here, set);
    LOG_INFO("DLSS-NR: asked for {} passes {}/{}% x{}: reckoned {:.1f} ms and {:.0f} images a second of {:.0f}, game {:.1f} ms, {:+.2f} GB with {:.2f} left: {}", set.passes, set.first,
             set.size, set.pace, answer.model, answer.fps, here.wanted, here.game, answer.needs, here.memory, answer.heavy ? "asks first" : "goes");

    if (!answer.heavy)
        return false;

    h.before = before, h.asked = FlipRead(*config);
    h.set = set, h.answer = answer;
    h.drawn = GetLiveStats().renderedFps, h.wanted = here.wanted, h.left = here.memory;
    h.automatic = config->DlssNrAuto.value_or_default();
    h.part = HeavyPart(config);
    FlipPut(config, h.asked, h.before);
    return true;
}

// What is asked for once holds everywhere: the passes and the size by hand are the ones Calibrate starts from, and a Speed by hand is not
// above the highest one. There were two of each, and they went their own ways.
struct Asked
{
    uint32_t passes = 0;
    int calibrate = 0, most = 0, pace = 0;
    float scale = 1.0f, first = 1.0f;

    static Asked Of(Config* config)
    {
        Asked a;
        a.passes = config->DlssNrPasses.value_or_default();
        a.calibrate = config->DlssNrCalibratePasses.value_or_default();
        a.most = config->DlssNrMaxPace.value_or_default();
        a.pace = config->DlssNrAuto.value_or_default() ? (int) lroundf(config->DlssNrAutoMinPace.value_or_default()) : (int) kPaces[std::max(PaceIndex(config), 0)];
        a.scale = config->DlssNrWorkingScale.value_or_default();
        const float ratio = config->DlssNrFirstPassRatio.value_or_default();
        a.first = !config->DlssNrFirstPassSmall.value_or_default() ? 1.0f : ratio > 0.0f ? ratio : config->DlssNrFirstPassHalf.value_or_default() ? 0.5f : 2.0f / 3.0f;
        return a;
    }
};

static void OneValue(Config* config, const Asked& was)
{
    const Asked now = Asked::Of(config);

    if (now.calibrate != was.calibrate)
        config->DlssNrPasses = (uint32_t) std::clamp(now.calibrate, 1, 3);
    else if (now.passes != was.passes || (now.passes != (uint32_t) now.calibrate && config->DlssNrCalibrateScale.value_or_default() <= 0))
        config->DlssNrCalibratePasses = std::clamp((int) now.passes, 1, 3);

    if (now.scale != was.scale || now.first != was.first)
    {
        const int size = std::clamp((int) lroundf(now.scale * 100.0f), 30, 100);
        config->DlssNrCalibrateScale = size;
        config->DlssNrCalibrateFirst = std::clamp((int) lroundf(size * now.first), 15, size);
    }

    if (now.most < was.most && now.pace > now.most)
    {
        int at = 0;

        while (at + 1 < kPaceCount && (int) kPaces[at + 1] <= now.most)
            ++at;

        if (config->DlssNrAuto.value_or_default())
            config->DlssNrAutoMinPace = kPaces[at];
        else
            ApplyPace(config, at);
    }
    else if (now.pace != was.pace && now.pace > now.most)
        config->DlssNrMaxPace = now.pace;
}

static void HeavyAsk(Config* config)
{
    auto& h = g_tooHeavy;
    const auto& a = h.answer;
    const ImVec2 middle = ImGui::GetMainViewport()->GetCenter();
    ImGui::SetNextWindowPos(middle, ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(std::min(ImGui::GetFontSize() * 34.0f, ImGui::GetMainViewport()->Size.x * 0.9f), 0.0f));

    if (!ImGui::BeginPopupModal("##tooheavy", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings))
        return;

    const ImVec4 orange(1.0f, 0.75f, 0.3f, 1.0f);
    ImGui::PushFontSize(ImGui::GetFontSize() * 1.25f);
    ImGui::PushStyleColor(ImGuiCol_Text, orange);
    ImGui::TextWrapped("%s", Lang::T("This is a lot for your graphics card"));
    ImGui::PopStyleColor();
    ImGui::PopFontSize();
    ImGui::TextWrapped("%s", HeavyName(HeavyAsSet(h.set, h.part), h.automatic).c_str());
    ImGui::Spacing();

    if (a.fps < h.wanted * 0.9)
    {
        if (h.drawn > 0.0)
            ImGui::TextWrapped(Lang::T("The game would draw about %.0f images a second here, instead of %.0f now. It needs %.0f to be smooth."), a.fps, h.drawn, h.wanted);
        else
            ImGui::TextWrapped(Lang::T("The game would draw about %.0f images a second here. It needs %.0f to be smooth."), a.fps, h.wanted);

        ImGui::TextWrapped(Lang::T("DLSS 5 alone would take about %.0f ms of every image."), a.model);
    }

    if (a.full)
        ImGui::TextWrapped(Lang::T("It takes about %.1f GB more video memory, and %.1f GB are left: the game may stutter."), a.needs, h.left);

    ImGui::TextDisabled("%s", Lang::T("Reckoned for the place you are in, not measured."));
    ImGui::Spacing();
    int did = 0;
    const ImVec2 wide(-1.0f, 0.0f);

    if (a.other)
    {
        char text[256];
        snprintf(text, sizeof(text), Lang::T("Rather this, about %.0f images a second: %s"), a.insteadFps, HeavyName(HeavyAsSet(a.instead, h.part), h.automatic).c_str());

        if (ImGui::Button((std::string(text) + "##instead").c_str(), wide))
            did = 2;

        if (ImGui::IsWindowAppearing())
            ImGui::SetItemDefaultFocus();
    }

    if (ImGui::Button("Leave it as it was", wide))
        did = 3;

    if (!a.other && ImGui::IsWindowAppearing())
        ImGui::SetItemDefaultFocus();

    if (ImGui::Button("Put it on all the same", wide))
        did = 1;

    // Back, as everywhere else in the menu.
    if (did == 0 && !ImGui::IsWindowAppearing() && (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
        did = 3;

    const Asked was = Asked::Of(config);

    if (did == 1 || did == 2)
        FlipPut(config, h.before, h.asked);

    if (did == 1)
        h.had.push_back(h.set);

    if (did == 2)
    {
        const auto o = HeavyAsSet(a.instead, h.part);
        config->DlssNrPasses = (uint32_t) o.passes;
        config->DlssNrWorkingScale = o.size * 0.01f;
        const bool small_ = o.passes >= 2 && o.first < o.size;
        config->DlssNrFirstPassSmall = small_;
        config->DlssNrFirstPassHalf = false;
        config->DlssNrFirstPassRatio = small_ ? (float) o.first / (float) o.size : 0.0f;

        if (!h.automatic && o.pace != h.set.pace)
            for (int i = 0; i < kPaceCount; ++i)
                if ((int) kPaces[i] == o.pace)
                    ApplyPace(config, i);
    }

    if (did == 1 || did == 2)
        OneValue(config, was);

    if (did != 0)
    {
        LOG_INFO("DLSS-NR: {}", did == 1 ? "wanted all the same" : did == 2 ? "what was offered is on" : "left as it was");
        ImGui::CloseCurrentPopup();
    }

    ImGui::EndPopup();
}

static void RenderMenuParts(Config* config, float menuResScale);

void RenderMenu(Config* config, float menuResScale)
{
    const FlipState before = FlipRead(*config);
    const auto was = HeavySet(config);
    const bool speed = config->DlssNrAuto.value_or_default(), size = config->DlssNrAutoSize.value_or_default();
    const Asked asked = Asked::Of(config);
    const bool undo = Costs().undo;
    const int scaleOf = config->DlssNrCalibrateScale.value_or_default(), firstOf = config->DlssNrCalibrateFirst.value_or_default();
    RenderMenuParts(config, menuResScale);

    // While the settings are tried they are not what anyone asks for.
    if (Costs().measuring || LabLooking())
        return HeavyAsk(config);

    // Taken back as a whole, it is no wish of its own.
    if (undo == GetCosts().undo)
        OneValue(config, asked);

    // Something that goes by itself, switched on or off, is no setting that is too much: what it had put on is what goes.
    if (speed == config->DlssNrAuto.value_or_default() && size == config->DlssNrAutoSize.value_or_default() && HeavyLook(config, before, was))
    {
        // They are as before, until there is an answer: these too.
        config->DlssNrCalibratePasses = std::clamp((int) asked.calibrate, 1, 3), config->DlssNrMaxPace = asked.most;
        config->DlssNrCalibrateScale = scaleOf, config->DlssNrCalibrateFirst = firstOf;
        ImGui::ClearActiveID(); // or a slider that is still held would ask for it again
        ImGui::OpenPopup("##tooheavy");
    }

    HeavyAsk(config);
}

static void RenderMenuParts(Config* config, float menuResScale)
{
    DrawFilmPicker(config);

    // DLSS Neural Rendering -----------------------------
    // The essentials first -- on or off, a preset, the look -- then everything else folded away.
    ImGui::Spacing();
    {
        SectionStatus(config);
        SectionProfile(config);
        SectionSteps();

        ImGui::Spacing();
        ImGui::PushItemWidth(220.0f * menuResScale);

        SectionSimple(config);
        ImGui::Spacing();

        if (!config->MenuExpert.value_or_default())
        {
            ImGui::TextDisabled("%s", Lang::T("All the other settings: tick \"Expert mode\" in the list on the left."));
            ImGui::PopItemWidth();
            return;
        }

        if (ImGui::TreeNodeEx("Report, tests", ImGuiTreeNodeFlags_Framed | ImGuiTreeNodeFlags_SpanAvailWidth))
        {
            SectionReport(config);
            bool tools = config->DlssNrTestTools.value_or_default();

            if (ImGui::Checkbox("Show Test tools", &tools))
                config->DlssNrTestTools = tools;

            HelpMarker("Films, measurements and recordings, for tracking a defect down. Nothing in there is needed to play."
                       "\nTheir keys work only while this is on.");

            if (tools)
                SectionTest(config);

            ImGui::TreePop();
        }

        ImGui::Spacing();

        if (!ImGui::TreeNodeEx("Expert", ImGuiTreeNodeFlags_Framed | ImGuiTreeNodeFlags_SpanAvailWidth))
        {
            ImGui::PopItemWidth();
            return;
        }

        ImGui::SeparatorText("Quick setup");
        SectionQuickSetup(config);

        ImGui::SeparatorText("In motion");
        SectionSteady(config);

        ImGui::SeparatorText("Frame generation");
        SectionFrameGen(config);

        ImGui::SeparatorText("Frame rate check");
        SectionLive(config);

        ImGui::SeparatorText("More settings");
        ImGui::TextDisabled("Optional: a preset already sets all of these.");

        if (BeginGroup("Performance (size above 100%, background model)"))
        {
            GroupPerformance(config);
            ImGui::TreePop();
        }

        if (BeginGroup("Image stability (flicker, pulsing, light pop-in)"))
        {
            GroupStability(config);
            ImGui::TreePop();
        }

        if (BeginGroup("Anti-ghosting"))
        {
            GroupAntiGhost(config);
            ImGui::TreePop();
        }

        if (PaceIndex(config) < 0 && BeginGroup("Model cadence (how often it runs)"))
        {
            GroupCadence(config);
            ImGui::TreePop();
        }

        if (BeginGroup("Benchmark"))
        {
            GroupBenchmark(config);
            ImGui::TreePop();
        }

        if (BeginGroup("Compare and debug"))
        {
            GroupCompare(config);
            ImGui::TreePop();
        }

        if (BeginGroup("Advanced cache settings"))
        {
            GroupAdvancedCache(config);
            ImGui::TreePop();
        }

        if (BeginGroup("Developer tools"))
        {
            GroupDeveloper(config);
            ImGui::TreePop();
        }

        ImGui::TreePop();
        ImGui::PopItemWidth();
    }
}


// ---- DLSS 5 Style: all that changes how the picture looks, and nothing of what it costs ----

// As it was before the last "as it was made".
struct Looks
{
    decltype(Config::DlssNrPassStyles) passStyles;
    decltype(Config::DlssNrStyle) style;
    decltype(Config::DlssNrIntensity) intensity;
    decltype(Config::DlssNrLocalStructure) structure;
    decltype(Config::DlssNrLocalTone) tone;
    decltype(Config::DlssNrSkinStructure) skin;
    decltype(Config::DlssNrAutoMask) mask;
    decltype(Config::DlssNrTransferStrength) strength;
    decltype(Config::DlssNrColourStrength) colour;
    decltype(Config::DlssNrRegionMask) region;
    decltype(Config::DlssNrLight) light;
    decltype(Config::DlssNrShadows) shadows;
    decltype(Config::DlssNrWarmth) warmth;
    decltype(Config::DlssNrSkinStrength) skinStrength;
    decltype(Config::DlssNrSkinColour) skinColour;
    decltype(Config::DlssNrSkinSoftness) skinSoft;
};

static Looks LooksNow(Config* c)
{
    return { c->DlssNrPassStyles, c->DlssNrStyle, c->DlssNrIntensity, c->DlssNrLocalStructure, c->DlssNrLocalTone, c->DlssNrSkinStructure, c->DlssNrAutoMask,
             c->DlssNrTransferStrength, c->DlssNrColourStrength, c->DlssNrRegionMask, c->DlssNrLight, c->DlssNrShadows, c->DlssNrWarmth, c->DlssNrSkinStrength,
             c->DlssNrSkinColour, c->DlssNrSkinSoftness };
}

static void LooksPut(Config* c, const Looks& l)
{
    c->DlssNrPassStyles = l.passStyles, c->DlssNrStyle = l.style, c->DlssNrIntensity = l.intensity, c->DlssNrLocalStructure = l.structure, c->DlssNrLocalTone = l.tone;
    c->DlssNrSkinStructure = l.skin, c->DlssNrAutoMask = l.mask, c->DlssNrTransferStrength = l.strength, c->DlssNrColourStrength = l.colour, c->DlssNrRegionMask = l.region;
    c->DlssNrLight = l.light, c->DlssNrShadows = l.shadows, c->DlssNrWarmth = l.warmth;
    c->DlssNrSkinStrength = l.skinStrength, c->DlssNrSkinColour = l.skinColour, c->DlssNrSkinSoftness = l.skinSoft;
    DlssNr::RequestSettleReset();
}

static void StylePick(Config* config)
{
    // The model's look. Moved up from the Model section: it changes the picture more than any
    // other single setting, and it is the first thing to match when comparing with RenoDX.
    int style = (int) std::min(config->DlssNrStyle.value_or_default(), 2u);
    ImGui::TextUnformatted("Model style:");
    ImGui::SameLine();

    if (ImGui::RadioButton("Default##style", style == 0))
        config->DlssNrStyle = 0u;

    ImGui::SameLine();

    if (ImGui::RadioButton("Natural##style", style == 1))
        config->DlssNrStyle = 1u;

    ImGui::SameLine();

    if (ImGui::RadioButton("Cinematic##style", style == 2))
        config->DlssNrStyle = 2u;

    HelpMarker("The model's own processing profiles -- the biggest single difference in look."
               "\n\nDefault: the strongest. Boosts local contrast and deepens lighting, and can"
               "\noversaturate or look stylised."
               "\nNatural: the same detail work with a gentler hand; skin tones and tonal balance"
               "\nstay closer to what the game rendered. RenoDX setups often use this one."
               "\nCinematic: tones down the shine and over-processing for a film-like look."
               "\n\nRead when the model is built, so a change rebuilds it after a moment. The names"
               "\ncome from community testing; NVIDIA ships no names in the binaries.");

}

static void StylePasses(Config* config)
{
    const int passes = (int) std::clamp(config->DlssNrPasses.value_or_default(), 1u, 30u);

    // A style per pass after the first: inherit (the main style) by default, or stacked looks.
    if (passes > 1 && ImGui::TreeNode("Style of each pass"))
    {
        std::vector<int> styles;
        {
            const std::string list = config->DlssNrPassStyles.value_or_default();
            size_t start = 0;

            while (!list.empty() && start <= list.size() && styles.size() < 29)
            {
                const size_t end = std::min(list.find(',', start), list.size());
                const std::string token = list.substr(start, end - start);
                char* stop = nullptr;
                const long v = std::strtol(token.c_str(), &stop, 10);
                styles.push_back(stop != token.c_str() && v >= 0 && v <= 2 ? (int) v : -1);
                start = end + 1;
            }
        }

        styles.resize(std::max<size_t>(styles.size(), (size_t) passes - 1), -1);

        static const char* names[] = { "Inherit", "Default", "Natural", "Cinematic" };
        static const char* mainNames[] = { "Default", "Natural", "Cinematic" };
        bool changed = false;

        ImGui::TextDisabled("Pass 1: %s (the model style above)",
                            mainNames[std::min(config->DlssNrStyle.value_or_default(), 2u)]);

        for (int p = 2; p <= passes; p++)
        {
            int choice = styles[p - 2] + 1;
            ImGui::SetNextItemWidth(ImGui::GetFontSize() * 9.0f);
            const std::string label = "Pass " + std::to_string(p) + "##passstyle" + std::to_string(p);

            if (ImGui::Combo(label.c_str(), &choice, names, IM_ARRAYSIZE(names)))
            {
                styles[p - 2] = choice - 1;
                changed = true;
            }
        }

        HelpMarker("Each pass after the first can use a style of its own, or inherit the main one."
                   "\nStacking looks is the point: Natural + Default + Cinematic, or Natural + Natural +"
                   "\nCinematic, over 3 passes. Changing one rebuilds that pass only.");

        if (ImGui::SmallButton("All inherit"))
        {
            std::fill(styles.begin(), styles.end(), -1);
            changed = true;
        }

        if (changed)
        {
            // Trailing inherits are dropped, so an all-inherit list is empty, as before.
            while (!styles.empty() && styles.back() < 0)
                styles.pop_back();

            std::string list;

            for (size_t i = 0; i < styles.size(); i++)
                list += (i ? "," : "") + std::to_string(styles[i]);

            config->DlssNrPassStyles = list;
        }

        ImGui::TreePop();
    }
}

// One side of what DLSS 5 changed, in percent, with a button back to its middle. Follows the hand: nothing has to be built.
static void StylePart(const char* name, CustomOptional<float>& of, float least, float middle, const char* format)
{
    int v = (int) lroundf(of.value_or_default() * 100.0f);
    const int low = (int) lroundf(least * 100.0f);

    if (ImGui::SliderInt(name, &v, low, low < 0 ? -low : 200, format))
        of = v / 100.0f;

    if (v != (int) lroundf(middle * 100.0f))
    {
        ImGui::SameLine();
        ImGui::PushID(name);

        if (ImGui::SmallButton("Reset"))
            of = middle;

        ImGui::PopID();
    }
}

void RenderStyleMenu(Config* config, float menuResScale)
{
    static std::optional<Looks> before;
    DlssNr::ModelFile::Start(); // which one it is decides how the skin is found
    ImGui::PushItemWidth(260.0f * menuResScale);
    ImGui::TextWrapped("%s", Lang::T("Everything about the look of the picture: colours, contrast, skin. For a smoother game, see the tab DLSS 5."));

    if (const int key = config->DlssNrCompareKey.value_or_default(); key >= VK_F1 && key <= VK_F24)
    {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        ImGui::TextWrapped(Lang::T("Press F%d while playing to compare: your settings, then DLSS 5 without any setting, then the game without DLSS 5."), key - VK_F1 + 1);
        ImGui::PopStyleColor();
    }

    WhyGrey(config->DlssNrEnabled.value_or_default() ? nullptr : "DLSS 5 is off: turn it on first.");
    ImGui::BeginDisabled(!config->DlssNrEnabled.value_or_default());
    ImGui::SeparatorText("Calibrate the style");
    StyleHelp(config, Costs(), GetLab());
    ImGui::SeparatorText("By hand");

    if (ImGui::Button("Everything here as it was made"))
    {
        before.emplace(LooksNow(config));
        config->DlssNrPassStyles = std::string();
        config->DlssNrIntensity = 1.0f, config->DlssNrLocalStructure = 1.0f, config->DlssNrLocalTone = 1.0f, config->DlssNrSkinStructure = -1.0f;
        config->DlssNrAutoMask = true, config->DlssNrTransferStrength = 1.0f, config->DlssNrColourStrength = 1.0f, config->DlssNrRegionMask = 0u;
        config->DlssNrLight = 1.0f, config->DlssNrShadows = 1.0f, config->DlssNrWarmth = 0.0f;
        config->DlssNrSkinStrength = 1.0f, config->DlssNrSkinColour = 1.0f, config->DlssNrSkinSoftness = 0.0f;
        DlssNr::RequestSettleReset();
    }

    HelpMarker("Every slider of this page in its middle. The model style, Clean outlines and the white point stay as they are.");

    if (before.has_value())
    {
        ImGui::SameLine();

        if (ImGui::Button("Undo##looks"))
            LooksPut(config, *before), before.reset();
    }

    ImGui::SeparatorText("Character");
    StylePick(config);
    StylePasses(config);

    DeferredSlider("Intensity", &config->DlssNrIntensity, 0.0f, 2.0f, 1.0f);

    HelpMarker("How boldly DLSS 5 redraws, inside of it: it decides itself what to do with that. Overall strength, below, takes its finished picture"
               "\nand gives more or less of it.");

    static const char* nrPresetNames[] = { "Default (the model's own choice)", "Preset 1 (old model, slower)",
                                           "Preset 2 (new model, faster)" };
    const auto asked = config->DlssNrPreset.value_or_default();
    int preset = asked < 3 ? (int) asked : 0;

    if (ImGui::Combo("Model preset", &preset, nrPresetNames, IM_ARRAYSIZE(nrPresetNames)))
        config->DlssNrPreset = (uint32_t) preset;

    HelpMarker("nvngx_dlssnr.dll 310.9.16 holds two models, and Default is Preset 2 there. The older files hold only the"
               "\nfirst. Preset 1 draws stronger shadows and reflections, and more of a glow around characters."
               "\n\nNot the same scale as the super resolution or ray reconstruction presets.");


    ImGui::SeparatorText("Light and contrast");
    float transfer = config->DlssNrTransferStrength.value_or_default();
    if (ImGui::SliderFloat("Overall strength", &transfer, 0.0f, 2.0f, "%.2f"))
        config->DlssNrTransferStrength = transfer;

    ImGui::SameLine();
    if (std::fabs(transfer - 1.0f) > 0.005f && ImGui::SmallButton("Reset##detail"))
        config->DlssNrTransferStrength = 1.0f;

    HelpMarker("How much of DLSS 5 you see. This is the first slider to use for a stronger or a weaker effect.\n\n"
               "0: the game without DLSS 5. 1: as DLSS 5 made it. Between the two: a mix. Above 1: the effect is exaggerated.");

    StylePart("Added light", config->DlssNrLight, 0.0f, 1.0f, "%d%%");
    HelpMarker("What DLSS 5 makes brighter. 0%: the light stays the game's own. 100%: as DLSS 5 made it. 200%: twice as far.");
    StylePart("Added shadows", config->DlssNrShadows, 0.0f, 1.0f, "%d%%");
    HelpMarker("What DLSS 5 makes darker, each place next to an object included. 0%: the shadows stay the game's own. 100%: as DLSS 5 made them."
               "\n200%: twice as deep.");

    DeferredSlider("Local contrast", &config->DlssNrLocalTone, 0.0f, 2.0f, 1.0f);

    HelpMarker("How much darker the dark places and brighter the bright ones become, each next to what is around it. Read when the model is built:"
               "\nthe picture stops for a moment when the slider is let go of.");

    int clean = (int) lroundf(config->DlssNrCleanOutlines.value_or_default() * 100.0f);

    if (ImGui::SliderInt("Clean outlines", &clean, 0, 100, clean == 0 ? "Off" : "%d%%"))
        config->DlssNrCleanOutlines = clean / 100.0f;

    HelpMarker("Against the light rim DLSS 5 draws around characters and close objects."
               "\nThe light it adds to the scenery beside them is taken off, the detail stays. The character is not touched.");

    if (clean > 0)
        CostTag(DlssNrEffects::gpuClock.ms[DlssNrEffects::Cost_Outline].load());

    ImGui::SeparatorText("Colours");
    float colour = config->DlssNrColourStrength.value_or_default();
    if (ImGui::SliderFloat("Colour strength", &colour, 0.0f, 4.0f, "%.2f"))
        config->DlssNrColourStrength = colour;

    ImGui::SameLine();
    if (std::fabs(colour - 1.0f) > 0.005f && ImGui::SmallButton("Reset##colour"))
        config->DlssNrColourStrength = 1.0f;

    HelpMarker("How much of DLSS 5's colours you see.\n\n"
               "0: the game's own colours, only light and shade change. 1: the colours of DLSS 5. Above 1: more vivid.");

    StylePart("Cold <> Warm", config->DlssNrWarmth, -1.0f, 0.0f, "%+d%%");
    HelpMarker("The whole picture a little bluer to the left, a little more golden to the right. Its brightness stays. In the middle nothing is changed.");

    bool hold = config->DlssNrHoldColours.value_or_default();

    if (ImGui::Checkbox("People keep their colours when the view turns", &hold))
        config->DlssNrHoldColours = hold;

    HelpMarker("DLSS 5 colours a face by what is behind it: pale in front of fog, red in front of wood. On, what is on the screen keeps the colours it\n"
               "has and changes them over a few seconds only. Where the light of the game itself changes, it follows at once.");

    ImGui::SeparatorText("Detail and sharpness");
    DeferredSlider("Relief and detail", &config->DlssNrLocalStructure, 0.0f, 2.0f, 1.0f);


    HelpMarker("How much relief DLSS 5 draws: folds, pores, bark, stone. Read when the model is built: the picture stops for a moment when the slider"
               "\nis let go of.");

    ImGui::TextDisabled("%s", Lang::T("The sharpness of the whole picture is at the bottom of this page."));

    ImGui::SeparatorText("Faces and skin");
    DeferredSlider("Relief of the skin", &config->DlssNrSkinStructure, -1.0f, 2.0f, -1.0f);

    HelpMarker("-1: the skin follows \"Relief and detail\", as DLSS 5 does by itself. From 0 up, the skin has a setting of its own: 0 for none, higher for\n"
               "more marked pores and wrinkles.");

    bool autoMask = config->DlssNrAutoMask.value_or_default();
    if (ImGui::Checkbox("Auto skin mask", &autoMask))
        config->DlssNrAutoMask = autoMask;

    HelpMarker("DLSS 5 finds the skin in the picture by itself, and \"Relief of the skin\" acts on it. Leave it on: without it that slider does nothing.");

    const bool apart = SkinApart(config);

    // Before them: it is why they are grey.
    if (!apart)
        WhyGrey(IsRunningVk() ? "The four settings below are for DirectX 12 games only." :
                config->DlssNrPeriphery.value_or_default() ? "The four settings below do not work together with Periphery: turn it off to use them. What you set here is kept." :
                config->DlssNrPreSr.value_or_default() ? "The four settings below do not work while DLSS 5 works before the upscaler (pre-SR)." :
                GetSkinState() == SkinState_Unknown ? "The four settings below do nothing with this version of the DLSS 5 file." : "The four settings below cannot be used on this graphics card.");

    ImGui::BeginDisabled(!apart && GetSkinState() != SkinState_Unknown);
    StylePart("Strength on the skin", config->DlssNrSkinStrength, 0.0f, 1.0f, "%d%%");
    HelpMarker("How much DLSS 5 changes the light of faces, arms and hands, over all the other settings. 0%: as in the game. 100%: as the rest of the picture.\n200%: twice as far.");
    StylePart("Colours of the skin", config->DlssNrSkinColour, 0.0f, 1.0f, "%d%%");
    HelpMarker("How far DLSS 5 changes the colours of the skin. Lower it where faces turn orange or too pale. 0%: the colours of the game.");

    int soft = (int) lroundf(config->DlssNrSkinSoftness.value_or_default() * 100.0f);

    if (ImGui::SliderInt("Softness of the skin", &soft, 0, 100, soft == 0 ? "Off" : "%d%%"))
        config->DlssNrSkinSoftness = soft / 100.0f;

    HelpMarker("A skin that looks less like plastic or stone: light spreads a little in it, as in a real one. Eyes, hair and clothes stay sharp.\n"
               "Above 50% the fine pores go too.");

    bool show = config->DlssNrSkinShow.value_or_default();

    if (ImGui::Checkbox("Show the skin in green", &show))
        config->DlssNrSkinShow = show;

    HelpMarker("To see what these three sliders act on. DLSS 5 itself says where the skin is: very close faces, tattoos and distant people are found less well.");
    ImGui::EndDisabled();

    if (const auto state = GetSkinState(); apart && state == SkinState_Size)
        WhyGrey("At this size DLSS 5 does not say where the skin is: change \"Size of DLSS 5\" by a step or two.");
    else if (apart && state == SkinState_Waits)
        ImGui::TextDisabled("%s", Lang::T("The skin is being looked for..."));

    ImGui::SeparatorText("Only a part of the picture");
    static const char* regionNames[] = { "Whole frame", "Scenery only (keep characters)",
                                         "Foreground only" };
    int region = (int) config->DlssNrRegionMask.value_or_default();
    if (region < 0 || region > 2)
        region = 0;
    if (ImGui::Combo("Region", &region, regionNames, IM_ARRAYSIZE(regionNames)))
        config->DlssNrRegionMask = (uint32_t) region;

    HelpMarker("Keeps DLSS 5 off part of the picture, chosen by depth."
                   "\n\nScenery only: what stands near the camera -- usually your character -- stays"
                   "\nexactly as the game drew it, faces included, and everything behind gets DLSS 5."
                   "\nForeground only is the other way round."
                   "\n\nThe model still sees the whole frame, so its lighting stays coherent; only what"
                   "\nreaches the screen is masked. Costs a fraction of a millisecond, no FPS lost."
                   "\n\nWhole frame is the pass exactly as before.");

    if (region != 0)
    {
        float distance = config->DlssNrRegionMaskDistance.value_or_default();
        if (ImGui::SliderFloat("Near distance", &distance, 2.0f, 2000.0f, "%.0f", ImGuiSliderFlags_Logarithmic))
            config->DlssNrRegionMaskDistance = std::max(distance, 0.01f);

        ImGui::SameLine();
        if (ImGui::SmallButton("Reset##maskdistance"))
            config->DlssNrRegionMaskDistance = 40.0f;

        HelpMarker("Where near ends, in the depth buffer's own units (distance over the camera's"
                       "\nnear plane, so it differs from game to game). About 40 frames a third-person"
                       "\ncharacter. Turn on Show mask and move it until the tint covers what you want.");

        float softness = config->DlssNrRegionMaskSoftness.value_or_default();
        if (ImGui::SliderFloat("Edge softness", &softness, 0.05f, 2.0f, "%.2f stops"))
            config->DlssNrRegionMaskSoftness = std::max(softness, 0.01f);

        ImGui::SameLine();
        if (ImGui::SmallButton("Reset##masksoftness"))
            config->DlssNrRegionMaskSoftness = 0.5f;

        HelpMarker("How gradually near turns into far, in stops of distance either side of the"
                       "\nnear distance. Wider hides the edge, narrower follows the silhouette.");

        float strength = config->DlssNrRegionMaskStrength.value_or_default();
        if (ImGui::SliderFloat("Mask strength", &strength, 0.0f, 1.0f, "%.2f"))
            config->DlssNrRegionMaskStrength = std::clamp(strength, 0.0f, 1.0f);

        ImGui::SameLine();
        if (ImGui::SmallButton("Reset##maskstrength"))
            config->DlssNrRegionMaskStrength = 1.0f;

        HelpMarker("How much of the game's own picture the masked part gets back. 1 is all of it"
                       "\n(no DLSS 5 there at all), 0.5 keeps half of DLSS 5's change, 0 is no mask.");

        bool ignoreFloor = config->DlssNrRegionMaskIgnoreFloor.value_or_default();
        if (ImGui::Checkbox("Ignore the ground", &ignoreFloor))
            config->DlssNrRegionMaskIgnoreFloor = ignoreFloor;

        HelpMarker("Near counts only on upright surfaces -- characters, props, pillars -- and not on"
                       "\nthe ground under the camera, which is just as near but is scenery. Off masks"
                       "\neverything nearer than the distance.");

        bool show = config->DlssNrRegionMaskShow.value_or_default();
        if (ImGui::Checkbox("Show mask", &show))
            config->DlssNrRegionMaskShow = show;

        HelpMarker("Tints magenta the part left as the game drew it, to set the distance. Turn it"
                       "\noff when done. Not shown in side-by-side compare or a debug view, where the"
                       "\nmask stands aside.");
    }


    if (BeginGroup("Brightness DLSS 5 is given (white point)"))
    {
        GroupColour(config);
        ImGui::TreePop();
    }

    ImGui::EndDisabled();
    ImGui::PopItemWidth();
}

// The line on screen: what Neural Rendering runs as and the frames the game renders per second. Shown
// for a few seconds after every switch of the comparison key, during a benchmark, and all the time when
// asked for -- never otherwise.
static bool OutlineWanted()
{
    auto config = Config::Instance();
    return config->DlssNrPeripheryOutline.value_or_default() && config->DlssNrEnabled.value_or_default() &&
           config->DlssNrPeriphery.value_or_default();
}

static bool StatsWanted()
{
    if (Config::Instance()->DlssNrShowStats.value_or_default())
        return true;

    if (DlssNr::SecondsSinceCompareSwitch() < 4.0)
        return true;

    return DlssNr::GetLiveStats().benchmark;
}

static bool AutoLineWanted()
{
    const Config* config = Config::Instance();
    // Not under the menu, which says the same.
    return config->DlssNrStatusLine.value_or_default() && config->DlssNrEnabled.value_or_default() && (!g_menuOpen || PadMenu::Aside()) &&
           DlssNr::GetAutoStatus().frames.valid;
}

// Over the game: of the same size on every screen, and to be read from a sofa.
static float OverlayText(const ImGuiViewport* vp) { return std::max(vp->WorkSize.y * 0.018f, 14.0f); }

static void DrawAutoLine(float alpha, bool belowStats)
{
    const DlssNr::AutoStatus now = DlssNr::GetAutoStatus();
    const ImGuiViewport* vp = ImGui::GetMainViewport();

    if (Panel::Begin("DlssNrAutoLine", belowStats ? 0.05f : 0.008f, 0.96f, OverlayText(vp), true, std::max(alpha, 0.6f)))
    {
        // Counted over the last frames, to the nearest twentieth.
        ImGui::Text("%s x%g  |  %.0f fps", now.active ? "Auto:" : "DLSS 5:", round(now.frames.pace * 20.0) / 20.0,
                    now.frames.fps);

        if (now.passes > 0)
        {
            ImGui::SameLine();
            ImGui::TextUnformatted(std::format(" |  {}", PassesText(now.passes)).c_str());
        }

        if (now.works > 0)
        {
            ImGui::SameLine();
            ImGui::Text(" |  size %d%%", now.works);
        }

        if (now.load >= 0.0)
        {
            ImGui::SameLine();
            ImGui::Text(" |  GPU %.0f%%", now.load);
        }

        if (now.memory.totalGb > 0.0)
        {
            ImGui::SameLine();

            if (now.memory.Short() || now.memory.Full())
                ImGui::TextColored(Panel::Tone(Panel::kOrange), " |  VRAM %.1f / %.1f GB", now.memory.usedGb, now.memory.totalGb);
            else
                ImGui::Text(" |  VRAM %.1f / %.1f GB", now.memory.usedGb, now.memory.totalGb);
        }

        ImGui::SameLine();
        const ImVec4 colours[3] = { Panel::Tone(Panel::kGreen), Panel::Tone(ImVec4(0.9f, 0.9f, 0.5f, 1.0f)), Panel::Tone(Panel::kOrange) };
        ImGui::TextColored(colours[std::clamp(std::max(now.frames.uneven, now.load >= 98.0 ? 1 : 0), 0, 2)], " |  %s", EvennessText(now.frames, now.load).c_str());

        if (const auto costs = DlssNr::GetCosts(); costs.valid && costs.TooLong())
        {
            ImGui::SameLine();
            ImGui::TextColored(colours[2], " |  longest %.0f of %.1f ms", costs.game + costs.longest, costs.budget);
        }

        if (double draws = 0.0, wanted = 0.0; FrameGenStarved(draws, wanted))
        {
            ImGui::SameLine();
            ImGui::TextColored(colours[2], " |  too heavy for frame generation");
        }

        if (now.memory.Short())
        {
            ImGui::SameLine();
            ImGui::TextColored(colours[2], " |  VRAM too short");
        }

    }

    Panel::End();
}

// The countdown of a recording, once the menu is closed, and how it went. Drawn after the recording took the frame.
static bool CountdownWanted()
{
    if (ImGui::GetTime() < std::max(g_backUntil, g_tutor.doneUntil))
        return true;

    const auto now = DlssNr::GetRecordingStatus();
    const auto smooth = DlssNr::GetSmoothStatus();
    const auto film = DlssNr::GetFilmStatus();
    const auto costs = DlssNr::GetCosts();

    if (costs.measuring || costs.changeNew || costs.saidNew || FGBench::Countdown() >= 0)
        return true;

    return now.wait > 0.0 || now.running || now.justSaid || smooth.waiting || smooth.justStarted || smooth.justSaid ||
           film.waiting || film.filming || film.saving || film.justSaid;
}

std::string ReportNow() { return ReportText(Config::Instance()); }

void MeasureSmoothnessNow(Config* config)
{
    if (SmoothRunning())
        StopSmooth();
    else
        StartSmooth(3.0, std::clamp(config->DlssNrSmoothMinutes.value_or_default(), 1, 30), ReportText(config));
}

void RecordReferenceNow(Config* config) { StartRecording(0.0, ReportText(config), 0u, false, true); }

static void DrawCountdown()
{
    if (Panel::Begin("DlssNrCountdown", 0.1f, 0.7f, PanelText(), false, 0.88f))
    {
        const auto now = DlssNr::GetRecordingStatus();

        const auto smooth = DlssNr::GetSmoothStatus();

        const auto film = DlssNr::GetFilmStatus();
        const auto costs = DlssNr::GetCosts();

        if (ImGui::GetTime() < g_backUntil && !costs.measuring)
        {
            Panel::Words(Lang::T("All is set: enjoy your game!"), 1.25f, Panel::kGreen, true);
            Panel::Words(("DLSS 5: " + costs.chosen).c_str(), 1.0f, Panel::kWhite);
            Panel::Small(costs.verdict.c_str(), Panel::kSoft);

            if (g_tutor.styleAt < 0.0)
                Panel::Small(Lang::T("Colours and light can be chosen too, if you like: in the menu, tab DLSS 5 Style."));
        }
        else if (ImGui::GetTime() < g_tutor.doneUntil && !costs.measuring)
        {
            Panel::Words(Lang::T("All is done: enjoy your game!"), 1.25f, Panel::kGreen, true);
            Panel::Plain(Lang::T("Whatever you want to change later is in the menu."));
        }
        else if (const int bench = FGBench::Countdown(); bench >= 0)
            ImGui::Text("Frame generation is measured in %d: then turn the view, left and right", bench);
        else if (costs.measuring)
        {
            char text[96];
            Panel::Words(Lang::T("Stand still"), 1.25f, Panel::kGreen, true);
            ImGui::SameLine(0.0f, Panel::g.unit);
            snprintf(text, sizeof(text), Lang::T("Step %d of %d"), costs.step, costs.steps);
            Panel::Words(text, 1.25f, Panel::kSoft);
            Panel::Bar(costs.steps > 0 ? std::clamp((float) costs.step / (float) costs.steps, 0.0f, 1.0f) : 0.0f, 24.0f);
            Panel::Small(costs.doing.c_str(), Panel::kSoft);
        }
        else if (film.filming)
            ImGui::Text("Filming %.1f s", film.seconds);
        else if (film.waiting)
            ImGui::TextUnformatted("About to film...");
        else if (film.saving)
            ImGui::TextUnformatted("Saving the film...");
        else if (film.justSaid)
            ImGui::TextUnformatted(film.said.c_str());
        else if (smooth.waiting)
            ImGui::Text("Measuring in %.0f", ceil(smooth.seconds));
        else if (smooth.justStarted)
            ImGui::TextUnformatted("Measuring: play as usual");
        else if (smooth.justSaid)
            ImGui::TextUnformatted(smooth.said.c_str());
        else if (now.running)
            ImGui::Text("Recording... keep playing");
        else if (now.forMotion)
            ImGui::Text("Turn the view");
        else if (now.wait > 0.0)
            ImGui::Text("Recording in %.0f", ceil(now.wait));
        else if (now.justSaid)
            ImGui::TextUnformatted(now.said.c_str());
        else if (costs.saidNew)
            ImGui::TextUnformatted(costs.said.c_str());
        else
            ImGui::TextUnformatted(costs.change.c_str());

    }

    Panel::End();
}

// ---- What will never run -------------------------------------------------------------------------------------------------
// Said large and once for the same settings, for some seconds: who knows it sees it anyway, who does not would look for the fault
// elsewhere.

struct TooMuch
{
    std::string key, title, why, what;
    double since = -1.0, until = -1.0, next = 0.0;
    double least = 0.0; // ms a frame of the game alone, the least that was seen
    bool said = false;
};

static TooMuch g_tooMuch;

static void TooMuchTick()
{
    auto& t = g_tooMuch;
    const double now = ImGui::GetTime();

    if (now < t.next)
        return;

    t.next = now + 0.5;
    Config* config = Config::Instance();
    const auto status = GetAutoStatus();
    const auto& c = Costs();

    // Nor over the menu, nor at who has not been asked yet what he wants.
    if (g_menuOpen || (config->MenuTutorial.value_or_default() && TutorStep() == 0) || c.measuring || LabLooking() || !c.valid || !status.frames.valid || c.width == 0)
    {
        t.since = -1.0;
        return;
    }

    const int passes = std::clamp((int) config->DlssNrPasses.value_or_default(), 1, 3), size = (int) lroundf(config->DlssNrWorkingScale.value_or_default() * 100.0f);
    const std::string key = std::format("{}x{} {} {} {} {}", c.width, c.height, passes, size, config->DlssNrFirstPassSmall.value_or_default(),
                                        config->DlssNrPeriphery.value_or_default());

    if (key != t.key)
        t = { .least = t.least }, t.key = key, t.next = now + 0.5;

    if (t.said || HeavyHad(HeavySet(config)))
        return;

    if (c.game > 1.0)
        t.least = t.least > 0.0 ? std::min(t.least, (double) c.game) : c.game;

    // Where nothing was asked for, thirty a second is the least.
    const double fps = config->DlssNrCalibrateScreenFps.value_or_default() > 0 ? DrawnWanted(config) : 30.0;
    // What it costs is of a frame, on average: all the passes once are as many times that as there are frames to a turn.
    const float pace = config->DlssNrPace.value_or_default();
    const int turn = !config->DlssNrCacheEnabled.value_or_default() ? 1 : std::clamp((int) lroundf(pace > 1.0f ? pace : (float) config->DlssNrCacheInterval.value_or_default()), 1, 16);
    DlssNrFits::Asked asked;
    asked.game = c.game, asked.run = c.mean * turn, asked.passes = passes, asked.size = std::clamp(size, 25, 100), asked.frame = 1000.0 / fps;
    const auto answer = DlssNrFits::Look(asked);
    const bool memory = status.memory.Short() && status.frames.fps < fps * 0.7;
    // It was not reckoned but seen: slow it is.
    const bool work = !memory && !answer.fits && status.frames.fps < fps * 0.95;

    if (!memory && !work)
    {
        t.since = -1.0;
        return;
    }

    if (t.since < 0.0)
        t.since = now;

    // The game itself takes far longer than it did a while ago: the whole card is slow, most often for some seconds only -- after the
    // style guide in Silent Hill 2 it was. That is no reason to say never.
    const bool passing = c.game > 0.0 && t.least > 0.0 && c.game > t.least * 1.5 + 1.0;

    if (now - t.since < (passing ? 45.0 : 6.0))
        return;

    char text[256];
    t.said = true;
    t.until = now + 10.0;

    if (memory)
    {
        t.title = Lang::T("Not enough video memory for this.");

        if (status.memory.Over() > 0.05)
            snprintf(text, sizeof(text), Lang::T("At least %.1f GB are missing: the game takes %.1f, and %.1f are there for it."), status.memory.Over(), status.memory.taken,
                     status.memory.given);
        else
            snprintf(text, sizeof(text), Lang::T("%.1f of %.1f GB are taken, and Windows keeps moving things in and out."), status.memory.usedGb, status.memory.totalGb);

        t.why = text;
        t.what = Lang::T(passes > 1 ? "Lower the game's resolution or its textures, or use fewer passes." : "Lower the game's resolution or its textures.");
    }
    else
    {
        t.title = Lang::T("This will never run on this graphics card.");
        snprintf(text, sizeof(text), Lang::T("%.0f ms a frame at the very best, even at Speed x8, and %.0f are there for %.0f frames a second."), answer.best, asked.frame, fps);
        t.why = text;

        if (answer.size > 0)
            snprintf(text, sizeof(text), Lang::T("DLSS 5 at %d%% would fit. Or lower the game's resolution."), answer.size), t.what = text;
        else
            t.what = Lang::T("Lower the game's resolution.");
    }

    LOG_INFO("DLSS-NR: said \"{}\" {} {} ({}; {:.1f} fps, game {:.1f} ms, passes {:.1f} ms, video memory {:.1f} of {:.1f} GB)", t.title, t.why, t.what, key,
             status.frames.fps, c.game, asked.run, status.memory.usedGb, status.memory.totalGb);
}

static void DrawTooMuch()
{
    const auto& t = g_tooMuch;

    if (Panel::Begin("DlssNrTooMuch", 0.12f, 0.6f, PanelText()))
    {
        Panel::Words(t.title.c_str(), 1.45f, ImVec4(1.0f, 0.42f, 0.36f, 1.0f), true);
        Panel::Plain(t.why.c_str());
        Panel::Words(t.what.c_str(), 1.0f, Panel::kWhite);
    }

    Panel::End();
}

static bool TooMuchWanted() { return ImGui::GetTime() < g_tooMuch.until && !LabLooking() && !g_menuOpen; }

// The time of the menu stands still where nothing is drawn, and the tutorial waits by it.
static bool TutorWaits()
{
    const auto config = Config::Instance();
    return config->MenuTutorial.value_or_default() && ((!g_tutor.asked && TutorStep() == 0) || g_tutor.styleAt > 0.0) && UpscalerInstances::Primary() != nullptr &&
           (config->DlssNrEnabled.value_or_default() || ModelThere());
}

bool OverlayWanted() { return LabLooking() || TutorWaits() || TooMuchWanted() || OutlineWanted() || StatsWanted() || AutoLineWanted() || CountdownWanted(); }

void RenderOverlay(float alpha)
{
    if (g_labWaits)
        return;

    if (TutorAsks())
    {
        DrawTutor();
        return;
    }

    // Nothing else on the pictures one is to choose from.
    if (StylingOn())
    {
        DrawStyling();
        return;
    }

    if (g_choosing.at != Choosing::At::Off)
    {
        DrawChoosing();
        return;
    }

    if (OutlineWanted())
        DrawDetailMap(Config::Instance());

    if (AutoLineWanted())
        DrawAutoLine(alpha, StatsWanted());

    if (CountdownWanted())
        DrawCountdown();

    if (TooMuchWanted())
        DrawTooMuch();

    if (g_labAt >= 0)
        DrawLabLabel();

    if (!StatsWanted())
        return;

    const auto live = DlssNr::GetLiveStats();
    const int key = Config::Instance()->DlssNrCompareKey.value_or_default();

    char keyName[32] = "";

    if (key >= VK_F1 && key <= VK_F24)
        snprintf(keyName, sizeof(keyName), "F%d", key - VK_F1 + 1);
    else if (key > 0)
        snprintf(keyName, sizeof(keyName), Lang::T("key %d"), key);

    const ImVec4 tint = live.benchmark                                        ? ImVec4(0.45f, 0.7f, 1.0f, 1.0f)
                        : !live.enabled                                       ? ImVec4(0.7f, 0.7f, 0.7f, 1.0f)
                        : live.compare == DlssNr::CompareMode::Vanilla       ? ImVec4(0.95f, 0.6f, 0.3f, 1.0f)
                                                                              : ImVec4(0.4f, 0.9f, 0.5f, 1.0f);

    const ImGuiViewport* vp = ImGui::GetMainViewport();

    if (Panel::Begin("DlssNrLive", 0.008f, 0.96f, OverlayText(vp), true, std::max(alpha, 0.6f)))
    {
        if (live.benchmark)
            ImGui::TextColored(Panel::Tone(tint), "DLSS 5 benchmark - %s - stand still", Lang::T(live.mode));
        else
            ImGui::TextColored(Panel::Tone(tint), "DLSS 5: %s", Lang::T(live.enabled ? live.mode : "Off"));

        ImGui::SameLine();
        ImGui::Text(" |  %.1f fps rendered", live.renderedFps);

        if (live.enabled)
        {
            ImGui::SameLine();
            ImGui::Text(" |  pass %.2f ms", live.nrMs);
        }

        if (!live.benchmark && keyName[0] != 0)
        {
            ImGui::SameLine();
            ImGui::TextDisabled(" |  %s: switch", keyName);
        }

        // The edit cache, with ShowStats: its cadence, what it rejects, and the GPU time of each of its
        // own passes (measured only while this line is shown).
        if (live.enabled && live.cache && Config::Instance()->DlssNrShowStats.value_or_default())
        {
            const auto cs = DlssNr::GetCacheStatus();

            if (cs.historyValid)
            {
                ImGui::TextDisabled("Cache: model every %u frames  |  camera %.1f px/f  |  rejected %.1f%% depth, %.1f%% fingerprint",
                                    cs.intervalNow, cs.speed, 100.0f * cs.lastRejected, 100.0f * cs.printRejected);

                if (cs.costRefresh > 0.0 && cs.costCached > 0.0)
                    ImGui::TextDisabled("Pass: %.2f ms with the model, %.2f ms without%s", cs.costRefresh, cs.costCached,
                                        cs.budgetFloor > 0
                                            ? std::format("  |  budget allows every {} frames or more", cs.budgetFloor).c_str()
                                            : "");

                char line[256] = "";
                int used = 0;
                double total = 0.0;

                for (int i = 0; i < DlssNr::CacheStatus::kStages && used < (int) sizeof(line) - 32; ++i)
                {
                    if (cs.stageMs[i] < 0.0)
                        continue;

                    used += snprintf(line + used, sizeof(line) - used, "%s%s %.3f", used > 0 ? "  " : "",
                                     cs.stageName[i], cs.stageMs[i]);

                    // The capture runs only on the frames the model runs; the rest make a frame without it.
                    if (i != DlssNr::CacheStatus::kStages - 1)
                        total += cs.stageMs[i];
                }

                if (used > 0)
                    ImGui::TextDisabled("GPU ms: %s  |  frame without the model %.3f", line, total);

                if (cs.asyncOn)
                    ImGui::TextDisabled("Model in the background: %.2f ms on its own queue, lands 2 frames later (%llu so far)",
                                        cs.asyncModelMs, cs.asyncLanded);

                // The pulse probe: how much the edit's regional light moves on the frame the model runs against the
                // others (the light pulsing at long intervals is the first above the rest).
                if (cs.pulsePhases > 1)
                {
                    float others = 0.0f;
                    int n = 0;

                    for (unsigned int i = 1; i < cs.pulsePhases; ++i)
                    {
                        if (cs.pulseStep[i] >= 0.0f)
                        {
                            others += cs.pulseStep[i];
                            ++n;
                        }
                    }

                    if (n > 0 && cs.pulseStep[0] >= 0.0f)
                        ImGui::TextDisabled("Light steadiness: %.4f stop on the model's frame, %.4f on the others (%.2fx)",
                                            cs.pulseStep[0], others / n, cs.pulseStep[0] / std::max(others / n, 1e-6f));
                }
            }
        }

    }

    Panel::End();
}

} // namespace DlssNr

