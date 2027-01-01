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
#ifndef DLSSNR_TR
#ifdef DLSSNR_ALONE
#define DLSSNR_TR(text) text
#else
#include <menu/Language.h>
#define DLSSNR_TR(text) Lang::T(text)
#endif
#endif

namespace DlssNrCalibrate
{
using DlssNrCosts::What;

struct Goal
{
    int passes = 2;
    double fps = 60.0; // frames the game draws, before frame generation
    int maxPace = 8;
    int wish = 8; // above this only where nothing else is smooth: what is above is for heavier scenes
    double spare = 0.05; // of the GPU, that is to stay free at the very least
    // And better so much: in front of a wall everything fits, and 91 and 89 % there were too much a step further, twice (A Plague Tale, 01/01).
    static constexpr double kReserve = 0.15;
    double heavy = 0.0;  // ms, what the game takes where it took much in the last minutes; 0: not known. It is more than where one stands
                         // in any case: kHeavier
    static constexpr double kHeavier = 1.2;
    bool sizes = false;  // chosen beforehand, in DLSS 5 Lab: never larger than scale, and firstAt is not to be touched
    int scale = 100, firstAt = 0;
    double Budget() const { return 1000.0 / std::max(fps, 1.0); }
};

// More than any picture is worth: what is above comes after everything that is not, and in its order.
inline double Above(int pace, const Goal& g) { return pace > g.wish ? 100.0 + pace : 0.0; }

struct Set
{
    int passes = 2, pace = 4;
    int periphery = 0; // 0 off, 1 to 3 its modes
    int first = 0;     // 0 whole, 1 two thirds, 2 half, 3 firstAt
    int scale = 100;   // the model's resolution, percent
    bool cut = false;
    bool share = false; // the passes on one frame, sharing their work
    int firstAt = 0;    // percent of the size of the others

    bool operator==(const Set& o) const
    {
        return passes == o.passes && pace == o.pace && periphery == o.periphery && first == o.first && scale == o.scale && cut == o.cut &&
               share == o.share && firstAt == o.firstAt;
    }
};

// shown: for the menu, in its language.
inline std::string Words(const Set& s, bool shown = false)
{
    auto tr = [shown](const char* text) { return std::string(shown ? DLSSNR_TR(text) : text); };
    std::string t = tr("Speed x") + std::to_string(s.pace) + ", " + std::to_string(s.passes) + tr(s.passes > 1 ? " passes" : " pass");

    if (s.cut)
        t += tr(" cut in two");

    if (s.share)
        t += tr(" that share their work");

    if (s.first == 3)
        t += tr(", first pass at ") + std::to_string((s.firstAt * s.scale + 50) / 100) + "%";
    else if (s.first > 0)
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

    if (g.sizes)
        s.scale = g.scale, s.first = g.passes >= 2 && g.firstAt > 0 && g.firstAt < 100 ? 3 : 0, s.firstAt = s.first > 0 ? g.firstAt : 0;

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
    double picture = -1.0;
};

struct Known
{
    Goal goal;
    Set base;
    double game = 0.0; // ms the game itself takes
    double mean = 0.0, longest = 0.0; // of the base
    double picture = -1.0, detail = -1.0;
    double noise = 0.0; // half of what lies between the pictures of the base, which should all say the same
    Option periphery[4], first[3], whole, share; // whole: passes that are not cut
    Option smaller[2];                           // the model at 85 and at 70% of the base's size
    Option mine; // yours, as they were: ms of DLSS 5 and not against the base
    Speed speed[9];
    double passLess = 0.0; // ms saved with one pass less, on average; 0 not known
};

// Which of the smaller sizes that is; -1: none of them.
inline int SmallerOf(const Set& base, int scale)
{
    for (int i = 0; i < 2; ++i)
        if (scale == DlssNrCosts::Smaller(base.scale, DlssNrCosts::kSmaller[i]))
            return i;

    return -1;
}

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
        {
            if (const int i = SmallerOf(base, t.value); i >= 0)
                k.smaller[i] = o;
        }
        else if (t.what == What::Cut)
            k.whole = o;
        else if (t.what == What::Passes)
            k.passLess = std::max(-o.mean, 0.0);
        else if (t.what == What::Speed && t.value >= 1 && t.value <= 8)
            k.speed[t.value] = { true, t.mean - t.yoursMean, t.longest - t.yoursLongest, t.picture };
        else if (t.what == What::Share && t.value > 0)
            k.share = o;
        else if (t.what == What::Mine)
            k.mine = o, k.mine.mean = t.mean, k.mine.longest = t.longest;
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
    k.smaller[0].picture = 7.0, k.smaller[0].detail = 73.5, k.smaller[1].picture = 13.0, k.smaller[1].detail = 71.0;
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

