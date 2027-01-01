#pragma once

// What each setting costs or saves, measured and not guessed.
//
//   Stream     the GPU time of DLSS 5 on every frame, and what kind of frame it was
//   Watcher    a setting was changed: before and after, a few seconds later
//   Measurer   all of them in turn, each against the same settings without it, then everything as it was
//
// Nothing here knows about the game or the settings themselves: DlssNr_Dx12.cpp feeds it, DlssNr_Menu.cpp shows it.

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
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

namespace DlssNrCosts
{
struct Window
{
    bool valid = false;
    double mean = 0.0;    // ms a frame, over whole turns of the model
    double longest = 0.0; // the kind of frame that takes longest, on average
    int frames = 0;
};

class Stream
{
  public:
    static constexpr int kMost = 960;

    void Add(double ms, int kind)
    {
        // A model that was being built, or the clock of the GPU set back.
        if (!(ms >= 0.0) || ms > 80.0)
            return;

        _ms[_at] = (float) ms;
        _kind[_at] = kind;
        _at = (_at + 1) % kMost;
        _count = std::min(_count + 1, kMost);
    }

    void Clear() { _count = 0; }
    int Count() const { return _count; }

    // The last frames, cut to whole turns: one frame with a pass too many would weigh on the average.
    Window Read(int turn, int most = kMost) const
    {
        Window w;
        turn = std::max(turn, 1);
        int n = std::min(_count, most);
        n -= n % turn;

        if (n < std::max(turn * 4, 24))
            return w;

        std::map<int, std::vector<float>> kinds;

        for (int i = 1; i <= n; ++i)
        {
            const int k = (_at - i + kMost) % kMost;
            kinds[_kind[k]].push_back(_ms[k]);
        }

        for (auto& [kind, ms] : kinds)
        {
            // Without the tenth at either end: a hitch is not a cost.
            std::sort(ms.begin(), ms.end());
            const size_t cut = ms.size() / 10;
            double sum = 0.0;

            for (size_t i = cut; i < ms.size() - cut; ++i)
                sum += ms[i];

            const double mean = sum / (double) (ms.size() - 2 * cut);
            w.mean += mean * (double) ms.size() / n;

            if ((int) ms.size() >= 3)
                w.longest = std::max(w.longest, mean);
        }

        w.frames = n;
        w.valid = true;
        return w;
    }

  private:
    float _ms[kMost] = {};
    int _kind[kMost] = {};
    int _at = 0;
    int _count = 0;
};

// "7.7 -> 6.1 ms a frame, saves 1.6". Under a tenth it is noise.
inline std::string Change(double before, double after)
{
    char text[160];
    const double d = after - before;

    if (std::fabs(d) < 0.1)
        snprintf(text, sizeof(text), DLSSNR_TR("%.1f ms a frame, no difference"), after);
    else
        snprintf(text, sizeof(text), d < 0.0 ? DLSSNR_TR("%.1f -> %.1f ms a frame, saves %.1f") : DLSSNR_TR("%.1f -> %.1f ms a frame, costs %.1f more"), before, after, std::fabs(d));

    return text;
}

struct Watched
{
    const char* name;
    float value;
};

class Watcher
{
  public:
    static constexpr double kSettle = 2.5;
    static constexpr double kLook = 2.5;

    // Every frame. now: seconds. building: a model is being made. Returns true when there is something new to say.
    bool Tick(double now, const std::vector<Watched>& values, int turn, bool building, Stream& stream)
    {
        if (now - _last > 0.5 || _values.size() != values.size())
        {
            // A pause, or the first time.
            _values = values;
            _changed = 0.0;
            stream.Clear();
        }

        _last = now;
        const char* name = nullptr;

        for (size_t i = 0; i < values.size(); ++i)
            if (std::fabs(values[i].value - _values[i].value) > 0.0005f)
                name = values[i].name;

        if (name != nullptr)
        {
            if (_changed <= 0.0)
            {
                _before = stream.Read(_turn);
                _name = name;
            }
            else if (_name != name)
                _name = "Your settings";

            _values = values;
            _changed = now;
            _looking = false;
        }

        _turn = turn;

        if (_changed <= 0.0)
            return false;

        if (building && !_looking)
            _changed = now;

        if (!_looking)
        {
            if (now - _changed >= kSettle)
            {
                stream.Clear();
                _looking = true;
                _changed = now;
            }

            return false;
        }

        if (now - _changed < kLook)
            return false;

        const Window after = stream.Read(turn);

        if (!after.valid && now - _changed < 12.0)
            return false;

        _changed = 0.0;
        _looking = false;

        if (!after.valid || !_before.valid)
            return false;

        said = std::string(DLSSNR_TR(_name.c_str())) + ": " + Change(_before.mean, after.mean);
        char text[96];

        if (std::fabs(after.longest - _before.longest) >= 0.3)
        {
            snprintf(text, sizeof(text), DLSSNR_TR(" (longest %.1f -> %.1f)"), _before.longest, after.longest);
            said += text;
        }

        return true;
    }

