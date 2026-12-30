#pragma once

// How good a frame generation is, from what was shown. Knows nothing of the game nor of the GPU: FGBench.cpp hands it small grey
// pictures of every frame shown and of every frame the game drew, with their times. The tests feed it recordings.
//
// A made-up frame is held against the two drawn ones around it. What is in it has to be in one of them, moved a little: a face that is
// in neither, a doubled edge or a bent wall is not. No other judge is needed, and it is the same for every frame generation.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <vector>

namespace FGJudge
{
struct Shot
{
    double at = 0.0;     // shown: handed over. The game's: when the game began that frame. Seconds
    double given = 0.0;  // the game's: when it handed it over
    double screen = 0.0; // when the screen showed it. 0: not known
    std::vector<uint8_t> px;
    int game = -1;       // the game's frame it is. -1: made up, or not known
};

struct Input
{
    int w = 0, h = 0;
    std::vector<Shot> shown, game; // game: without pictures where only the times are known
    bool made = true;              // false: no frame generation, every frame shown is the game's
};

struct Result
{
    // Rhythm
    double drawnFps = 0.0, shownFps = 0.0;
    double mean = 0.0, p95 = 0.0, p99 = 0.0; // ms from one frame on the screen to the next
    double even = 0.0;                       // part of them within a fifth of the mean
    double same = 0.0;                       // part of the frames that show nothing new while the picture moves
    bool onScreen = false;                   // timed where the screen showed them, not where they were handed over

    // From the start of a frame in the game to that frame on the screen, ms. Below 0: could not be told.
    double latency = -1.0, latency95 = -1.0;