    for (int i = 0; i < 2; ++i)
        fill(k.smaller[i], usual.smaller[i]);

    // Not tried in the first games: as far off as Periphery at Balanced, until this game's own picture says otherwise.
    if (k.share.known)
        fill(k.share, usual.periphery[2]);

    return m;
}

struct Guess
{
    bool possible = false;
    double mean = 0.0, longest = 0.0;   // ms of DLSS 5
    double picture = 0.0, detail = 0.0; // how far off, percent, over the base's own
    double harm = 0.0;                  // all of what is wrong with the picture, in one measure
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

// Another mood is not a fault, so a little of it weighs little; an old answer is one, and the more of one the longer a frame lasts.
inline double Harm(double picture, double detail, double trail, double budget)
{
    return 0.1 * picture + 0.003 * picture * picture + 0.15 * detail + trail * std::clamp(budget / 33.3, 0.4, 1.3);
}

// The model's own work in one round, all its passes together, from how the average falls with Speed.
inline double Round(const Known& k)
{
    const double v0 = k.base.pace;
    double round = 0.0;
    int last = 0;

    for (int v = 8; v > k.base.pace; --v)
        if (k.speed[v].known)
        {
            last = v;
            break;
        }

    if (last > 0)
        round = -k.speed[last].mean / (1.0 / v0 - 1.0 / last);
    else if (k.base.pace > 1 && k.speed[1].known)
        round = k.speed[1].mean / (1.0 - 1.0 / v0);

    // It cannot be less than what one of the settings takes off it, nor more than all there is.
    return std::clamp(round, 0.3 * k.mean * v0, 0.95 * k.mean * v0);
}

// What was not tried by itself follows from what was: the Speeds in between, and passes that are not cut.
inline void Derive(Known& k)
{
    const double round = Round(k), v0 = k.base.pace;

    for (int v = 1; v <= 8; ++v)
        if (!k.speed[v].known)
            k.speed[v] = { true, round * (1.0 / v - 1.0 / v0), v < std::max(k.base.passes, 2) ? round * 0.5 : 0.0 };

    if (k.base.cut && !k.whole.known)
        k.whole.known = true, k.whole.mean = 0.0, k.whole.longest = round / (2.0 * std::max(k.base.passes, 1));
}

inline Guess Work(const Known& k, const Set& s)
{
    Guess g;
    const int p = s.passes;

    if (s.pace < 1 || s.pace > 8 || !k.speed[s.pace].known || s.pace > k.goal.maxPace || (s.periphery > 0 && !k.periphery[s.periphery].known) ||
        (s.first > 0 && ((s.first != k.base.first && !k.first[s.first].known) || p < 2 || s.pace < p || s.pace < 2)) || (s.scale != k.base.scale && (SmallerOf(k.base, s.scale) < 0 || !k.smaller[SmallerOf(k.base, s.scale)].known)) ||
        (s.cut && (p < 2 || s.pace < 2 * p)) || (!s.cut && p >= 2 && s.pace >= 2 * p && !(k.base.cut && k.whole.known)) ||
        // Passes that share are on one frame, whole, and at full size.
        (s.share && (!k.share.known || p < 2 || s.cut || s.first > 0)))
        return g;

    g.possible = true;
    const double v0 = k.base.pace, round = Round(k);
    double left = 1.0, longer = 0.0, squares = 0.0;
    auto with = [&](const Option& o)
    {
        const double part = std::clamp(1.0 + o.mean * v0 / round, 0.1, 1.3);
        left *= part;
        longer += o.longest;

        if (o.picture >= 0.0 && k.picture >= 0.0)
            squares += std::pow(std::max(o.picture - k.picture, 0.0), 2.0);

        if (o.detail >= 0.0 && k.detail >= 0.0)
            g.detail += std::max(k.detail - o.detail, 0.0);
    };

    if (s.periphery > 0)
        with(k.periphery[s.periphery]);

    // What the base has too costs nothing more.
    if (s.scale != k.base.scale)
        with(k.smaller[SmallerOf(k.base, s.scale)]);

    if (s.first > 0 && s.first != k.base.first)
        with(k.first[s.first]);

    if (s.share)
        with(k.share);

    g.picture = std::sqrt(squares);
    g.mean = k.mean + k.speed[s.pace].mean + round * (left - 1.0) / s.pace;
    g.longest = k.longest + k.speed[s.pace].longest;

    // What a setting takes off the longest frame of the base, which has half a pass: a whole one there, twice that; all of them
    // on one frame, all of it.
    if (s.share)
        g.longest += longer;
    else if (s.pace < std::max(p, 2))
        g.longest += round * (left - 1.0);
    else if (s.cut == k.base.cut && (s.cut || p == 1))
        g.longest += longer;
    else
        g.longest += (k.base.cut ? 2.0 : 1.0) * longer;

    if (!s.cut && !s.share && s.pace >= 2 * p && k.base.cut && p >= 2)
        g.mean += k.whole.mean * v0 / s.pace;

    if (!s.cut && !s.share && s.pace >= std::max(p, 2) && k.base.cut && p >= 2)
        g.longest += k.whole.longest;

    g.mean = std::max(g.mean, 0.5);
    g.longest = std::max(g.longest, g.mean);

    // A Speed's own picture, where there is one of this game: what moved there says more than what moved elsewhere.
    double trail = Trail(s.pace, s.cut);

    if (const double seen = k.speed[s.pace].picture; seen >= 0.0 && k.picture >= 0.0 && s.pace != k.base.pace)
        if (const double more = seen - k.picture; more > 0.0)
            trail = std::max(trail, Trail(k.base.pace, k.base.cut) + 0.1 * more + 0.003 * more * more);

    // Between two that are as good, the lighter one.
    g.harm = Harm(g.picture, g.detail, trail, k.goal.Budget()) + 0.02 * g.mean + Above(s.pace, k.goal);
    return g;
}

// How evenly the frames of the game really come, over some seconds. Whether settings are smooth is seen here and not reckoned: with
// frames that take 144% of the time they have every third time, Resident Evil Requiem had one in two hundred late, and Detroit with
// 139% one in six. What a game keeps in hand to make up for a long one nobody can know beforehand.
class Flow
{
  public:
    struct Read
    {
        double seconds = 0.0, fps = 0.0;
        double late = 0.0; // of the frames, percent: a seventh longer than the usual one
        double load = -1.0;
        int frames = 0;
    };

