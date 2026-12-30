#pragma once

// Measure smoothness (Test tools): some minutes of play, frame by frame, and at the end how even they were, every hitch
// with what was going on at that moment, and whether they come in a rhythm. The mark "smooth" on screen looks at the
// usual long and short frames of the last two seconds; a single late one goes by unseen there, and is what this is for.
// Works with DLSS 5 off too, so that the two can be compared. Nothing is allocated or written while it runs.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace DlssNr
{

class Smoothness
{
  public:
    enum Flag : uint16_t
    {
        Menu = 1,        // the menu was open
        Built = 2,       // a model was built
        Paced = 4,       // Auto, or a hand, changed Speed
        VideoFull = 8,   // hardly any video memory left
        Held = 16,       // DLSS 5 left the frame alone (safe start)
    };

    struct Frame
    {
        double at = 0.0;     // seconds since the start
        float ms = 0.0f;     // from the frame before to this one
        float ours = 0.0f;   // of that, how long our own code kept the game's thread
        float gpu = 0.0f;    // what DLSS 5 and its effects took on the GPU, two or three frames ago
        float readMb = 0.0f; // read from the disk by the game since the frame before
        float speed = 0.0f;  // how fast the view moves, pixels
        float load = -1.0f;
        float video = 0.0f; // GB in use
        float pace = 0.0f;  // Speed; 0 with DLSS 5 off
        uint8_t kind = 0;   // 0 no DLSS 5, 1 a whole run, 2 between two runs, 4 first pass, 5 last pass, 6 middle pass
        uint16_t flags = 0;
    };

    void Start(double seconds)
    {
        _frames.clear();
        _frames.reserve((size_t) (seconds * 260.0));
        _shown.clear();
        _shown.reserve((size_t) (seconds * 520.0));
        _screen.clear();
        _screen.reserve((size_t) (seconds * 520.0));
        _reckoned.clear();
        _reckoned.reserve((size_t) (seconds * 520.0));
        _synced = 0;
        _length = seconds;
        _running = true;
    }

    void Stop() { _running = false; }
    bool Running() const { return _running; }
    double Length() const { return _length; }

    // The render thread, once a frame of the game's. False once the time is up.
    bool Add(const Frame& f)
    {
        if (_frames.size() < _frames.capacity())
            _frames.push_back(f);

        return f.at < _length;
    }

    // Any thread that presents: seconds since the start, and to which swapchain.
    // synced: it waits for the screen's next refresh.
    void Shown(double at, const void* where, bool synced)
    {
        if (_shown.size() < _shown.capacity())
            _shown.push_back({ at, where }), _synced += synced ? 1 : 0;
    }

    // Right after it: the last picture the screen itself says it has shown, and at which of its refreshes. When a frame was handed over
    // is not when it was seen.
    void Screen(double at, const void* where, uint32_t picture, uint32_t refresh)
    {
        if (_screen.size() < _screen.capacity() && (_screen.empty() || _screen.back().picture != picture || _screen.back().where != where))
            _screen.push_back({ at, where, picture, refresh });
    }

    // Where the screen says nothing: with V-Sync every picture waits for a refresh of its own, in turn. next: the first refresh after it
    // was handed over, counted as Windows counts them.
    void Reckon(double at, const void* where, uint32_t next)
    {
        if (_reckoned.size() >= _reckoned.capacity())
            return;

        const bool goes = !_reckoned.empty() && _reckoned.back().where == where;
        const uint32_t last = goes ? _reckoned.back().refresh : next - 1;
        // No more than a few can wait in line.
        const uint32_t due = last + 1 > next + 3 ? next : std::max(next, last + 1);
        _reckoned.push_back({ at, where, goes ? _reckoned.back().picture + 1 : 1, due });
    }

    std::string Report() const
    {
        std::string text;
        auto line = [&text](const char* format, auto... args)
        {
            char buffer[512];
            snprintf(buffer, sizeof(buffer), format, args...);
            text += buffer;
            text += "\n";
        };

        // Loading, the game left for another window: not its rhythm.
        std::vector<size_t> played;
        double away = 0.0;
        int pauses = 0;

        for (size_t i = 1; i < _frames.size(); ++i)
        {
            if (_frames[i].ms > 1000.0f)
                away += _frames[i].ms / 1000.0, ++pauses;
            else
                played.push_back(i);
        }

        if (played.size() < 200)
        {
            line("Not enough frames to say anything (%u).", (unsigned) played.size());
            return text;
        }

        std::vector<float> sorted;
        double sum = 0.0;

        for (size_t i : played)
            sorted.push_back(_frames[i].ms), sum += _frames[i].ms;

        std::sort(sorted.begin(), sorted.end());
        const double usual = sorted[sorted.size() / 2];
        auto low = [&sorted](double share)
        {
            const size_t n = std::max<size_t>((size_t) std::ceil(sorted.size() * share), 1);
            double s = 0.0;

            for (size_t i = 0; i < n; ++i)
                s += sorted[sorted.size() - 1 - i];

            return 1000.0 * n / s;
        };
        size_t close = 0;

        for (float v : sorted)
            close += std::fabs(v - usual) <= usual * 0.1 ? 1 : 0;

        line("Measured: %.1f minutes of play, %u frames%s", sum / 60000.0, (unsigned) played.size(),
             pauses > 0 ? "" : ", no pause");

        if (pauses > 0)
            line("Left out: %d pause(s), %.1f s (loading, or another window)", pauses, away);

        line("Frame rate: %.1f fps on average, slowest 1%% %.1f fps, slowest 0.1%% %.1f fps", 1000.0 * played.size() / sum, low(0.01),
             low(0.001));
        line("Frame time: usually %.1f ms, longest %.1f ms, %.1f%% of the frames within a tenth of the usual", usual, sorted.back(),
             100.0 * close / sorted.size());

        // A hitch: longer than the frames around it by a fifth and by five milliseconds.
        std::vector<Hitch> hitches;

        for (size_t p = 0; p < played.size(); ++p)
        {
            const Frame& f = _frames[played[p]];
            float beside[31];
            int n = 0;

            for (int d = -15; d <= 15; ++d)
                if ((long long) p + d >= 0 && p + d < played.size())
                    beside[n++] = _frames[played[p + d]].ms;

            std::nth_element(beside, beside + n / 2, beside + n);
            const float around = beside[n / 2];

            if (f.ms > around * 1.2f && f.ms > around + 5.0f)
                hitches.push_back({ played[p], around });
        }

        int slight = 0, clear = 0, large = 0;

        for (const Hitch& h : hitches)
        {
            const float r = _frames[h.frame].ms / h.around;
            (r < 1.5f ? slight : r < 2.0f ? clear : large) += 1;
        }

        const double minutes = sum / 60000.0;
        line("Hitches: %u (%.1f a minute): %d slight, %d clear (half as long again), %d large (twice as long or more)",
             (unsigned) hitches.size(), hitches.size() / minutes, slight, clear, large);
        std::vector<Hitch> plain;

        for (const Hitch& h : hitches)
            if (_frames[h.frame].ms >= h.around * 1.5f)
                plain.push_back(h);

        const std::string beat = Beat(plain);
        line("Rhythm: %s", beat.empty() ? Rhythm(hitches).c_str() : beat.c_str());

        // What each kind of frame takes, so that an uneven turn of heavy and light ones shows.
        static const char* kKinds[] = { "without DLSS 5", "with the whole model", "between two runs", "", "with the first pass",
                                        "with the last pass", "with the middle pass", "with the first pass, second half",
                                        "with the last pass, first half", "with the middle pass, second half" };
        for (int k = 0; k < 10; ++k)
        {
            double s = 0.0, late = 0.0;
            size_t n = 0;

            for (size_t i : played)
                if (_frames[i].kind == k)
                    s += _frames[i].ms, ++n;

            for (const Hitch& h : hitches)
                late += _frames[h.frame].kind == k ? 1.0 : 0.0;

            if (n > 20 && k != 3)
                line("  frames %s: %.1f ms on average, a hitch in %.2f%% of them", kKinds[k], s / n, 100.0 * late / n);
        }

        // Why, as far as it can be told.
        int why[kCauses] {};
        double ours = 0.0, oursMost = 0.0;

        for (size_t i : played)
            ours += _frames[i].ours, oursMost = std::max(oursMost, (double) _frames[i].ours);

        for (const Hitch& h : hitches)
        {
            const uint32_t c = Causes(h);

            for (int k = 0; k < kCauses; ++k)
                why[k] += (c >> k) & 1;
        }

        line("Our own code on the game's thread: %.2f ms a frame on average, %.2f ms at most", ours / played.size(), oursMost);

        if (!hitches.empty())
        {
            line("What was going on at the hitches (one can count twice):");

            // Half the frames have the disk or a full memory about them: it means something only when hitches have it more.
            int ordinary[kCauses] {};
            int looked = 0;

            for (size_t p = 0; p < played.size(); p += 5)
            {
                const uint32_t c = Causes({ played[p], _frames[played[p]].ms });
                ++looked;

                for (int k = 0; k < kCauses; ++k)
                    ordinary[k] += (c >> k) & 1;
            }

            for (int k = 0; k < kCauses; ++k)
            {
                if (why[k] == 0)
                    continue;

                const double here = 100.0 * why[k] / hitches.size(), usually = 100.0 * ordinary[k] / std::max(looked, 1);
                line("  %3d  %s: %.0f%% of the hitches, %.0f%% of any frames%s", why[k], CauseText(k), here, usually,
                     k == kCauses - 1 ? "" : here > usually * 1.5 + 5.0 ? " -- linked" : " -- no link");
            }

            line("The longest ones:");
            std::vector<Hitch> longest = hitches;
            std::sort(longest.begin(), longest.end(), [this](const Hitch& a, const Hitch& b)
                      { return _frames[a.frame].ms - a.around > _frames[b.frame].ms - b.around; });

            if (longest.size() > 30)
                longest.resize(30);

            std::sort(longest.begin(), longest.end(), [](const Hitch& a, const Hitch& b) { return a.frame < b.frame; });

            for (const Hitch& h : longest)
            {
                const Frame& f = _frames[h.frame];
                std::string what;
                const uint32_t c = Causes(h);

                for (int k = 0; k < kCauses; ++k)
                    if ((c >> k) & 1)
                        what += (what.empty() ? "" : "; ") + std::string(CauseText(k));

                line("  %2d:%04.1f  %5.1f ms instead of %.1f, ours %.1f, DLSS 5 on the GPU %.1f, x%.0f, load %.0f%%, %.1f GB, disk %.1f MB: %s",
                     (int) (f.at / 60.0), std::floor(std::fmod(f.at, 60.0) * 10.0) / 10.0, f.ms, h.around, f.ours, f.gpu, f.pace, f.load, f.video, f.readMb,
                     what.c_str());
            }
        }

        size_t small_ = 0;

        for (float v : sorted)
            small_ += v > usual + 3.0 ? 1 : 0;

        line("Frames that came three milliseconds late or more: %u, one every %.0f s", (unsigned) small_, small_ > 0 ? sum / 1000.0 / small_ : 0.0);
        ShownReport(line);
        ScreenReport(line, usual);
        return text;
    }

    // Every frame, for a closer look.
    std::string Table() const
    {
        std::string text = "s,ms,ours_ms,dlss5_gpu_ms,disk_mb,view_px,load,video_gb,speed,kind,flags\n";
        text.reserve(_frames.size() * 72);
        char b[200];

        for (const Frame& f : _frames)
        {
            snprintf(b, sizeof(b), "%.4f,%.3f,%.3f,%.2f,%.3f,%.1f,%.0f,%.2f,%.2f,%d,%d\n", f.at, f.ms, f.ours, f.gpu, f.readMb,
                     f.speed, f.load, f.video, f.pace, (int) f.kind, (int) f.flags);
            text += b;
        }

        return text;
    }

  private:
    struct Hitch
    {
        size_t frame;
        float around; // the usual length just there
    };

    static constexpr int kCauses = 9;

    static const char* CauseText(int k)
    {
        static const char* kText[kCauses] = { "our own code held the frame up",
                                              "Speed had just changed",
                                              "DLSS 5 took longer than usual on the GPU",
                                              "a model was being built",
                                              "the video memory was full",
                                              "the game was reading from the disk",
                                              "a fast turn of the view",
                                              "the menu was open",
                                              "nothing of ours: the game, Windows or another program" };
        return kText[k];
    }

    uint32_t Causes(const Hitch& h) const
    {
        const Frame& f = _frames[h.frame];
        uint32_t c = 0;
        double gpu = 0.0, read = 0.0;
        int n = 0;
        uint16_t flags = 0;

        // The frames just before, and for the GPU's time those just after: it is known late.
        for (size_t i = h.frame > 60 ? h.frame - 60 : 0; i < h.frame; ++i)
            if (_frames[i].gpu > 0.0f)
                gpu += _frames[i].gpu, ++n;

        for (size_t i = h.frame > 3 ? h.frame - 3 : 0; i <= h.frame; ++i)
            read += _frames[i].readMb, flags |= _frames[i].flags;

        float most = 0.0f, usual = 0.0f;

        for (size_t i = h.frame; i < std::min(h.frame + 4, _frames.size()); ++i)
            most = std::max(most, _frames[i].gpu);

        for (size_t i = h.frame > 60 ? h.frame - 60 : 0; i < h.frame; ++i)
            usual = std::max(usual, _frames[i].gpu);

        const float late = f.ms - h.around;
        c |= f.ours > std::max(2.0f, late * 0.4f) ? 1u << 0 : 0u;
        c |= (flags & Paced) != 0 ? 1u << 1 : 0u;
        c |= n > 10 && most > usual + 3.0f ? 1u << 2 : 0u;
        c |= (flags & Built) != 0 ? 1u << 3 : 0u;
        c |= (flags & VideoFull) != 0 ? 1u << 4 : 0u;
        c |= read > 1.0 ? 1u << 5 : 0u;
        c |= f.speed > 20.0f ? 1u << 6 : 0u;
        c |= (flags & Menu) != 0 ? 1u << 7 : 0u;
        return c != 0 ? c : 1u << 8;
    }

    // One clock among the clear hitches, whatever else there is between: at least four of them, on every beat but one in four.
    std::string Beat(const std::vector<Hitch>& hitches) const
    {
        const double end = _frames.empty() ? 0.0 : _frames.back().at;
        double best = 0.0, period = 0.0, first = 0.0;

        for (size_t i = 0; i < hitches.size(); ++i)
        {
            for (size_t j = i + 1; j < hitches.size(); ++j)
            {
                const double p = _frames[hitches[j].frame].at - _frames[hitches[i].frame].at;

                if (p < 5.0 || p > end / 3.0)
                    continue;

                int beats = 0, kept = 0;
                const double from = std::fmod(_frames[hitches[i].frame].at, p);

                for (double at = from; at < end; at += p)
                {
                    ++beats;
                    kept += std::any_of(hitches.begin(), hitches.end(),
                                        [&](const Hitch& h) { return std::fabs(_frames[h.frame].at - at) < std::min(0.02 * p, 0.6); })
                                ? 1
                                : 0;
                }

                // Of a clock and its half, the slower one that explains as much.
                if (kept >= 4 && kept * 4 >= beats * 3 && kept - 0.001 * p > best)
                    best = kept - 0.001 * p, period = p, first = from;
            }
        }

        if (period <= 0.0)
            return {};

        char b[160];
        snprintf(b, sizeof(b), "clear hitches come one every %.0f s, from %d:%04.1f on: something with a clock, often another program",
                 period, (int) (first / 60.0), std::fmod(first, 60.0));
        return b;
    }

    std::string Rhythm(const std::vector<Hitch>& hitches) const
    {
        if (hitches.size() < 6)
            return "too few to tell";

        std::vector<double> gaps;

        for (size_t i = 1; i < hitches.size(); ++i)
            gaps.push_back(_frames[hitches[i].frame].at - _frames[hitches[i - 1].frame].at);

        std::vector<double> sorted = gaps;
        std::sort(sorted.begin(), sorted.end());
        const double usual = sorted[sorted.size() / 2];
        size_t same = 0;

        for (double g : gaps)
            same += usual > 0.2 && std::fabs(g - usual) < usual * 0.12 ? 1 : 0;

        char b[96];

        if (same * 10 >= gaps.size() * 6)
            snprintf(b, sizeof(b), "regular, one every %.1f s", usual);
        else
            snprintf(b, sizeof(b), "irregular, no clock behind them");

        return b;
    }

    // The frames as they were handed to the screen, those of frame generation included.
    template <typename Line> void ShownReport(Line&& line) const
    {
        // The screen's own swapchain: the one that gets the most.
        const void* screen = nullptr;
        size_t most = 0;

        for (size_t i = 0; i < _shown.size() && i < 16; ++i)
        {
            const size_t n = std::count_if(_shown.begin(), _shown.end(), [&](const auto& s) { return s.where == _shown[i].where; });

            if (n > most)
                most = n, screen = _shown[i].where;
        }

        std::vector<double> gaps;
        double before = -1.0;

        for (const auto& s : _shown)
        {
            if (s.where != screen)
                continue;

            if (const double g = (s.at - before) * 1000.0; before >= 0.0 && g < 1000.0)
                gaps.push_back(g);

            before = s.at;
        }

        if (gaps.size() < 200)
        {
            line("Frames handed to the screen: not measured");
            return;
        }

        std::vector<double> sorted = gaps;
        std::sort(sorted.begin(), sorted.end());
        double sum = 0.0;

        for (double g : gaps)
            sum += g;

        const double usual = sum / gaps.size();
        size_t even = 0, late = 0, tight = 0;

        for (double g : gaps)
        {
            even += std::fabs(g - usual) <= usual * 0.25 ? 1 : 0;
            late += g > usual * 1.6 ? 1 : 0;
            tight += g < usual * 0.4 ? 1 : 0;
        }

        const bool synced = _synced * 2 > _shown.size();

        // XeFG: both at once. The screen shows them one after the other, if it is asked to wait for its refreshes.
        if (tight * 5 > gaps.size() * 2)
        {
            line("Frames handed to the screen, frame generation included: %.1f a second, two at a time. %s", 1000.0 / usual,
                 synced ? "V-Sync spaces them: how even they are is said below" : "V-Sync is OFF: they are seen as one, and frame generation is worth nothing");
            return;
        }

        line("Frames handed to the screen, frame generation included: %.1f a second, %.1f%% evenly spaced, %.2f%% late, %.2f%% right "
             "behind another, longest gap %.1f ms",
             1000.0 / usual, 100.0 * even / gaps.size(), 100.0 * late / gaps.size(), 100.0 * tight / gaps.size(), sorted.back());
    }

    // What the screen says: a picture that stays for more refreshes than the others is what is seen as a small jerk.
    template <typename Line> void ScreenReport(Line&& line, double usualMs) const
    {
        const bool told = _screen.size() > 200;
        const auto& _screen = told ? this->_screen : _reckoned;
        std::vector<double> per;

        for (size_t i = 1; i < _screen.size(); ++i)
            if (const auto &a = _screen[i - 1], &b = _screen[i]; a.where == b.where && b.picture > a.picture && b.refresh >= a.refresh && b.at - a.at < 1.0)
                per.push_back((double) (b.refresh - a.refresh) / (double) (b.picture - a.picture));

        if (per.size() < 200)
        {
            line("On the screen itself: not known, neither the screen nor Windows says when a picture is shown");
            return;
        }

        std::sort(per.begin(), per.end());
        const double usual = std::max(1.0, std::round(per[per.size() / 2]));
        struct Miss
        {
            double at;
            int refreshes;
        };
        std::vector<Miss> misses;
        double behind = 0.0, seconds = 0.0;
        int most = 0;

        for (size_t i = 1; i < _screen.size(); ++i)
        {
            const auto &a = _screen[i - 1], &b = _screen[i];

            if (a.where != b.where || b.picture <= a.picture || b.refresh < a.refresh || b.at - a.at >= 1.0)
            {
                behind = 0.0;
                continue;
            }

            seconds += b.at - a.at;
            // It is told late now and then, and made up for with the next one.
            behind += (double) (b.refresh - a.refresh) - usual * (double) (b.picture - a.picture);

            if (behind >= 1.0)
                misses.push_back({ b.at, (int) behind }), most = std::max(most, (int) behind), behind = 0.0;
            else if (behind < -1.0)
                behind = -1.0;
        }

        line("On the screen%s: a picture every %.0f refresh(es), V-Sync %s; %u times one stayed too long (%.1f a minute), %d refresh(es) at most", told ? " itself" : ", reckoned from its refreshes", usual,
             _synced * 2 > _shown.size() ? "on" : "OFF", (unsigned) misses.size(), misses.size() * 60.0 / std::max(seconds, 1.0), most);

        for (size_t i = 0; i < misses.size() && i < 40; ++i)
        {
            // The longest frame of the game's just before: it takes two or three to get there.
            const Frame* slow = nullptr;

            for (const Frame& f : _frames)
                if (f.at > misses[i].at - 0.16 && f.at < misses[i].at + 0.01 && (slow == nullptr || f.ms > slow->ms))
                    slow = &f;

            if (slow != nullptr)
                line("  %2d:%04.1f  %d refresh(es) too long; the game's longest frame before it %.1f ms (usually %.1f), ours %.1f, DLSS 5 %.1f, load %.0f%%, disk %.1f MB%s",
                     (int) (misses[i].at / 60.0), std::floor(std::fmod(misses[i].at, 60.0) * 10.0) / 10.0, misses[i].refreshes, slow->ms, usualMs, slow->ours, slow->gpu,
                     slow->load, slow->readMb, slow->ms < usualMs + 2.0 ? ": the game was on time" : "");
        }
    }

    std::vector<Frame> _frames;
    struct OnScreen
    {
        double at;
        const void* where;
        uint32_t picture, refresh;
    };

    std::vector<OnScreen> _screen, _reckoned;
    size_t _synced = 0;
    struct ShownAt
    {
        double at;
        const void* where;
    };

    std::vector<ShownAt> _shown;
    double _length = 300.0;
    bool _running = false;
};

} // namespace DlssNr
