#include "pch.h"
#include "FGChoice.h"

#include <Config.h>
#include <State.h>
#include <upscalers/UpscalerInstances.h>
#include <Util.h>
#include <menu/Language.h>
#include <dlssnr/DlssNrFeature_Dx12.h>
#include <proxies/FfxApi_Proxy.h>
#include <proxies/XeFG_Proxy.h>

#include <menu/PadMenu.h>
#include <imgui/imgui.h>

#include <algorithm>
#include <atomic>
#include <thread>
#include <chrono>
#include <cmath>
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

    // From what the game's own frame generation hands over, instead of what the upscaler gets.
    bool Taken() const { return input == FGInput::FSRFG; }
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
    // The settings it began with: input, output, HUD fix, on, the limit in thousandths of a frame, V-Sync; -1 not set.
    int before[6] = { -1, -1, -1, -1, -1, -1 };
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
    out << 2 << ' ' << (int) g_choice.stage << ' ' << g_choice.at << ' ' << g_choice.starts;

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

    if (!(in >> version >> stage >> c.at >> c.starts) || (version != 1 && version != 2))
        return false;

    for (int i = 0; i < (version == 1 ? 4 : 6); ++i)
        in >> c.before[i];

    if (!(in >> count) || count == 0 || count > 8 || stage < 1 || stage > (int) Stage::NothingLeft)
        return false;

    for (size_t i = 0; i < count; ++i)
    {
        int input = 0, output = 0, hudfix = 0;

        if (!(in >> input >> output >> hudfix))
            return false;

        // Only what Begin puts there.
        if ((input != (int) FGInput::Upscaler && input != (int) FGInput::FSRFG) || (output != (int) FGOutput::FSRFG && output != (int) FGOutput::XeFG))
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

    // The screen's own rate, held: with frame generation the game then draws half of it, evenly, and no more than it can.
    if (w.Taken())
    {
        config->ForceVsync = true;

        if (const double refresh = DlssNr::ScreenRate(); refresh >= 40.0 && config->FramerateLimit.value_or_default() <= 0.0f)
            config->FramerateLimit = (float) std::round(refresh);
    }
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

    if (!g_choice.ways.empty() && g_choice.ways.front().Taken())
    {
        if (b[4] >= 0) config->FramerateLimit = (float) b[4] * 0.001f;
        else config->FramerateLimit.reset();

        if (b[5] >= 0) config->ForceVsync = b[5] != 0;
        else config->ForceVsync.reset();
    }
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
    if (w.Taken())
        return w.output == FGOutput::XeFG ? "XeFG, in the place of the game's own" : "FSR FG, in the place of the game's own";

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

    // One line, always there while frames are made: one that came and went would push what is below.
    if (!Running())
        return;

    double draws = 0.0, wanted = 0.0;

    if (!DlssNr::FrameGenStarved(draws, wanted))
        ImGui::TextDisabled("The game draws enough frames for it.");
    else
    {
        ImGui::TextColored(orange, "The GPU is full: the screen repeats frames. (?)");

        if (ImGui::IsItemHovered())
            ImGui::SetTooltip(Lang::T("The game draws %.0f frames and frame generation needs %.0f. What moves trembles.\nCalibrate here, or lower the game's settings."),
                              draws, wanted);
    }
}

// Beside OptiScaler, or in the folder it has for the others.
bool There(const wchar_t* name)
{
    std::error_code error;
    const auto folder = Util::DllPath().remove_filename();
    const std::filesystem::path main = std::filesystem::path(Config::Instance()->MainDllPath.value_or(L""));
    return std::filesystem::exists(folder / name, error) || (!main.empty() && std::filesystem::exists(main / name, error));
}

// The first name of AMD's was the whole of it, and is now the one that loads the others.
bool FsrFile()
{
    auto whole = [](const std::filesystem::path& folder)
    {
        std::error_code error;
        const auto size = std::filesystem::file_size(folder / L"amd_fidelityfx_dx12.dll", error);
        return !error && size > 1048576;
    };
    return FfxApiProxy::IsFGReady(false) || There(L"amd_fidelityfx_framegeneration_dx12.dll") || whole(Util::DllPath().remove_filename()) ||
           whole(std::filesystem::path(Config::Instance()->MainDllPath.value_or(L"")));
}

