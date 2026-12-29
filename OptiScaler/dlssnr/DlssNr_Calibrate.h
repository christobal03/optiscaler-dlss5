#pragma once

// Calibrate: which settings hold the frame rate that is wanted, with something in reserve, and change the picture the least.
//
// Every setting has been tried alone, against the same settings without it (DlssNr_Costs.h): what it saves, how far its picture
// is from DLSS 5 with nothing saved, how much fine detail it keeps. Together they are worked out here, for every combination,
// and the best one is then tried for real. Pure logic: nothing here knows the game, the GPU or the menu.

#include "DlssNr_Costs.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

// What is shown, in the language of the menu. DLSSNR_ALONE: for a test of this file by itself.
#ifdef DLSSNR_ALONE
#define DLSSNR_TR(text) text
#else
#include <menu/Language.h>
#define DLSSNR_TR(text) Lang::T(text)
#endif

namespace DlssNrCalibrate
{
using DlssNrCosts::What;

struct Goal
{
    int passes = 2;
    double fps = 60.0; // frames the game draws, before frame generation
    int maxPace = 8;
    double reserve = 0.08;
    double Budget() const { return 1000.0 / std::max(fps, 1.0); }
};

struct Set
{
    int passes = 2, pace = 4;
    int periphery = 0; // 0 off, 1 to 3 its modes
    int first = 0;     // 0 whole, 1 two thirds, 2 half
    int scale = 100;   // the model's resolution, percent
    bool cut = false;

