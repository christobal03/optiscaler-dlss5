#include "pch.h"
#include "FGChoice.h"

#include <Config.h>
#include <State.h>
#include <Util.h>
#include <menu/Language.h>
#include <dlssnr/DlssNrFeature_Dx12.h>
#include <proxies/FfxApi_Proxy.h>
#include <proxies/XeFG_Proxy.h>

#include <imgui/imgui.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <vector>

namespace
{
struct Way
{
    FGInput input = FGInput::NoFG;
    FGOutput output = FGOutput::NoFG;
    bool hudfix = false;
};

enum class Stage : int
{
    None,
    Asked,   // put on, for the next start
    Started, // the game has been started with it
    Works,
    NothingLeft
};

struct Choice
{
    Stage stage = Stage::None;
    int at = 0;     // which of the ways
    int starts = 0; // of this one, before its frames were seen
    int before[4] = { -1, -1, -1, -1 }; // the settings it began with: input, output, HUD fix, on; -1 not set
    std::vector<Way> ways;
};

constexpr double kFrames = 12.0, kGiveUp = 90.0; // seconds
constexpr int kStarts = 2;

std::mutex g_mutex;
Choice g_choice;
double g_seen = 0.0, g_waited = 0.0;
std::chrono::steady_clock::time_point g_last {};

std::filesystem::path File() { return Util::DllPath().remove_filename() / L"dlssnr-framegen.txt"; }

void Write()
{
    std::error_code error;

    if (g_choice.stage == Stage::None)
    {
        std::filesystem::remove(File(), error);
        return;
    }

    std::ofstream out(File(), std::ios::trunc);
    out << 1 << ' ' << (int) g_choice.stage << ' ' << g_choice.at << ' ' << g_choice.starts;

    for (int b : g_choice.before)
        out << ' ' << b;

    out << ' ' << g_choice.ways.size();

    for (const Way& w : g_choice.ways)
        out << ' ' << (int) w.input << ' ' << (int) w.output << ' ' << (int) w.hudfix;

    out << '\n';
}

bool Read()
{
    std::ifstream in(File());
    int version = 0, stage = 0;
    size_t count = 0;
    Choice c;

    if (!(in >> version >> stage >> c.at >> c.starts) || version != 1)
        return false;

    for (int& b : c.before)
        in >> b;

    if (!(in >> count) || count == 0 || count > 8 || stage < 1 || stage > (int) Stage::NothingLeft)
        return false;

    for (size_t i = 0; i < count; ++i)
    {
        int input = 0, output = 0, hudfix = 0;

        if (!(in >> input >> output >> hudfix))
            return false;

        // Only what Begin puts there.
        if (input != (int) FGInput::Upscaler || (output != (int) FGOutput::FSRFG && output != (int) FGOutput::XeFG))
            return false;

        c.ways.push_back({ (FGInput) input, (FGOutput) output, hudfix != 0 });
    }

    if (c.at < 0 || c.at >= (int) c.ways.size())
        return false;

    c.stage = (Stage) stage;
    g_choice = c;
    return true;
}

void Apply(Config* config)
{
    const Way& w = g_choice.ways[g_choice.at];
    config->FGInput = w.input;
    config->FGOutput = w.output;
    config->FGHUDFix = w.hudfix;
    config->FGEnabled = true;
}

void Restore(Config* config)
{
    const auto& b = g_choice.before;

    if (b[0] >= 0) config->FGInput = (FGInput) b[0];
    else config->FGInput.reset();

    if (b[1] >= 0) config->FGOutput = (FGOutput) b[1];
    else config->FGOutput.reset();

    if (b[2] >= 0) config->FGHUDFix = b[2] != 0;
    else config->FGHUDFix.reset();

    if (b[3] >= 0) config->FGEnabled = b[3] != 0;
    else config->FGEnabled.reset();
}

// The next way, for the next start; the settings from before when there is none.
void Next(Config* config)
{
    g_choice.starts = 0;

    if (g_choice.at + 1 < (int) g_choice.ways.size())
    {
        ++g_choice.at;
        g_choice.stage = Stage::Asked;
        Apply(config);
    }
    else
    {
        g_choice.stage = Stage::NothingLeft;
        Restore(config);
    }
}

const char* Name(const Way& w)
{
    if (w.output == FGOutput::XeFG)
        return w.hudfix ? "XeFG, with the interface kept apart" : "XeFG";

    return w.hudfix ? "FSR FG, with the interface kept apart" : "FSR FG";
}

bool Running()
{
    auto* fg = State::Instance().currentFG;
    return fg != nullptr && fg->IsActive() && !fg->IsPaused();
}

// The version of FSR's that is loaded; empty when it is not at work.
std::string FsrVersion()
{
    const auto& state = State::Instance();

    if (state.activeFgOutput != FGOutput::FSRFG || state.currentFG == nullptr || state.ffxFGVersionNames.empty())
        return "";

    const int at = std::clamp(Config::Instance()->FfxFGIndex.value_or_default(), 0, (int) state.ffxFGVersionNames.size() - 1);
    const char* name = state.ffxFGVersionNames[(size_t) at];
    return name != nullptr ? name : "";
}

// What is worth knowing of the one at work, whichever it is.
void Health()
{
    const ImVec4 orange(1.0f, 0.75f, 0.3f, 1.0f);

    if (const std::string version = FsrVersion(); !version.empty())
    {
        int a = 0, b = 0, c = 0;
        const bool read = sscanf_s(version.c_str(), "%d.%d.%d", &a, &b, &c) == 3;
        ImGui::Text("FSR frame generation, version %s", version.c_str());

        // The numbers began again at 3.1: 1.1 is the one of FSR 3.1.0 to 3.1.3.
        if (read && (a < 3 || (a == 3 && b == 1 && c < 4)))
        {
            ImGui::PushStyleColor(ImGuiCol_Text, orange);
            ImGui::TextWrapped("This is an old one, most likely the game's own. Put the three amd_fidelityfx files of OptiScaler (loader, framegeneration, upscaler) beside"
                               " it: what moves is cleaner with them.");
            ImGui::PopStyleColor();
        }
    }

    if (double draws = 0.0, wanted = 0.0; DlssNr::FrameGenStarved(draws, wanted))
    {
        ImGui::PushStyleColor(ImGuiCol_Text, orange);
        ImGui::TextWrapped(Lang::T("The GPU is full: the game draws %.0f frames and frame generation needs %.0f. The screen repeats some, and what moves trembles."
                                   " Calibrate here, or lower the game's settings."), draws, wanted);
        ImGui::PopStyleColor();
    }
}

void Begin(Config* config)
{
    auto& state = State::Instance();
    Choice c;
    auto keep = [](auto& option) { const auto v = option.value_for_config(); return v.has_value() ? (int) v.value() : -1; };
    c.before[0] = keep(config->FGInput), c.before[1] = keep(config->FGOutput);
    c.before[2] = keep(config->FGHUDFix), c.before[3] = keep(config->FGEnabled);

    // Beside OptiScaler, or in the folder it has for the others.
    auto there = [folder = Util::DllPath().remove_filename(), main = std::filesystem::path(config->MainDllPath.value_or(L""))](const wchar_t* name)
    {
        std::error_code error;
        return std::filesystem::exists(folder / name, error) || (!main.empty() && std::filesystem::exists(main / name, error));
    };
    const bool fsr = FfxApiProxy::IsFGReady(false) || there(L"amd_fidelityfx_dx12.dll") || there(L"amd_fidelityfx_framegeneration_dx12.dll");
    const bool xefg = XeFGProxy::Module() != nullptr || there(L"libxess_fg.dll");

    // The lighter one first. The interface kept apart first: without it, it trembles.
    auto add = [&](FGOutput output, bool hudfix)
    {
        // What runs now is not tried again.
        if (state.activeFgInput == FGInput::Upscaler && state.activeFgOutput == output && Running() && config->FGHUDFix.value_or_default() == hudfix)
            return;

        c.ways.push_back({ FGInput::Upscaler, output, hudfix });
    };

    if (fsr)
        add(FGOutput::FSRFG, true);

    if (xefg)
        add(FGOutput::XeFG, true);

    if (fsr)
        add(FGOutput::FSRFG, false);

    if (c.ways.empty())
        return;

    c.stage = Stage::Asked;
    g_choice = c;
    Apply(config);
    Write();
    config->SaveIni();
}
} // namespace