    // What was measured before counts for nothing now: something else has set the settings.
    void Forget()
    {
        _values.clear();
        _changed = 0.0;
        _looking = false;
    }

    bool Busy() const { return _changed > 0.0; }
    std::string said;

  private:
    std::vector<Watched> _values;
    std::string _name;
    Window _before;
    double _last = -10.0;
    double _changed = 0.0;
    int _turn = 1;
    bool _looking = false;
};

enum class What
{
    Yours,
    Periphery,
    FirstSmall,
    Share,
    Cut,
    Passes,
    Outlines,
    Scale, // the model's resolution, percent
    Speed,
    Best, // DLSS 5 with nothing saved: what the pictures of the others are compared with
    Mine, // Calibrate: yours as they were, beside what it starts from
    Alone // your settings, every step of the effects timed by itself
};

// Calibrate: the smaller sizes it can choose, percent of the one it starts from, and the least of the picture's own. The same two that the
// size goes down to by itself (DlssNr_AutoSize.h).
inline constexpr int kSmaller[] = { 85, 70 };
inline constexpr int kLeastScale = 50;
inline int Smaller(int scale, int part) { return (scale * part + 50) / 100; }

struct Step
{
    What what = What::Yours;
    int value = 0;
    bool builds = false; // the model is made again: it takes longer to settle
    bool picture = false; // worth a picture: every one but yours in between
};

// One step as it was measured, and yours at that moment.
struct Tried
{
    What what = What::Yours;
    int value = 0;
    int step = 0;
    double mean = 0.0, longest = 0.0, yoursMean = 0.0, yoursLongest = 0.0;
    double picture = -1.0, detail = -1.0;
};

struct Row
{
    std::string name;
    bool on = false;      // it is one of your settings, as they are
    double without = 0.0; // ms a frame
    double with = 0.0;
    double longWithout = 0.0;
    double longWith = 0.0;
    double memory = 0.0; // GB it takes, or gives back when negative; 0 not known
    What what = What::Yours;
    int value = 0; // what was tried
    int with_ = 0; // Share: how much was shared in "with". Periphery: which mode
    double pictureWithout = -1.0, pictureWith = -1.0; // how much of the picture differs from DLSS 5 at its best, percent
    int step = 0;
    double now = 0.0, longNow = 0.0; // Periphery, whose "without" is none at all: yours at that moment
};

class Measurer
{
  public:
    static constexpr double kSettle = 1.2, kSettleBuilt = 3.0, kLook = 2.4;

    struct Yours
    {
        bool pictures = false;
        int periphery = 0; // 0 off, 1 to 3 its modes, 4 one of your own
        bool firstSmallPossible = false, sharePossible = false;
        bool cut = false, cutPossible = false;
        int firstSize = 0; // 0 whole, 1 two thirds, 2 half
        int share = 0;
        int passes = 1, pace = 1;
        int scale = 100;
        bool scalePossible = false;
        int calibrate = 0; // Calibrate: up to which Speed; only what it can choose from is tried
        bool sizes = false; // Calibrate: they are chosen, and not tried
        bool same = false; // every picture is of the same moment, played again: one of the best is enough
        float outlines = 0.0f;
    };