    bool operator==(const Set& o) const
    {
        return passes == o.passes && pace == o.pace && periphery == o.periphery && first == o.first && scale == o.scale && cut == o.cut;
    }
};

// shown: for the menu, in its language.
inline std::string Words(const Set& s, bool shown = false)
{
    auto tr = [shown](const char* text) { return std::string(shown ? DLSSNR_TR(text) : text); };
    std::string t = tr("Speed x") + std::to_string(s.pace) + ", " + std::to_string(s.passes) + tr(s.passes > 1 ? " passes" : " pass");

    if (s.cut)
        t += tr(" cut in two");

    if (s.first > 0)
        t += tr(s.first == 1 ? ", first pass at two thirds" : ", first pass at half");

    t += tr(s.periphery == 0 ? ", no Periphery" : s.periphery == 1 ? ", Periphery Quality" : s.periphery == 2 ? ", Periphery Balanced" : ", Periphery Performance");

    if (s.scale != 100)
        t += tr(", model at ") + std::to_string(s.scale) + "%";

    return t;
}

// What the settings are tried from: every pass whole, at the lowest Speed that leaves each half of a pass a frame of its own.
inline Set Base(const Goal& g)
{
    Set s;
    s.passes = g.passes;
    s.pace = std::min(g.passes == 1 ? 2 : g.passes == 2 ? 4 : 6, std::max(g.maxPace, 1));
    s.cut = g.passes >= 2 && s.pace >= 2 * g.passes;
    return s;
}

// One of the settings, alone.
struct Option
{
    bool known = false;
    double mean = 0.0, longest = 0.0;   // ms it adds to the base; below 0 it saves
    double picture = -1.0, detail = -1.0; // DlssNr_Look.h; -1 not known
};

struct Speed
{
    bool known = false;
    double mean = 0.0, longest = 0.0;
};

struct Known
{
    Goal goal;
    Set base;
    double game = 0.0; // ms the game itself takes
    double mean = 0.0, longest = 0.0; // of the base
    double picture = -1.0, detail = -1.0;
    double noise = 0.0; // half of what lies between the pictures of the base, which should all say the same
    Option periphery[4], first[3], half, whole; // half: the model at 90%; whole: passes that are not cut
    Speed speed[9];
    double passLess = 0.0; // ms saved with one pass less, on average; 0 not known
};

// What the game itself takes, ms. busy: how long the GPU worked for a frame, all of it, read again and again while the base was on.
// Only then: with every pass on every frame the GPU is full and the frames are late, and that says nothing of the game. before: as
// it was known when it began, a moment before, at the same spot. Going from one setting to the next can slow a game down that has
// its video memory full, for seconds: then what was known before is right, and whether the choice fits is seen when it is tried.
// budget: what a frame may take. A GPU that was full and still kept up with it was not stuck, only not held by any limit, and
// what it says is so.
inline double Game(std::vector<double> busy, const std::vector<DlssNrCosts::Tried>& tried, double before, double budget = 0.0)
{
    double mean = 0.0;
    int n = 0;

    for (const auto& t : tried)
        if (t.what == What::Yours)
            mean += t.mean, ++n;

    if (busy.empty() || n == 0)
        return std::max(before, 0.0);

    std::sort(busy.begin(), busy.end());
    const double game = std::max(busy[busy.size() / 2] - mean / n, 0.0);
    return before > 0.0 && game > before * 1.15 && busy[busy.size() / 2] > budget ? before : game;
}

// The measurer's results, sorted.
inline Known Sort(const Goal& goal, const Set& base, double game, const std::vector<DlssNrCosts::Tried>& tried)
{
    Known k;
    k.goal = goal, k.base = base, k.game = std::max(game, 0.0);
    double picture = 0.0, detail = 0.0;
    double low = 1e9, high = -1e9;
    int n = 0, np = 0, nd = 0;

    for (const auto& t : tried)
    {
        if (t.what == What::Yours)
        {
            k.mean += t.mean, k.longest += t.longest, ++n;

            if (t.picture >= 0.0)
                picture += t.picture, ++np, low = std::min(low, t.picture), high = std::max(high, t.picture);

            if (t.detail >= 0.0)
                detail += t.detail, ++nd;

            continue;
        }

        Option o;
        o.known = true;
        o.mean = t.mean - t.yoursMean, o.longest = t.longest - t.yoursLongest;
        o.picture = t.picture, o.detail = t.detail;

        if (t.what == What::Periphery && t.value >= 1 && t.value <= 3)
            k.periphery[t.value] = o;
        else if (t.what == What::FirstSmall && t.value >= 1 && t.value <= 2)
            k.first[t.value] = o;
        else if (t.what == What::Scale)
            k.half = o;
        else if (t.what == What::Cut)
            k.whole = o;
        else if (t.what == What::Passes)
            k.passLess = std::max(-o.mean, 0.0);
        else if (t.what == What::Speed && t.value >= 1 && t.value <= 8)
            k.speed[t.value] = { true, t.mean - t.yoursMean, t.longest - t.yoursLongest };
        else if (t.what == What::Best && !k.speed[1].known)
            k.speed[1] = { true, t.mean - t.yoursMean, t.longest - t.yoursLongest };
    }

    if (n > 0)
        k.mean /= n, k.longest /= n;

    k.picture = np > 0 ? picture / np : -1.0;
    k.detail = nd > 0 ? detail / nd : -1.0;
    k.noise = np >= 2 ? (high - low) * 0.5 : 0.0;
    k.speed[std::clamp(base.pace, 1, 8)] = { true, 0.0, 0.0 };
    return k;
}

// No pictures: what they said of the first games that were calibrated.
inline void Usual(Known& k)
{
    k.picture = 3.0, k.detail = 75.0;
    k.periphery[1].picture = 15.0, k.periphery[2].picture = 22.0, k.periphery[3].picture = 38.0;
    k.first[1].picture = 12.0, k.first[2].picture = 14.0;
    k.half.picture = 12.0, k.half.detail = 72.0;
}

// Pictures that could not be compared: what those of the first games said stands in, over what the base differs by here. Never
// nothing: a setting nobody has looked at is not one without a fault. How many of those that had a picture, and how many had one.
struct Missing
{
    int missing = 0, all = 0;
    double weight = 1.0; // how much the pictures of this game count, against those
};

// The same settings, looked at again and again: up to 6% apart they can be told from others, and from 20 on not at all.
inline double Weight(double noise) { return std::clamp(1.0 - (noise - 6.0) / 14.0, 0.0, 1.0); }

inline Missing Fill(Known& k)
{
    Known usual;
    Usual(usual);
    Missing m;

    if (k.picture < 0.0)
        k.picture = usual.picture;

    const bool detail = k.detail >= 0.0;
    m.weight = Weight(k.noise);

    if (!detail)
        k.detail = usual.detail;

    auto fill = [&](Option& o, const Option& u)
    {
        if (!o.known)
            return;

        ++m.all;

        if (o.picture < 0.0)
            ++m.missing, o.picture = k.picture + u.picture - usual.picture;
        else
            o.picture = m.weight * o.picture + (1.0 - m.weight) * (k.picture + u.picture - usual.picture);

        if (o.detail < 0.0 || !detail)
            o.detail = k.detail - (u.detail >= 0.0 ? usual.detail - u.detail : 0.0);
    };

    for (int i = 1; i <= 3; ++i)
        fill(k.periphery[i], usual.periphery[i]);

    for (int i = 1; i <= 2; ++i)
        fill(k.first[i], usual.first[i]);

    fill(k.half, usual.half);
    return m;
}

struct Guess
{
    bool possible = false;
    double mean = 0.0, longest = 0.0; // ms of DLSS 5
    double picture = 0.0, detail = 0.0; // how far off, percent, over the base's own
    double harm = 0.0;
};

// How wrong the picture is while something moves, percent of it, with an answer so many frames old: DLSS 5 on every frame
// against the carried answer, in recordings of three games at 30 frames a second.
inline double Trail(int pace, bool late)
{
    static constexpr double kAge[] = { 1.3, 2.9, 5.0, 7.0, 9.7, 12.4, 14.9, 17.6, 20.0 };

    if (pace <= 1)
        return 0.0;

    double sum = 0.0;

    for (int a = 0; a < pace; ++a)
        sum += kAge[std::min(a + (late ? 1 : 0), 8)];

    return sum / pace;
}

inline Guess Work(const Known& k, const Set& s, double offMean = 0.0, double offLongest = 0.0)
{
    Guess g;
    const int p = s.passes;

    if (s.pace < 1 || s.pace > 8 || !k.speed[s.pace].known || s.pace > k.goal.maxPace || (s.periphery > 0 && !k.periphery[s.periphery].known) ||
        (s.first > 0 && (!k.first[s.first].known || p < 2 || s.pace < p || s.pace < 2)) || (s.scale != 100 && !k.half.known) ||
        (s.cut && (p < 2 || s.pace < 2 * p)) || (!s.cut && p >= 2 && s.pace >= 2 * p && !(k.base.cut && k.whole.known)))
        return g;

    g.possible = true;

    // The model's own work in one round, all its passes together, from how the average falls with Speed.
    int last = 0;

    for (int v = 8; v > k.base.pace; --v)
        if (k.speed[v].known)
        {
            last = v;
            break;
        }

    const double v0 = k.base.pace;
    double round = 0.0;

    if (last > 0)
        round = -k.speed[last].mean / (1.0 / v0 - 1.0 / last);
    else if (k.base.pace > 1 && k.speed[1].known)
        round = k.speed[1].mean / (1.0 - 1.0 / v0);

    // It cannot be less than what one of the settings takes off it, nor more than all there is.
    round = std::clamp(round, 0.3 * k.mean * v0, 0.95 * k.mean * v0);

    double left = 1.0, longer = 0.0, whole = 0.0;
    double squares = 0.0;
    auto with = [&](const Option& o)
    {
        const double part = std::clamp(1.0 + o.mean * v0 / round, 0.1, 1.3);
        left *= part;
        longer += o.longest;
        whole += o.mean * v0;

        if (o.picture >= 0.0 && k.picture >= 0.0)
            squares += std::pow(std::max(o.picture - k.picture, 0.0), 2.0);

        if (o.detail >= 0.0 && k.detail >= 0.0)
            g.detail += std::max(k.detail - o.detail, 0.0);
    };

    if (s.periphery > 0)
        with(k.periphery[s.periphery]);

    if (s.scale != 100)
        with(k.half);

    if (s.first > 0)
        with(k.first[s.first]);

    g.picture = std::sqrt(squares);
    g.mean = k.mean + k.speed[s.pace].mean + round * (left - 1.0) / s.pace;
    g.longest = k.longest + k.speed[s.pace].longest;

    // What a setting takes off the longest frame of the base, which has half a pass: a whole one there, twice that; all of them
    // on one frame, all of it.
    if (s.pace < std::max(p, 2))
        g.longest += round * (left - 1.0);
    else if (s.cut == k.base.cut && (s.cut || p == 1))
        g.longest += longer;
    else
        g.longest += (k.base.cut ? 2.0 : 1.0) * longer;

    if (!s.cut && s.pace >= 2 * p && k.base.cut && p >= 2)
        g.mean += k.whole.mean * v0 / s.pace, g.longest += k.whole.longest;

    g.mean = std::max(g.mean + offMean, 0.5);
    g.longest = std::max(g.longest + offLongest, g.mean);

    // Everything in one measure. Another mood is not a fault, so a little of it weighs little; an old answer is one, and the more
    // of one the longer a frame lasts.
    const double budget = k.goal.Budget();
    const double total = (k.game + g.longest) / budget;
    g.harm = 0.1 * g.picture + 0.003 * g.picture * g.picture + 0.15 * g.detail + Trail(s.pace, s.cut) * std::clamp(budget / 33.3, 0.4, 1.3);
    // Too close to the limit: two points for every percent short of the reserve, and five for every one over the limit.
    g.harm += 200.0 * std::max(total - (1.0 - k.goal.reserve), 0.0) + 300.0 * std::max(total - 1.0, 0.0);
    // The average as well: a frame that was late is only made up for where the others leave room. The Last of Us with 8% of it had
    // three times the hitches it had with 19%.
    g.harm += 50.0 * std::max((k.game + g.mean) / budget - (0.92 - k.goal.reserve), 0.0);
    // Between two that are as good, the lighter one.
    g.harm += 0.05 * g.mean;
    return g;
}

inline Set Choose(const Known& k, double offMean = 0.0, double offLongest = 0.0, const std::vector<Set>& not_ = {})
{
    Set best = k.base;
    double least = 1e18;

    for (int pace : { 1, 2, 3, 4, 6, 8 })
        for (int periphery = 0; periphery <= 3; ++periphery)
            for (int first = 0; first <= 2; ++first)
                for (int scale : { 100, 90 })
                    for (bool cut : { false, true })
                    {
                        Set s { k.goal.passes, pace, periphery, first, scale, cut };

                        if (std::find(not_.begin(), not_.end(), s) != not_.end())
                            continue;

                        const Guess g = Work(k, s, offMean, offLongest);

                        if (g.possible && g.harm < least)
                            least = g.harm, best = s;
                    }

    return best;
}

// What came of it, in words. mean, longest: measured with these settings.
inline std::string Verdict(const Known& k, double longest)
{
    char text[400];
    const double budget = k.goal.Budget(), total = k.game + longest;
    const double left = 100.0 * (1.0 - total / budget);

    if (total > budget)
    {
        snprintf(text, sizeof(text), DLSSNR_TR("This is the closest there is, and it does not quite fit: the longest frames take about %.1f ms and have %.1f."), total, budget);
        std::string t = text;

        if (k.goal.passes >= 2 && k.passLess > 0.2)
        {
            snprintf(text, sizeof(text), DLSSNR_TR(" One pass less would save about %.1f ms a frame."), k.passLess);
            t += text;
        }

        return t + DLSSNR_TR(" Otherwise lower the game's own settings, or aim for fewer frames.");
    }

    snprintf(text, sizeof(text), DLSSNR_TR("The longest frames take about %.1f of the %.1f ms they have: %.0f%% in reserve%s"), total, budget, left,
             left + 0.5 >= 100.0 * k.goal.reserve ? "." : DLSSNR_TR(", less than wanted. A much heavier scene will not hold."));
    return text;
}
} // namespace DlssNrCalibrate