    // The picture of the made-up frames. Below 0: not enough of it moved, or none is made up.
    double wrong = -1.0;  // part of what moves that is in neither of the drawn frames around it
    double floor = -1.0;  // the same asked of the game's own frames: what new scenery and grain alone make of it
    double dirt = -1.0;   // part of what stands still that changed all the same: interface, text, sky
    double detail = -1.0; // fine detail in what moves, next to the drawn frames. 1: as much
    double jumps = -1.0;  // part of the picture whose light or detail goes away and comes back with every made-up frame
    int judged = 0;       // made-up frames looked at
    double moving = 0.0;  // part of the picture that moved in them
};

namespace Inside
{
constexpr int B = 8; // a block, in pixels of the small picture

struct View
{
    const uint8_t* p;
    int w, h;
    int at(int x, int y) const { return p[std::clamp(y, 0, h - 1) * w + std::clamp(x, 0, w - 1)]; }
};

inline std::vector<uint8_t> Half(const std::vector<uint8_t>& a, int w, int h)
{
    const int W = w / 2, H = h / 2;
    std::vector<uint8_t> r((size_t) W * H);

    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x)
            r[(size_t) y * W + x] = (uint8_t) ((a[(size_t) 2 * y * w + 2 * x] + a[(size_t) 2 * y * w + 2 * x + 1] + a[(size_t) (2 * y + 1) * w + 2 * x] +
                                                a[(size_t) (2 * y + 1) * w + 2 * x + 1] + 2) >> 2);
    return r;
}

// How far two pictures are from one another, per pixel; every third pixel is enough.
inline double Apart(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b)
{
    if (a.size() != b.size() || a.empty())
        return 1e9;

    long long s = 0;
    size_t n = 0;

    for (size_t i = 0; i < a.size(); i += 3, ++n)
        s += std::abs((int) a[i] - (int) b[i]);

    return (double) s / (double) n;
}

inline int Sad(const View& a, int ax, int ay, const View& b, int bx, int by, int size, int stop)
{
    int s = 0;

    if (ax >= 0 && ay >= 0 && bx >= 0 && by >= 0 && ax + size <= a.w && bx + size <= b.w && ay + size <= a.h && by + size <= b.h)
    {
        for (int y = 0; y < size && s < stop; ++y)
        {
            const uint8_t* p = a.p + (size_t) (ay + y) * a.w + ax;
            const uint8_t* q = b.p + (size_t) (by + y) * b.w + bx;

            for (int x = 0; x < size; ++x)
                s += std::abs((int) p[x] - (int) q[x]);
        }

        return s;
    }

    for (int y = 0; y < size && s < stop; ++y)
        for (int x = 0; x < size; ++x)
            s += std::abs(a.at(ax + x, ay + y) - b.at(bx + x, by + y));

    return s;
}

struct Found
{
    int x = 0, y = 0; // where the block of the one is in the other
    double off = 0.0; // what is left, per pixel
};

struct Pyramid
{
    const std::vector<uint8_t>* full;
    std::vector<uint8_t> half, quarter;
};

// Where a block of a is in b: coarse to fine, up to about 40 pixels of the small picture away (80 at 1080p, 107 at 1440p).
inline Found Find(const Pyramid& a, const Pyramid& b, int w, int h, int bx, int by)
{
    const View qa { a.quarter.data(), w / 4, h / 4 }, qb { b.quarter.data(), w / 4, h / 4 };
    const View ha { a.half.data(), w / 2, h / 2 }, hb { b.half.data(), w / 2, h / 2 };
    const View fa { a.full->data(), w, h }, fb { b.full->data(), w, h };

    // A few candidates of the coarse look go on: with one, a repeated pattern sends the block to the wrong place.
    struct C { int s, x, y; };
    C best[4] = { { 1 << 30, 0, 0 }, { 1 << 30, 0, 0 }, { 1 << 30, 0, 0 }, { 1 << 30, 0, 0 } };
    const int cx = bx / 4 - 2, cy = by / 4 - 2; // six pixels around the block's own two: more to go by

    for (int y = -10; y <= 10; ++y)
        for (int x = -10; x <= 10; ++x)
        {
            const int s = Sad(qa, cx, cy, qb, cx + x, cy + y, 6, best[3].s) + (std::abs(x) + std::abs(y)) / 2;

            for (int k = 0; k < 4; ++k)
                if (s < best[k].s)
                {
                    for (int m = 3; m > k; --m)
                        best[m] = best[m - 1];

                    best[k] = { s, x, y };
                    break;
                }
        }

    Found f;
    int least = 1 << 30;

    for (const C& c : best)
    {
        if (c.s >= (1 << 30))
            continue;

        int hx = 2 * c.x, hy = 2 * c.y, s = 1 << 30;

        for (int y = 2 * c.y - 1; y <= 2 * c.y + 1; ++y)
            for (int x = 2 * c.x - 1; x <= 2 * c.x + 1; ++x)
                if (const int v = Sad(ha, bx / 2 - 1, by / 2 - 1, hb, bx / 2 - 1 + x, by / 2 - 1 + y, 6, s); v < s)
                    s = v, hx = x, hy = y;

        for (int y = 2 * hy - 1; y <= 2 * hy + 1; ++y)
            for (int x = 2 * hx - 1; x <= 2 * hx + 1; ++x)
                if (const int v = Sad(fa, bx, by, fb, bx + x, by + y, B, least); v < least)
                    least = v, f.x = x, f.y = y;
    }

    // Half a pixel either way: what lies between two pixels is not a fault.
    const auto between = [&](int dx, int dy)
    {
        int s = 0;

        for (int y = 0; y < B; ++y)
            for (int x = 0; x < B; ++x)
            {
                const int X = bx + f.x + x, Y = by + f.y + y;
                s += std::abs(fa.at(bx + x, by + y) - ((fb.at(X, Y) + fb.at(X + dx, Y + dy) + 1) >> 1));
            }

        return s;
    };

    least = std::min({ least, between(1, 0), between(-1, 0), between(0, 1), between(0, -1), between(1, 1), between(-1, -1), between(1, -1), between(-1, 1) });
    f.off = (double) least / (B * B);
    return f;
}

inline double Mean(const View& v, int bx, int by)
{
    int s = 0;

    for (int y = 0; y < B; ++y)
        for (int x = 0; x < B; ++x)
            s += v.at(bx + x, by + y);

    return (double) s / (B * B);
}

inline double Fine(const View& v, int bx, int by)
{
    int s = 0;

    for (int y = 0; y < B; ++y)
        for (int x = 0; x < B; ++x)
            s += std::abs(4 * v.at(bx + x, by + y) - v.at(bx + x - 1, by + y) - v.at(bx + x + 1, by + y) - v.at(bx + x, by + y - 1) - v.at(bx + x, by + y + 1));

    return (double) s / (4 * B * B);
}

inline double Part(std::vector<double> v, double part)
{
    if (v.empty())
        return 0.0;

    const size_t k = std::min(v.size() - 1, (size_t) std::ceil(part * (double) v.size()) - (part > 0.0 ? 1 : 0));
    std::nth_element(v.begin(), v.begin() + k, v.end());
    return v[k];
}
} // namespace Inside