namespace FGChoice
{
void AtStart(Config* config)
{
    std::lock_guard<std::mutex> lock(g_mutex);

    try
    {
        if (!Read())
            return;

        if (g_choice.stage == Stage::Asked)
        {
            g_choice.stage = Stage::Started;
            g_choice.starts = 1;
            Apply(config);
        }
        else if (g_choice.stage == Stage::Started)
        {
            // It has been started before, and closed without its frames having been seen.
            if (++g_choice.starts > kStarts)
            {
                LOG_WARN("Frame generation: \"{}\" given up after {} starts", Name(g_choice.ways[g_choice.at]), kStarts);
                Next(config);

                if (g_choice.stage == Stage::Asked)
                    g_choice.stage = Stage::Started, g_choice.starts = 1;
            }
            else
                Apply(config);
        }
        else
            return;

        // Before the game goes on: if it closes by itself, this is what says so.
        Write();
        LOG_INFO("Frame generation: trying \"{}\", start {}", Name(g_choice.ways[g_choice.at]), g_choice.starts);
    }
    catch (...)
    {
    }
}

void Tick(Config* config, bool menuOpen)
{
    std::lock_guard<std::mutex> lock(g_mutex);

    if (g_choice.stage != Stage::Started)
        return;

    const auto now = std::chrono::steady_clock::now();
    const double span = std::min(std::chrono::duration<double>(now - g_last).count(), 0.25);
    g_last = now;
    auto& state = State::Instance();

    // Nothing to wait for in the menus of the game, before there is a picture to work on.
    if (state.currentFeature == nullptr || !state.currentFeature->IsInited() || state.currentFeature->IsFrozen())
        return;

    if (Running())
        g_seen += span;
    else if (!menuOpen)
        g_waited += span;

    if (g_seen >= kFrames)
    {
        g_choice.stage = Stage::Works;
        LOG_INFO("Frame generation: \"{}\" works", Name(g_choice.ways[g_choice.at]));
    }
    else if (g_waited >= kGiveUp)
    {
        LOG_WARN("Frame generation: \"{}\" made no frames", Name(g_choice.ways[g_choice.at]));
        Next(config);
    }
    else
        return;

    g_seen = g_waited = 0.0;
    Write();
    config->SaveIni();
}

static void DrawChoice(Config* config);

void Draw(Config* config)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    DrawChoice(config);
    Health();
}