    void Clear() { _ms.clear(), _load = 0.0, _loads = 0, _sum = 0.0; }

    // ms: since the frame before. load: percent, negative when unknown.
    void Add(double ms, double load)
    {
        // A pause, not a frame.
        if (ms <= 0.0 || ms > 500.0)
            return;

        _ms.push_back((float) ms);
        _sum += ms;

        if (load >= 0.0)
            _load += load, ++_loads;
    }

    Read Get() const
    {
        Read r;
        r.frames = (int) _ms.size();
        r.seconds = _sum * 0.001;

        if (_ms.size() < 10)
            return r;

        std::vector<float> a = _ms;
        std::nth_element(a.begin(), a.begin() + a.size() / 2, a.end());
        const double usual = a[a.size() / 2];
        const auto late = std::count_if(_ms.begin(), _ms.end(), [&](float v) { return v > usual * 1.15; });
        r.late = 100.0 * (double) late / (double) _ms.size();
        r.fps = 1000.0 * (double) _ms.size() / _sum;
        r.load = _loads > 0 ? _load / _loads : -1.0;
        return r;
    }

  private:
    std::vector<float> _ms;
    double _sum = 0.0, _load = 0.0;
    int _loads = 0;
};

enum class Hold
{
    Unsure, // look on
    Yes,
    No
};

// Whether that is smooth. Out of 25 reports of a minute, in five games: a look of six seconds said the same all through 21 of them,
// with 2% of the frames late as the line between; the others were near it, and are looked at for longer.
inline Hold Holds(const Flow::Read& r, const Goal& goal, bool held)
{
    constexpr double kLook = 6.0, kLong = 14.0;

    // Far too slow, or most of them uneven, is seen at once.
    if (r.seconds >= 2.5 && r.frames >= 40 && (r.fps < goal.fps * 0.85 || r.late > 20.0))
        return Hold::No;

    if (r.seconds < kLook || r.frames < 120)
        return r.seconds < kLong ? Hold::Unsure : Hold::No;

    // With a limit the GPU has time to spare, and as much of it as was asked for; without one it never has, and the rest shows in
    // the frames it makes.
    const bool room = held ? r.load < 0.0 || r.load <= 100.0 * (1.0 - goal.spare) + 0.5 : r.fps >= goal.fps * (1.0 + goal.spare);

    if (r.fps < goal.fps * 0.975 || r.late > 4.0 || !room)
        return Hold::No;

    return r.late <= 2.0 ? Hold::Yes : r.seconds < kLong ? Hold::Unsure : r.late <= 3.0 ? Hold::Yes : Hold::No;
}

// Which settings are tried for real, one after the other: from the best picture down, and the first that is smooth is the one.
class Search
{
  public:
    struct Try
    {
        Set set;
        bool mine = false; // yours, as they were
        double mean = 0.0, longest = 0.0, harm = 0.0;
        bool done = false, holds = false;
        bool tight = false; // not where the game is heavier than here
        double fits = -1.0; // frames a second its own work leaves room for, where the GPU was stuck and what was seen says nothing of it
        Flow::Read read;
    };