    void Start(const Yours& y, double now)
    {
        _yours = y;
        _steps.clear();
        rows.clear();
        pictureYours = -1.0, pictureSpread = 0.0;
        // Yours stands between two that differ from it: a GPU that warms up, or a scene that changes, weighs on both alike.
        auto add = [this](What what, int value, bool builds)
        {
            _steps.push_back({ What::Yours, 0, !_steps.empty() && _steps.back().builds });
            _steps.push_back({ what, value, builds, true });
        };

        if (y.calibrate > 0 && y.same)
        {
            auto base = [this](bool picture) { _steps.push_back({ What::Yours, 0, !_steps.empty() && _steps.back().builds, picture }); };
            base(false);
            _steps.push_back({ What::Best, 0, true, true });
            _steps.push_back({ What::Periphery, 1, true, true });
            _steps.push_back({ What::Periphery, 2, true, true });
            base(true);
            _steps.push_back({ What::Periphery, 3, true, true });

            if (y.passes >= 2 && y.pace >= y.passes && !y.sizes)
            {
                _steps.push_back({ What::FirstSmall, 1, true, true });
                _steps.push_back({ What::FirstSmall, 2, true, true });
                base(true);
            }

            for (int part : kSmaller)
                if (y.scalePossible && Smaller(y.scale, part) >= kLeastScale)
                    _steps.push_back({ What::Scale, Smaller(y.scale, part), true, true });

            if (y.passes >= 2 && y.sharePossible)
                _steps.push_back({ What::Share, 3, true, true });

            _steps.push_back({ What::Mine, 0, true, true });
            base(true);

            for (int pace : { 2, 3, 4, 6, 8 })
                if (pace != y.pace && pace <= y.calibrate && pace >= y.passes)
                    _steps.push_back({ What::Speed, pace, false, true });

            base(true);
            _found.assign(_steps.size(), {});
            Begin(now);
            return;
        }

        if (y.calibrate > 0)
        {
            // Yours, which is what Calibrate starts from, stands between every two of them.
            int n = 1; // there is one before the first of them already
            auto try_ = [&](What what, int value, bool picture)
            {
                if (n++ % 2 == 0)
                    _steps.push_back({ What::Yours, 0, !_steps.empty() && _steps.back().builds, n % 4 == 1 });

                _steps.push_back({ what, value, true, picture });
            };
            // Whatever gets a picture stands right beside one of DLSS 5 at its best, before or after: with only one at the beginning
            // and one at the end, a minute and a half apart, the light or the view had often moved on in between, and there was
            // nothing left to compare. Silent Hill 2: four of six.
            std::vector<Step> looked;

            for (int mode : { 1, 2, 3 })
                looked.push_back({ What::Periphery, mode, true, true });

            looked.push_back({ What::Mine, 0, true, true });

            if (y.passes >= 2 && y.pace >= y.passes && !y.sizes)
                for (int size : { 1, 2 })
                    looked.push_back({ What::FirstSmall, size, true, true });

            for (int part : kSmaller)
                if (y.scalePossible && Smaller(y.scale, part) >= kLeastScale)
                    looked.push_back({ What::Scale, Smaller(y.scale, part), true, true });

            _steps.push_back({ What::Yours, 0, false, false });
            _steps.push_back({ What::Best, 0, true, true });

            for (size_t i = 0; i < looked.size(); ++i)
            {
                _steps.push_back(looked[i]);

                if (i % 2 == 1 || i + 1 == looked.size())
                {
                    _steps.push_back({ What::Best, 1, true, true }); // only for its picture
                    _steps.push_back({ What::Yours, 0, true, true });
                }
            }

            if (y.cut)
                try_(What::Cut, 0, false);

            if (y.passes >= 2)
                try_(What::Passes, y.passes - 1, false);

            if (_steps.back().what != What::Yours)
                _steps.push_back({ What::Yours, 0, true, true });

            for (int pace : { 2, 3, 4, 6, 8 })
                if (pace != y.pace && pace <= y.calibrate)
                    _steps.push_back({ What::Speed, pace, false, false });

            _steps.push_back({ What::Yours, 0, false, false });
            _found.assign(_steps.size(), {});
            Begin(now);
            return;
        }

        if (y.pictures)
            add(What::Best, 0, true);

        // Every mode of it, and none.
        for (int mode : { 0, 1, 2, 3 })
            if (mode != y.periphery)
                add(What::Periphery, mode, true);

        if (y.passes >= 2 && y.firstSmallPossible)
        {
            // Each smaller size against yours; yours, when it is one of them, against the whole one.
            for (int size : { 1, 2 })
                add(What::FirstSmall, size == y.firstSize ? 0 : size, true);
        }

        if (y.scalePossible)
            for (int scale : { 100, 95, 90 })
                if (scale != y.scale)
                    add(What::Scale, scale, true);

        if (y.passes >= 2 && y.sharePossible)
            add(What::Share, y.share > 0 ? 0 : 3, true);

        if (y.cutPossible)
            add(What::Cut, y.cut ? 0 : 1, true);

        add(What::Passes, y.passes >= 2 ? y.passes - 1 : 2, true);

        if (y.outlines > 0.0f)
            add(What::Outlines, 0, false);

        _steps.push_back({ What::Yours, 0, _steps.back().builds, true });

        for (int pace : { 1, 2, 3, 4, 6, 8 })
            if (pace != y.pace)
                _steps.push_back({ What::Speed, pace, false, true });

        // Again, for what has changed in the scene by itself since the first.
        if (y.pictures)
            _steps.push_back({ What::Best, 1, true, true });

        _steps.push_back({ What::Alone, 0, _steps.back().builds });
        _steps.push_back({ What::Yours, 0, false, true });
        _steps.front().picture = true;
        _found.assign(_steps.size(), {});
        Begin(now);
    }