bool XeFGFile() { return XeFGProxy::Module() != nullptr || There(L"libxess_fg.dll"); }

// take: in the place of the game's own frame generation, from what that one is given.
void Begin(Config* config, bool take = false)
{
    auto& state = State::Instance();
    Choice c;
    auto keep = [](auto& option) { const auto v = option.value_for_config(); return v.has_value() ? (int) v.value() : -1; };
    c.before[0] = keep(config->FGInput), c.before[1] = keep(config->FGOutput);
    c.before[2] = keep(config->FGHUDFix), c.before[3] = keep(config->FGEnabled);
    c.before[5] = keep(config->ForceVsync);

    if (const auto v = config->FramerateLimit.value_for_config(); v.has_value())
        c.before[4] = (int) std::lround(v.value() * 1000.0f);

    const bool fsr = FsrFile();
    const bool xefg = XeFGFile();

    // The lighter one first. The interface kept apart first: without it, it trembles.
    auto add = [&](FGOutput output, bool hudfix)
    {
        // What runs now is not tried again.
        if (state.activeFgInput == FGInput::Upscaler && state.activeFgOutput == output && Running() && config->FGHUDFix.value_or_default() == hudfix)
            return;

        c.ways.push_back({ FGInput::Upscaler, output, hudfix });
    };

    if (take)
    {
        // The game keeps its interface apart by itself.
        if (fsr)
            c.ways.push_back({ FGInput::FSRFG, FGOutput::FSRFG, false });

        if (xefg)
            c.ways.push_back({ FGInput::FSRFG, FGOutput::XeFG, false });
    }

    if (fsr && !take)
        add(FGOutput::FSRFG, true);

    if (xefg && !take)
        add(FGOutput::XeFG, true);

    if (fsr && !take)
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

namespace
{
std::atomic<bool> g_dlssgFile = false, g_fsrFile = false, g_xefgFile = false;

void LookForFiles()
{
    try
    {
        namespace fs = std::filesystem;
        const fs::path ours = Util::DllPath().parent_path();
        fs::path main = fs::path(Config::Instance()->MainDllPath.value_or(L"")).lexically_normal();

        if (main == ours || !main.has_filename())
            main = main == ours ? fs::path() : main.parent_path();
        fs::path root = Util::ExePath().parent_path();

        // Game/Binaries/Win64, and beside Game the Engine that has the plugins; Bin/Win64.
        const std::wstring above = root.parent_path().filename().wstring();

        if (_wcsicmp(above.c_str(), L"Binaries") == 0)
            root = root.parent_path().parent_path().parent_path();
        else if (_wcsicmp(above.c_str(), L"Bin") == 0)
            root = root.parent_path();

        // Never a whole drive.
        if (!root.has_relative_path())
            root = Util::ExePath().parent_path();

        std::error_code error;
        int left = 40000;

        for (fs::recursive_directory_iterator at(root, fs::directory_options::skip_permission_denied, error), end; !error && at != end && left > 0;
             at.increment(error), --left)
        {
            if (at.depth() > 9)
                at.disable_recursion_pending();

            const std::wstring name = at->path().filename().wstring();

            // OptiScaler brings the same files, beside it and in folders of its own.
            if (at->is_directory(error))
            {
                std::wstring folder = name;
                std::ranges::transform(folder, folder.begin(), ::towlower);

                if (folder.contains(L"optiscaler") || folder == L"_storage_" || at->path() == main)
                    at.disable_recursion_pending();

                error.clear();
                continue;
            }

            const bool mine = at->path().parent_path() == ours;

            if (_wcsicmp(name.c_str(), L"nvngx_dlssg.dll") == 0 || _wcsicmp(name.c_str(), L"sl.dlss_g.dll") == 0)
                g_dlssgFile = g_dlssgFile || !mine || name[0] == L's' || name[0] == L'S';
            else if (!mine && _wcsicmp(name.c_str(), L"amd_fidelityfx_framegeneration_dx12.dll") == 0)
                g_fsrFile = true;
            else if (!mine && _wcsicmp(name.c_str(), L"libxess_fg.dll") == 0)
                g_xefgFile = true;
        }

        LOG_INFO("The game's own frame generation, by its files: DLSS {}, FSR {}, XeSS {}", g_dlssgFile.load(), g_fsrFile.load(), g_xefgFile.load());
    }
    catch (...)
    {
    }
}
} // namespace

namespace FGChoice
{
Own GameHas()
{
    static const bool looking = []
    {
        std::thread(LookForFiles).detach();
        return true;
    }();
    (void) looking;

    const auto& state = State::Instance();
    const auto input = state.activeFgInput;
    const bool running = Running();
    return { g_dlssgFile || state.dlssgGameNative || (running && (input == FGInput::DLSSG || input == FGInput::NvngxFG)),
             g_fsrFile || state.ffxGameFgOpen || (running && (input == FGInput::FSRFG || input == FGInput::FSRFG30)),
             g_xefgFile || (running && input == FGInput::XeFG) };
}

bool AtWork() { return Running(); }

// Asked every frame of the menu.
bool FsrThere()
{
    static const bool there = FsrFile();
    return there;
}

bool XeFGThere()
{
    static const bool there = XeFGFile();
    return there;
}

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
    if (const auto feature = UpscalerInstances::Primary(); feature == nullptr || !feature->IsInited() || feature->IsFrozen())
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

        if (g_choice.ways[g_choice.at].Taken() && !Running())
            ImGui::TextWrapped("Frame generation has to stay on in the game's own settings.");

        if (ImGui::Button("Cancel##fgchoice"))
            change([&] { Restore(config); g_choice = {}; });

        return;
    }

    if (g_choice.stage == Stage::Works)
    {
        ImGui::TextColored(green, Lang::T("At work: %s"), Lang::T(Name(g_choice.ways[g_choice.at])));

        if (g_choice.ways[g_choice.at].Taken())
            ImGui::TextWrapped("The frames are held at the rate of the screen, and the game draws half of them. Calibrate again: what is wanted has changed.");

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
    const bool games = state.FfxGameFg() || (state.DlssgDetectedInterpolationCount() > 0 && !Running());

    if (games)
    {
        ImGui::TextColored(green, "The game's own frame generation is on: nothing to change.");

        // FSR 3.1 and later: what it is given can be used by OptiScaler's.
        if (state.FfxGameFg() && state.ffxGameFgOpen && state.activeFgInput == FGInput::NoFG)
        {
            ImGui::TextWrapped("If it trembles, or if the game cannot be held at half the rate of the screen, OptiScaler's can make the frames in its place.");

            if (ImGui::Button("Take its place"))
                Begin(config, true);

            ImGui::SameLine();
            PadMenu::Mark("place");

            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("%s", Lang::T("Leave frame generation on in the game's settings. From the next start of the game on, OptiScaler makes the frames from what the game"
                                                " hands over,\nwith its own FSR, most often a newer one, and holds them at the rate of the screen with V-Sync."
                                                "\nWhen no frames come, or the game closes twice, everything is as before by itself. You can go back at any time."));
        }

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

    // Another one is chosen in the lists, and compared below: nothing to look for.
    if (Running())
    {
        ImGui::TextColored(green, "At work now: %s", std::string(state.currentFG->Name()).c_str());
        return;
    }

    if (state.ffxGameFgSeen || state.dlssgGameNative)
        ImGui::TextWrapped("This game has its own frame generation. Turn it on in the game's settings first: it knows the game's interface.");
    else
        ImGui::TextWrapped("If the game's settings have frame generation, turn it on there. If not, or if it cannot be chosen, this finds one that works.");

    if (ImGui::Button("Find one for this game"))
        Begin(config);

    ImGui::SameLine();
    PadMenu::Mark("find");

    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("%s", Lang::T("One try per start of the game: FSR FG, then XeFG, which is heavier and often cleaner on the interface.\nOne that makes no"
                                        " frames, or closes the game twice, is left out by itself.\nThe settings are saved at every step."));
}
} // namespace FGChoice