struct Sums
{
    double moving = 0.0, wrong = 0.0, still = 0.0, dirt = 0.0, fineIn = 0.0, fineAround = 0.0, jumps = 0.0, seen = 0.0;
};

// One made-up frame between the drawn ones around it.
inline void Judge(const std::vector<uint8_t>& before, const std::vector<uint8_t>& made, const std::vector<uint8_t>& after, int w, int h, Sums& sums)
{
    using namespace Inside;
    const auto up = [&](const std::vector<uint8_t>& f)
    {
        Pyramid p { &f, Half(f, w, h), {} };
        p.quarter = Half(p.half, w / 2, h / 2);
        return p;
    };
    const Pyramid pa = up(before), pg = up(made), pb = up(after);
    const View a { before.data(), w, h }, g { made.data(), w, h }, b { after.data(), w, h };

    for (int y = B; y + 2 * B <= h; y += B)
        for (int x = B; x + 2 * B <= w; x += B)
        {
            const double change = (double) Sad(a, x, y, b, x, y, B, 1 << 30) / (B * B);
            const double off = (double) Sad(a, x, y, g, x, y, B, 1 << 30) / (B * B), off2 = (double) Sad(b, x, y, g, x, y, B, 1 << 30) / (B * B);
            sums.seen += 1.0;

            if (change < 1.2)
            {
                // Nothing happens here from one to the other, so nothing may happen between them.
                sums.still += 1.0;

                if (std::min(off, off2) > change + 2.5)
                    sums.dirt += 1.0;

                if (const double l = Mean(g, x, y), la = Mean(a, x, y), lb = Mean(b, x, y); std::min(std::fabs(l - la), std::fabs(l - lb)) > 2.0)
                    sums.jumps += 1.0;

                continue;
            }

            const double fine = Fine(g, x, y);
            const Found fa = Find(pg, pa, w, h, x, y), fb = Find(pg, pb, w, h, x, y);
            const Found& f = fa.off <= fb.off ? fa : fb;
            const View& from = fa.off <= fb.off ? a : b;
            sums.moving += 1.0;

            // What is left once it is found, against how much there is in the block to be wrong about.
            const double there = std::max(Fine(from, x + f.x, y + f.y), fine);

            if (f.off > 3.5 + 0.35 * there)
                sums.wrong += 1.0;

            // Detail only where it was found in both: elsewhere it says something about the scenery that comes into view.
            if (fa.off < 6.0 && fb.off < 6.0)
            {
                const double around = 0.5 * (Fine(a, x + fa.x, y + fa.y) + Fine(b, x + fb.x, y + fb.y));
                sums.fineIn += fine, sums.fineAround += around;
                const double l = Mean(g, x, y), la = Mean(a, x + fa.x, y + fa.y), lb = Mean(b, x + fb.x, y + fb.y);

                if (std::min(std::fabs(l - la), std::fabs(l - lb)) > 2.5 || (around > 2.0 && fine < 0.55 * around))
                    sums.jumps += 1.0;
            }
        }
}