    void Begin(double now)
    {
        tried.clear();
        _at = 0;
        _entered = now;
        _last = now;
        _applied = false;
        _looking = false;
        _picturing = false;
        active = true;
    }

    // The steps the pictures of the others are compared with.
    std::vector<int> Best() const
    {
        std::vector<int> best;

        for (size_t i = 0; i < _steps.size(); ++i)
            if (_steps[i].what == What::Best)
                best.push_back((int) i);

        return best;
    }

    // What came of them, for every step; -1 not known.
    void Pictures(const std::vector<double>& differs, const std::vector<double>& details = {})
    {
        for (Tried& t : tried)
        {
            const size_t i = (size_t) t.step;
            t.picture = i < differs.size() ? differs[i] : -1.0;
            t.detail = i < details.size() ? details[i] : -1.0;
        }

        auto of = [&](size_t i) { return i < differs.size() ? differs[i] : -1.0; };
        double sum = 0.0, low = 1e9, high = -1e9;
        int n = 0;
        pictureYours = -1.0, pictureSpread = 0.0;

        for (size_t i = 0; i < _steps.size(); ++i)
            if (_steps[i].what == What::Yours && of(i) >= 0.0)
                sum += of(i), low = std::min(low, of(i)), high = std::max(high, of(i)), ++n;

        if (n == 0)
            return;

        pictureYours = sum / n, pictureSpread = high - low;
        double none = -1.0; // without Periphery

        for (size_t i = 0; i < _steps.size(); ++i)
            if (_steps[i].what == What::Periphery && _steps[i].value == 0)
                none = of(i);

        for (Row& r : rows)
        {
            const double here = of((size_t) r.step);
            // Standing still, a Speed looks better than it is.
            if (here < 0.0 || r.what == What::Speed)
                continue;

            r.pictureWith = r.on ? pictureYours : here;
            r.pictureWithout = r.on ? here : r.what == What::Periphery && none >= 0.0 ? none : pictureYours;
        }
    }

    double pictureYours = -1.0, pictureSpread = 0.0; // spread: between the pictures of yours, which should all be the same

    // How many of the steps get a picture.
    int Pictures() const { return !_yours.pictures ? 0 : (int) std::count_if(_steps.begin(), _steps.end(), [](const Step& s) { return s.picture; }); }

    // True once, when the pictures of this step are to be taken: its cost has been read, so that they do not count in it.
    bool TakePictures()
    {
        const bool t = _askPictures;
        _askPictures = false;
        return t;
    }