    static constexpr int kMost = 8;

    // game: what the game itself takes, ms, seen while yours were on. mine: how yours went; not known, they are left out of it.
    void Start(const Known& k, double game, const Try* mine)
    {
        _tries.clear(), _order.clear();
        _goal = k.goal, _game = game;
        const double budget = _goal.Budget();
        // What has to fit with its longest frame too: the heavier moments, as far as they can be told from here.
        const double heavy = game < 0.0 ? -1.0 : std::clamp(_goal.heavy, game * Goal::kHeavier, std::max(game * 1.8, 1.0));

        if (mine != nullptr)
            _tries.push_back(*mine), _tries.back().mine = true, _tries.back().done = true,
                _tries.back().tight = Tight(game, heavy, mine->mean, mine->longest);

        for (int pace : { 1, 2, 3, 4, 6, 8 })
            for (int periphery = 0; periphery <= 3; ++periphery)
                for (int first : _goal.sizes ? std::vector<int> { k.base.first } : std::vector<int> { 0, 1, 2 })
                    for (int scale : { k.base.scale, DlssNrCosts::Smaller(k.base.scale, 85), DlssNrCosts::Smaller(k.base.scale, 70) })
                        for (int way = 0; way < 3; ++way)
                        {
                            const Set s { _goal.passes, pace, periphery, first, scale, way == 1, way == 2, first == 3 ? k.base.firstAt : 0 };
                            const Guess g = Work(k, s);

                            // Not one that cannot keep up on average, however evenly its work is spread.
                            if (g.possible && (game < 0.0 || game + g.mean <= budget * 1.01 + 0.3 || (pace == _goal.maxPace && periphery == 3)))
                            {
                                _tries.push_back({ s, false, g.mean, g.longest, g.harm });
                                // Those that would not hold there come after all that would.
                                _tries.back().tight = Tight(game, heavy, g.mean, g.longest);
                            }
                        }

        std::stable_sort(_tries.begin(), _tries.end(), [](const Try& a, const Try& b) { return a.tight != b.tight ? b.tight : a.harm < b.harm; });
        _now = -1, _count = 0;
    }

    // The next one to be tried; none: it is settled, see Best.
    const Try* Next()
    {
        if (_count >= kMost || Elsewhere())
            return nullptr;

        for (int i = _now + 1; i < (int) _tries.size(); ++i)
        {
            Try& t = _tries[(size_t) i];

            if (t.mine)
                continue;

            // Yours are smooth, and what is left is no better to look at: not worth a change.
            for (const Try& own : _tries)
                if (own.mine && own.holds && !own.tight && t.harm > own.harm - 1.0)
                    return nullptr;

            if (!Lighter(t))
                continue;

            _now = i;
            ++_count;
            return &t;
        }

        return nullptr;
    }

    // How the one of Next went. True: that is it.
    bool Went(const Flow::Read& read, bool holds, double mean, double longest, double fits = -1.0)
    {
        Try& t = _tries[(size_t) _now];
        t.done = true, t.holds = holds, t.read = read, t.fits = fits;

        // It is what it takes that counts for the ones after it, not what was reckoned.
        if (mean > 0.0)
            t.mean = mean, t.longest = longest;

        return holds;
    }