// The pictures of the game are not to be had (its own frame generation makes the frames): every so many is a drawn one, and the drawn
// ones are the sharp ones. In stretches, for the count slips when one is left out.
inline void Guess(std::vector<Shot>& shown, double times, int w, int h)
{
    using namespace Inside;
    const int m = (int) std::lround(times);

    if (m < 2 || m > 6)
        return;

    std::vector<double> fine(shown.size(), 0.0);

    for (size_t i = 0; i < shown.size(); ++i)
    {
        if (shown[i].px.empty())
            continue;

        const View v { shown[i].px.data(), w, h };

        for (int y = B; y + 2 * B <= h; y += 2 * B)
            for (int x = B; x + 2 * B <= w; x += 2 * B)
                fine[i] += Fine(v, x, y);
    }

    int game = 0;
    const size_t stretch = (size_t) m * 6;

    for (size_t from = 0; from + stretch <= shown.size(); from += stretch)
    {
        std::vector<double> sum((size_t) m, 0.0);

        for (size_t i = from; i < from + stretch; ++i)
            sum[(i - from) % m] += fine[i];

        const size_t best = (size_t) (std::max_element(sum.begin(), sum.end()) - sum.begin());
        double next = 0.0;

        for (size_t k = 0; k < sum.size(); ++k)
            if (k != best)
                next = std::max(next, sum[k]);

        ++game; // nothing is held against a frame of the stretch before

        if (sum[best] > 1.03 * next)
            for (size_t i = from + best; i < from + stretch; i += m)
                shown[i].game = ++game;
    }
}