    // Every frame. True: Now() has to be applied. When active goes false, the settings have to be put back.
    // picturing: the pictures asked for are still being taken.
    bool Tick(double now, int turn, bool building, double memory, Stream& stream, bool picturing = false)
    {
        if (!active)
            return false;

        // The game was away: this step again.
        if (now - _last > 0.5)
            _applied = false, _picturing = _askPictures = false;

        _last = now;

        if (!_applied)
        {
            _applied = true;
            _looking = false;
            _entered = now;
            return true;
        }

        const Step& s = _steps[_at];

        if (!_looking)
        {
            if (building)
                _entered = now;

            if (now - _entered >= (s.builds ? kSettleBuilt : kSettle))
            {
                stream.Clear();
                _looking = true;
                _entered = now;
            }

            return false;
        }

        if (_picturing)
        {
            // Asked for on the last frame. Not for ever: the film may have been given up.
            if (_askPictures || (picturing && now - _entered < 3.0))
                return false;

            _picturing = false;
            return Next(now);
        }

        // What it costs is known by then, only its picture is wanted.
        const bool forPicture = _yours.calibrate > 0 && s.what == What::Best && s.value == 1;

        if (now - _entered < (forPicture ? 0.2 : kLook))
            return false;

        if (!forPicture)
            _found[_at].window = stream.Read(turn);

        if (!forPicture && !_found[_at].window.valid && now - _entered < 8.0)
            return false;

        _found[_at].memory = memory;

        if (_yours.pictures && s.picture)
        {
            _picturing = _askPictures = true;
            _entered = now;
            return false;
        }

        return Next(now);
    }

    void NoPictures() { _yours.pictures = false; }

  private:
    bool Next(double now)
    {
        if (++_at >= _steps.size())
        {
            active = false;
            Finish();
            return false;
        }

        _applied = true;
        _looking = false;
        _entered = now;
        return true;
    }

  public:
    void Cancel() { active = false; }
    const Step& Now() const { return _steps[std::min(_at, _steps.size() - 1)]; }

    // How long the step has been on, all of it settled and nothing else going on; 0 when it is not so. The driver's load and the
    // frame rate are of the last seconds.
    double Still(double now) const
    {
        return active && _looking && !_picturing ? now - _entered + (_steps[_at].builds ? kSettleBuilt : kSettle) : 0.0;
    }
    int At() const { return (int) _at + 1; }
    int Steps() const { return (int) _steps.size(); }

    std::string Doing() const { return Doing(Now()); }

    // Every step in order, as text in quotes, for whoever looks at the pictures.
    std::string Names() const
    {
        std::string all;

        for (const Step& s : _steps)
            all += (all.empty() ? "\"" : ", \"") + Doing(s) + "\"";

        return all;
    }

    std::string Doing(const Step& s) const
    {
        char text[64];

        switch (s.what)
        {
        case What::Periphery:
            return s.value == 0 ? "without Periphery" : std::string("Periphery, ") + PeripheryName(s.value);
        case What::Best: return "DLSS 5 at its best, to compare with";
        case What::Mine: return "your settings";
        case What::FirstSmall: return s.value == 2 ? "first pass at half" : s.value == 1 ? "first pass at two thirds" : "first pass whole";
        case What::Scale: snprintf(text, sizeof(text), "model at %d%%", s.value); return text;
        case What::Share: return s.value != 0 ? "passes that share their work" : "passes that share nothing";
        case What::Cut: return s.value != 0 ? "passes cut in two" : "whole passes";
        case What::Passes: snprintf(text, sizeof(text), "%d pass%s", s.value, s.value > 1 ? "es" : ""); return text;
        case What::Outlines: return "without Clean outlines";
        case What::Alone: return "every step by itself";
        case What::Speed: snprintf(text, sizeof(text), "Speed x%d", s.value); return text;
        default: return _yours.calibrate > 0 ? "what the others are measured against" : "your settings";
        }
    }

    bool active = false;
    std::vector<Row> rows; // of the last one that was finished
    std::vector<Tried> tried; // the same, every step for itself
    Window yours;

  private:
    struct Found
    {
        Window window;
        double memory = 0.0;
    };

    // Yours at that moment: between the one before and the one after.
    Found Reference(size_t at) const
    {
        Found before, after;
        size_t from = 0, to = 0;

        for (size_t i = at; i-- > 0;)
            if (_steps[i].what == What::Yours && _found[i].window.valid)
            {
                before = _found[i], from = i;
                break;
            }

        for (size_t i = at + 1; i < _steps.size(); ++i)
            if (_steps[i].what == What::Yours && _found[i].window.valid)
            {
                after = _found[i], to = i;
                break;
            }

        if (!before.window.valid)
            return after;

        if (!after.window.valid)
            return before;

        const double t = (double) (at - from) / (double) (to - from);
        before.window.mean += (after.window.mean - before.window.mean) * t;
        before.window.longest += (after.window.longest - before.window.longest) * t;
        before.memory += (after.memory - before.memory) * t;
        return before;
    }