    // The best picture that is smooth. When none is: the smoothest, and among those that are as smooth the best picture.
    const Try* Best() const
    {
        const Try* best = nullptr;

        for (const Try& t : _tries)
            if (t.done && t.holds)
                return &t;

        // As late with any of them: then there is no reason to give up the picture.
        if (Elsewhere())
            for (const Try& t : _tries)
                if (t.done)
                    return &t;

        auto lack = [this](const Try& t) { return std::max(_goal.fps * 0.975 - t.read.fps, 0.0) / _goal.fps * 200.0 + std::max(t.read.late - 2.0, 0.0); };

        for (const Try& t : _tries)
            if (t.done && (best == nullptr || lack(t) < lack(*best) - 1.0))
                best = &t;

        return best;
    }

    // Frames that are late with a GPU that has time to spare, and as many of them with lighter settings: the disk, the processor or the
    // game itself, and nothing that DLSS 5 could give back.
    bool Elsewhere() const
    {
        if (_count < 2)
            return false;

        double heavy = -1.0, least = 1e9;
        double most = -1.0;

        for (const Try& t : _tries)
        {
            if (!t.done)
                continue;

            if (t.holds || t.read.fps < _goal.fps * 0.95 || t.read.load < 0.0 || t.read.load > 90.0)
                return false;

            if (t.mean > most)
                most = t.mean, heavy = t.read.late;

            least = std::min(least, t.read.late);
        }

        return heavy > 0.0 && least > heavy * 0.6;
    }

    const std::vector<Try>& Tries() const { return _tries; }
    int Count() const { return _count; }

  private:
    bool Tight(double game, double heavy, double mean, double longest) const
    {
        const double budget = _goal.Budget();
        return game >= 0.0 && (game + mean > budget * (1.0 - Goal::kReserve) + 0.3 || heavy + mean > budget || heavy + longest > budget * 1.02);
    }

    // Not as heavy as one that was not smooth.
    bool Lighter(const Try& t) const
    {
        const double budget = _goal.Budget();

        for (const Try& f : _tries)
        {
            if (!f.done || f.holds)
                continue;

            // By so much on average as it was short of the frames wanted, or with a longest frame that is plainly shorter where only
            // some were late.
            const double lack = std::max(1.0 - (f.fits > 0.0 ? f.fits : f.read.fps) / _goal.fps, 0.0);
            // A GPU with time to spare was late for its longest frames alone: then it is those that have to be shorter.
            const bool full = f.read.load < 0.0 || f.read.load >= 95.0;
            const bool mean = t.mean <= f.mean - budget * std::max(0.02, full ? lack * 0.6 : 0.0) && (full || lack < 0.025 || t.longest <= f.longest - budget * 0.03);
            const bool longest = (!full || lack < 0.025) && t.longest <= f.longest - budget * 0.06 && t.mean <= f.mean + budget * 0.01;

            if (!mean && !longest)
                return false;
        }

        return true;
    }

    std::vector<Try> _tries;
    std::vector<int> _order;
    Goal _goal;
    double _game = -1.0;
    int _now = -1, _count = 0;
};

// What came of it, in words.
inline std::string Verdict(const Search& search, const Goal& goal, double passLess)
{
    char text[640];
    const Search::Try* best = search.Best();

    if (best == nullptr)
        return "";

    const auto& r = best->read;

    if (best->holds)
    {
        snprintf(text, sizeof(text), DLSSNR_TR("Smooth here, as measured: %.1f frames drawn a second, %.1f%% of them late, GPU at %.0f%%."), r.fps, r.late,
                 std::max(r.load, 0.0));
        return text;
    }

    if (search.Elsewhere())
    {
        snprintf(text, sizeof(text), DLSSNR_TR("%.1f%% of the frames are late here, and as many with lighter settings: that is not DLSS 5 but the disk, the processor or the game. So the best picture stays on."), r.late);
        return text;
    }

    snprintf(text, sizeof(text), DLSSNR_TR("This is the smoothest there is, and it is not quite: %.1f frames drawn a second of the %.0f wanted, %.1f%% of them late."), r.fps,
             goal.fps, r.late);
    std::string t = text;

    if (goal.passes >= 2 && passLess > 0.2)
    {
        snprintf(text, sizeof(text), DLSSNR_TR(" One pass less would save about %.1f ms a frame."), passLess);
        t += text;
    }

    return t + DLSSNR_TR(" Otherwise lower the game's own settings, or aim for fewer frames.");
}
} // namespace DlssNrCalibrate