// Which of the frames shown the game drew: the ones that are its own pictures. most: made-up frames looked at, at most.
inline Result Run(Input& in, int most = 90)
{
    using namespace Inside;
    Result r;
    auto& shown = in.shown;
    auto& game = in.game;

    if (shown.size() < 10)
        return r;

    const auto when = [](const Shot& s) { return s.screen > 0.0 ? s.screen : s.at; };
    r.onScreen = std::count_if(shown.begin(), shown.end(), [](const Shot& s) { return s.screen > 0.0; }) > (long long) (shown.size() * 9 / 10);
    std::vector<double> gaps, apart;

    // The screen does not say it of every frame. The others: as long after they were handed over as those around them.
    if (r.onScreen)
    {
        double wait = 0.0;

        for (const Shot& s : shown)
            if (s.screen > 0.0)
            {
                wait = s.screen - s.at;
                break;
            }

        for (Shot& s : shown)
            if (s.screen > 0.0)
                wait = s.screen - s.at;
            else
                s.screen = s.at + wait;
    }
    else
        for (Shot& s : shown)
            s.screen = 0.0;

    for (size_t i = 1; i < shown.size(); ++i)
    {
        gaps.push_back(std::max(0.0, (r.onScreen ? when(shown[i]) - when(shown[i - 1]) : shown[i].at - shown[i - 1].at) * 1000.0));
        apart.push_back(shown[i].px.empty() ? 0.0 : Apart(shown[i].px, shown[i - 1].px));
    }

    double sum = 0.0;

    for (const double g : gaps)
        sum += g;

    r.mean = sum / (double) gaps.size();
    r.shownFps = r.mean > 0.0 ? 1000.0 / r.mean : 0.0;
    r.p95 = Part(gaps, 0.95), r.p99 = Part(gaps, 0.99);
    r.even = (double) std::count_if(gaps.begin(), gaps.end(), [&](double g) { return std::fabs(g - r.mean) <= 0.2 * r.mean; }) / (double) gaps.size();

    if (game.size() >= 2 && game.back().at > game.front().at)
        r.drawnFps = (double) (game.size() - 1) / (game.back().at - game.front().at);

    const double step = Part(apart, 0.75); // the half of them may be repeats

    if (step > 0.4)
        r.same = (double) std::count_if(apart.begin(), apart.end(), [&](double a) { return a < 0.15 * step; }) / (double) apart.size();

    // The game's own frames among those shown.
    size_t from = 0;
    std::vector<double> late;
    const bool pictures = std::any_of(game.begin(), game.end(), [](const Shot& s) { return !s.px.empty(); });

    if (!in.made)
    {
        // Without frame generation each is its own.
        r.drawnFps = r.shownFps;

        for (size_t i = 0; i < shown.size(); ++i)
        {
            shown[i].game = (int) i;

            if (shown[i].given > 0.0)
                late.push_back((when(shown[i]) - shown[i].given) * 1000.0);
        }
    }
    else if (!pictures)
        Guess(shown, r.drawnFps > 0.0 ? r.shownFps / r.drawnFps : 0.0, in.w, in.h);

    for (size_t k = 0; in.made && k < game.size(); ++k)
    {
        if (game[k].px.empty())
            continue;

        double least = 1e9, next = 1e9;
        size_t at = 0;

        for (size_t i = from; i < shown.size() && shown[i].at < game[k].given + 0.4; ++i)
        {
            if (shown[i].at < game[k].given - 0.0005 || shown[i].px.empty())
                continue;

            const double a = Apart(shown[i].px, game[k].px);

            // One that shows nothing new is no other candidate: the first of the two is it.
            const bool again = least < 1e8 && Apart(shown[i].px, shown[at].px) < 0.3;

            if (a < least - 0.05)
                next = again ? next : least, least = a, at = i;
            else if (!again)
                next = std::min(next, a);
        }

        // One picture is clearly it. When nothing moves they are all alike, and none is.
        if (least < 1e8 && (least < 0.35 * next || (least < 0.8 && next > 1.6 * least + 0.3)))
        {
            shown[at].game = (int) k;
            from = at + 1;
            late.push_back((when(shown[at]) - game[k].at) * 1000.0);
        }
    }

    if (late.size() >= 20)
    {
        double all = 0.0;

        for (const double l : late)
            all += l;

        r.latency = all / (double) late.size(), r.latency95 = Part(late, 0.95);
    }

    // The made-up ones: between two of the game's that follow one another.
    struct Case { size_t a, g, b; };
    std::vector<Case> cases;

    for (size_t i = 0; i < shown.size(); ++i)
    {
        if (shown[i].game < 0)
            continue;

        size_t j = i + 1;

        while (j < shown.size() && shown[j].game < 0 && j - i <= 6)
            ++j;

        if (j >= shown.size() || shown[j].game != shown[i].game + 1)
            continue;

        for (size_t g = i + 1; g < j; ++g)
            if (!shown[g].px.empty() && !shown[i].px.empty() && !shown[j].px.empty())
            {
                // One of the two again is no picture to judge: it counts as a repeat, above.
                const double way = Apart(shown[i].px, shown[j].px);

                if (way < 0.4 || std::min(Apart(shown[g].px, shown[i].px), Apart(shown[g].px, shown[j].px)) > 0.1 * way)
                    cases.push_back({ i, g, j });
            }
    }

    // The ones where the most moves say the most, but the calm ones count as well: evenly over the measure.
    Sums s;
    const size_t every = std::max<size_t>(1, (cases.size() + most - 1) / (size_t) most);

    for (size_t k = 0; k < cases.size(); k += every)
    {
        Judge(shown[cases[k].a].px, shown[cases[k].g].px, shown[cases[k].b].px, in.w, in.h, s);
        ++r.judged;
    }

    // The same question about frames the game did draw, between the one before and the one after: twice the way, so it is asked for
    // more than of the made-up ones.
    if (r.judged >= 10)
    {
        std::vector<Case> own;
        int last[2] = { -1, -1 };

        for (size_t i = 0; i < shown.size(); ++i)
        {
            if (shown[i].game < 0 || shown[i].px.empty())
                continue;

            if (last[0] >= 0 && shown[last[1]].game == shown[last[0]].game + 1 && shown[i].game == shown[last[1]].game + 1)
                own.push_back({ (size_t) last[0], (size_t) last[1], i });

            last[0] = last[1], last[1] = (int) i;
        }

        Sums o;
        const size_t step2 = std::max<size_t>(1, own.size() / 25);

        for (size_t k = 0; k < own.size(); k += step2)
            Judge(shown[own[k].a].px, shown[own[k].g].px, shown[own[k].b].px, in.w, in.h, o);

        if (o.moving > 0.08 * o.seen && o.moving > 0.0)
            r.floor = o.wrong / o.moving;
    }

    if (r.judged >= 10)
    {
        r.moving = s.moving / std::max(s.seen, 1.0);

        if (r.moving > 0.08)
        {
            r.wrong = s.wrong / s.moving;
            r.detail = s.fineAround > 0.0 ? s.fineIn / s.fineAround : -1.0;
            r.jumps = s.jumps / s.seen;
        }

        if (s.still > 0.03 * s.seen)
            r.dirt = s.dirt / s.still;
    }

    return r;
}
} // namespace FGJudge