    void Finish()
    {
        rows.clear();
        yours = _found.back().window;

        for (size_t i = 0; i < _steps.size(); ++i)
        {
            const Step& s = _steps[i];

            if (_found[i].window.valid)
            {
                const Found mine = s.what == What::Yours ? _found[i] : Reference(i);
                tried.push_back({ s.what, s.value, (int) i, _found[i].window.mean, _found[i].window.longest, mine.window.mean, mine.window.longest });
            }

            if (s.what == What::Yours || s.what == What::Alone || s.what == What::Best || s.what == What::Mine || !_found[i].window.valid)
                continue;

            const Found mine = Reference(i), other = _found[i];

            if (!mine.window.valid)
                continue;

            Row r;
            r.what = s.what;
            r.value = s.value;
            r.step = (int) i;
            // The step took it away when it is one of your settings, and added it when it is not.
            r.on = s.what == What::Periphery    ? s.value == 0
                   : s.what == What::FirstSmall ? s.value == 0
                   : s.what == What::Share      ? _yours.share > 0
                   : s.what == What::Cut        ? _yours.cut
                   : s.what == What::Passes     ? _yours.passes >= 2
                   : s.what == What::Outlines;
            const Found &with = r.on ? mine : other, &without = r.on ? other : mine;
            r.with = with.window.mean, r.without = without.window.mean;
            r.longWith = with.window.longest, r.longWithout = without.window.longest;

            if (s.builds && with.memory > 0.0 && without.memory > 0.0)
                r.memory = with.memory - without.memory;

            // A pass takes memory: less of it with one more was the game's own coming and going.
            if (s.what == What::Passes && r.memory < 0.0)
                r.memory = 0.0;

            r.with_ = s.what == What::Share        ? std::max(s.value, _yours.share)
                      : s.what == What::Periphery  ? (s.value != 0 ? s.value : _yours.periphery)
                      : s.what == What::FirstSmall ? (s.value != 0 ? s.value : _yours.firstSize)
                                                   : 0;
            if (s.what == What::Periphery)
            {
                r.now = mine.window.mean, r.longNow = mine.window.longest;

                // One of its modes while you have another: against none, like yours, with what has changed since taken off.
                if (s.value != 0 && _yours.periphery != 0)
                    for (size_t k = 0; k < _steps.size(); ++k)
                        if (_steps[k].what == What::Periphery && _steps[k].value == 0 && _found[k].window.valid)
                        {
                            const Found then = Reference(k);
                            r.without = _found[k].window.mean + mine.window.mean - then.window.mean;
                            r.longWithout = _found[k].window.longest + mine.window.longest - then.window.longest;
                            r.memory = other.memory > 0.0 && _found[k].memory > 0.0 ? other.memory - _found[k].memory : 0.0;
                        }
            }

            char text[64];

            switch (s.what)
            {
            case What::Periphery: r.name = std::string("Periphery, ") + PeripheryName(r.with_); break;
            case What::FirstSmall: r.name = r.with_ == 2 ? "First pass at half" : "First pass at two thirds"; break;
            case What::Share:
                r.name = r.with_ == 1 ? "Shared, light" : r.with_ == 2 ? "Shared, medium" : "Shared, strong";
                break;
            case What::Passes:
                snprintf(text, sizeof(text), "%s pass", std::max(_yours.passes, 2) == 3 ? "Third" : "Second");
                r.name = text;
                break;
            case What::Cut: r.name = "Passes cut in two"; break;
            case What::Scale:
                snprintf(text, sizeof(text), "Model at %d%%", s.value);
                r.name = text;
                break;
            case What::Outlines: r.name = "Clean outlines"; break;
            default:
                snprintf(text, sizeof(text), "Speed x%d", s.value);
                r.name = text;
                break;
            }

            rows.push_back(r);
        }
    }

    static const char* PeripheryName(int mode)
    {
        return mode == 1 ? "Quality" : mode == 2 ? "Balanced" : mode == 3 ? "Performance" : "your own";
    }