static void DrawChoice(Config* config)
{
    auto& state = State::Instance();
    const ImVec4 green(0.35f, 0.95f, 0.45f, 1.0f), orange(1.0f, 0.75f, 0.3f, 1.0f);

    auto change = [&](auto&& what)
    {
        what();
        Write();
        config->SaveIni();
    };

    if (g_choice.stage == Stage::Asked)
    {
        ImGui::TextColored(orange, Lang::T("Next: %s. Close the game and start it again."), Lang::T(Name(g_choice.ways[g_choice.at])));
        ImGui::TextWrapped("Then play for a minute with this menu closed, and come back here. If the game closes by itself, just start it again.");

        if (ImGui::Button("Cancel##fgchoice"))
            change([&] { Restore(config); g_choice = {}; });

        return;
    }

    if (g_choice.stage == Stage::Started)
    {
        ImGui::TextColored(orange, Lang::T("Trying: %s"), Lang::T(Name(g_choice.ways[g_choice.at])));
        ImGui::TextWrapped("%s", Lang::T(Running() ? "Its frames are coming: a few more seconds." : "Play for a minute with this menu closed, then come back here."));

        if (ImGui::Button("Cancel##fgchoice"))
            change([&] { Restore(config); g_choice = {}; });

        return;
    }

    if (g_choice.stage == Stage::Works)
    {
        ImGui::TextColored(green, Lang::T("At work: %s"), Lang::T(Name(g_choice.ways[g_choice.at])));
        ImGui::TextWrapped("Turn the view and look at the interface and at the edges of people. If they tremble, try the next one.");

        if (ImGui::Button("Keep it"))
            change([&] { g_choice = {}; });

        if (g_choice.at + 1 < (int) g_choice.ways.size())
        {
            ImGui::SameLine();

            if (ImGui::Button("Try the next one"))
                change([&] { Next(config); });
        }

        ImGui::SameLine();

        if (ImGui::Button("Back to before"))
            change([&] { Restore(config); g_choice = {}; });

        return;
    }

    if (g_choice.stage == Stage::NothingLeft)
    {
        ImGui::TextColored(orange, "None of them made frames here. Your settings from before are back: start the game again.");

        if (ImGui::Button("All right"))
            change([&] { g_choice = {}; });

        return;
    }

    if (state.swapchainApi != API::DX12)
    {
        ImGui::TextWrapped("For Direct3D 12 games only.");
        return;
    }

    // Its own knows the interface of the game, and what moves in it.
    const bool games = state.FfxGameFg() || (state.dlssgDetectedInterpolationCount > 0 && !Running());

    if (games)
    {
        ImGui::TextColored(green, "The game's own frame generation is on: nothing to change.");
        return;
    }

    const bool own = state.activeFgInput != FGInput::NoFG && state.activeFgInput != FGInput::Upscaler;

    if (own)
    {
        if (Running())
            ImGui::TextColored(green, "At work, from the game's own frame generation: nothing to change.");
        else
            ImGui::TextWrapped("Turn frame generation on in the game's settings: OptiScaler then takes it over.");

        return;
    }

    if (state.ffxGameFgSeen || state.dlssgGameNative)
        ImGui::TextWrapped("This game has its own frame generation. Turn it on in the game's settings first: it knows the game's interface.");
    else
        ImGui::TextWrapped("If the game's settings have frame generation, turn it on there. If not, or if it cannot be chosen, this finds one that works.");

    if (Running())
        ImGui::TextColored(green, "At work now: %s", std::string(state.currentFG->Name()).c_str());

    if (ImGui::Button(Running() ? "Try another one" : "Find one for this game"))
        Begin(config);

    ImGui::SameLine();
    ImGui::TextDisabled("(?)");

    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("%s", Lang::T("One try per start of the game: FSR FG, then XeFG, which is heavier and often cleaner on the interface.\nOne that makes no"
                                        " frames, or closes the game twice, is left out by itself.\nThe settings are saved at every step."));
}
} // namespace FGChoice