    Yours _yours;
    std::vector<Step> _steps;
    std::vector<Found> _found;
    size_t _at = 0;
    double _entered = 0.0;
    double _last = 0.0;
    bool _applied = false;
    bool _looking = false;
    bool _picturing = false, _askPictures = false;
};

// How long a frame may take, when something holds the frame rate: the screen's 60 a second, or 30 of them. 0: nothing does.
inline double Budget(double frameMs, double refresh)
{
    if (refresh < 20.0 || frameMs <= 0.0)
        return 0.0;

    const double one = 1000.0 / refresh;
    const double n = std::max(1.0, std::round(frameMs / one));
    return n <= 4.0 && std::fabs(frameMs - n * one) <= 0.05 * n * one ? n * one : 0.0;
}

// One sentence on what helps most here. game: what the game itself takes on the GPU, ms a frame.
// even: the frames come evenly all the same.
inline std::string Advice(const std::vector<Row>& rows, const Window& yours, double game, double budget, int pace, bool even = false)
{
    if (rows.empty() || !yours.valid)
        return "";

    char text[640];
    const double longest = game + yours.longest;

    if (even && budget > 0.0 && longest > budget * 1.02)
    {
        snprintf(text, sizeof(text), DLSSNR_TR("The longest frames take about %.0f ms and have %.1f, but the others make up for it and they come evenly: nothing has to change."), longest,
                 budget);
        return text;
    }

    const bool tooLong = budget > 0.0 && longest > budget * 1.02;
    const Row* best = nullptr;
    double most = 0.3;

    for (const Row& r : rows)
    {
        // What could still be changed: something to tick, a pass to take away, a higher Speed.
        const bool more = r.what == What::Speed ? r.value > pace : r.what == What::Passes ? r.on : !r.on;

        if (!more)
            continue;

        const bool takes = r.what == What::Passes; // taken away
        const double gain = r.what == What::Periphery ? (tooLong ? r.longNow - r.longWith : r.now - r.with)
                            : tooLong ? (takes ? r.longWith - r.longWithout : r.longWithout - r.longWith)
                                    : (takes ? r.with - r.without : r.without - r.with);

        // Speed first where they are close: it costs the least to try.
        if (gain > most * (best != nullptr ? 1.1 : 1.0))
            most = gain, best = &r;
    }

    if (budget > 0.0 && !tooLong)
    {
        snprintf(text, sizeof(text), DLSSNR_TR("Every frame fits in its %.1f ms: nothing has to change."), budget);
        return text;
    }

    if (best == nullptr)
        return tooLong ? "The longest frames do not fit, and nothing left here shortens them: try a lighter Periphery mode, or lower the game's own settings."
                       : "Nothing left here saves much.";

    const std::string what = DLSSNR_TR(best->what == What::Passes ? "one pass less" : best->name.c_str());

    if (tooLong && longest - most > budget * 1.02)
        snprintf(text, sizeof(text), DLSSNR_TR("The longest frames take about %.0f ms and have %.1f. What shortens them most is %s (%.1f ms), and that alone is not enough: about %.0f ms."), longest, budget, what.c_str(), most, longest - most);
    else if (tooLong)
        snprintf(text, sizeof(text), DLSSNR_TR("The longest frames take about %.0f ms and have %.1f. This would make them fit: %s (%.1f ms)."), longest,
                 budget, what.c_str(), most);
    else
        snprintf(text, sizeof(text), DLSSNR_TR("What would save the most: %s (%.1f ms a frame)."), what.c_str(), most);

    return text;
}

// Whether passes that share their work are worth it here. empty: it was not tried.
struct Verdict
{
    std::string text;
    bool worth = false;
};

// refresh: of the screen. budget: what a frame may take, when the frame rate is held; 0 when it is not.
inline Verdict ShareVerdict(const std::vector<Row>& rows, double game, double budget, double refresh, int pace, int passes)
{
    Verdict v;
    const Row* r = nullptr;

    for (const Row& row : rows)
        if (row.what == What::Share)
            r = &row;

    if (r == nullptr)
        return v;

    game = std::max(game, 0.0);
    const double saves = r->without - r->with, longer = r->longWith - r->longWithout;
    const double before = game + r->without, after = game + r->with;

    // A frame for every one of the screen's: a long one shows at once. Where the game draws one in two, with the others made up
    // or shown twice, there is time to catch up.
    const bool everyOne = refresh >= 20.0 && (budget > 0.0 ? budget : before) < 1500.0 / refresh;

    // Not held: what the screen asks for, as long as it is not out of reach.
    if (budget <= 0.0 && refresh >= 20.0)
        for (int n = 1; n <= 4 && budget <= 0.0; ++n)
            if (before <= 1.3 * n * 1000.0 / refresh)
                budget = n * 1000.0 / refresh;

    char why[400];

    if (longer <= 0.2 && saves >= 0.3)
    {
        v.worth = true;
        snprintf(why, sizeof(why), DLSSNR_TR("every frame gets shorter, by %.1f ms on average."), saves);
    }
    else if (saves < 0.3)
        snprintf(why, sizeof(why), DLSSNR_TR("it saves next to nothing%s."), longer > 0.2 ? DLSSNR_TR(", and the longest frame grows") : "");
    else if (budget <= 0.0)
    {
        v.worth = saves >= 0.08 * before;
        snprintf(why, sizeof(why), DLSSNR_TR("%.1f ms less on average, %.1f more on the longest frame."), saves, longer);
    }
    else if (game + r->longWith <= budget)
    {
        v.worth = true;
        snprintf(why, sizeof(why), DLSSNR_TR("it saves %.1f ms, and even the longest frame still fits in %.1f."), saves, budget);
    }
    // With frame generation the frames after a long one make up for a little of it, not for a third of a frame.
    else if (everyOne || game + r->longWith > 1.15 * budget)
        snprintf(why, sizeof(why), DLSSNR_TR("the longest frame grows by %.1f ms and does not fit in %.1f. %.1f less on average does not make up for it."),
                 longer, budget, saves);
    else if (before > 0.92 * budget && after <= 0.92 * budget)
    {
        // The average had no room left to make up for a long frame, and now has.
        v.worth = true;
        snprintf(why, sizeof(why), DLSSNR_TR("the average goes from %.0f to %.0f ms of the %.1f there are. That leaves room for the longer frame."), before,
                 after, budget);
    }
    else if (after > 0.92 * budget)
        snprintf(why, sizeof(why), DLSSNR_TR("the average stays too high for it (%.0f ms of %.1f), and the longest frame grows by %.1f."), after, budget,
                 longer);
    else
        snprintf(why, sizeof(why), DLSSNR_TR("the average has room without it, and the longest frame would grow by %.1f ms."), longer);

    char text[800];
    snprintf(text, sizeof(text), DLSSNR_TR("%s at Speed %d with %d passes: %s"), DLSSNR_TR(v.worth ? "Worth it here," : "Leave it off here,"), pace, passes, why);
    v.text = text;
    return v;
}

// What the pictures say, as text.
inline std::string PictureTable(const std::vector<Row>& rows, double yours, double spread)
{
    if (yours < 0.0)
        return "";

    char text[200];
    snprintf(text, sizeof(text), "How much of the picture is visibly lighter or darker than with DLSS 5 at its best: yours %.0f%%, give or take %.0f\n", yours,
             std::max(spread * 0.5, 1.0));
    std::string all = text;

    for (const Row& r : rows)
        if (r.pictureWith >= 0.0)
        {
            snprintf(text, sizeof(text), "  %-26s without %3.0f%%  with %3.0f%%\n", r.name.c_str(), r.pictureWithout, r.pictureWith);
            all += text;
        }

    return all;
}

// The results as text, for the report and the file beside the recordings.
inline std::string Table(const std::vector<Row>& rows, const Window& yours, const std::string& advice)
{
    if (rows.empty())
        return "";

    char text[192];
    snprintf(text, sizeof(text), "Measured, ms a frame on the GPU: your settings %.2f, longest %.2f\n", yours.mean, yours.longest);
    std::string all = text;

    for (const Row& r : rows)
    {
        snprintf(text, sizeof(text), "  %-26s %s  without %6.2f  with %6.2f  (%+.2f)  longest %6.2f / %6.2f", r.name.c_str(),
                 r.what == What::Speed ? "   " : r.on ? "on " : "off", r.without, r.with, r.with - r.without, r.longWithout, r.longWith);
        all += text;

        if (std::fabs(r.memory) >= 0.05)
        {
            snprintf(text, sizeof(text), "  video memory %+.1f GB", r.memory);
            all += text;
        }

        all += "\n";
    }

    return all + (advice.empty() ? "" : "  " + advice + "\n");
}
} // namespace DlssNrCosts
