#pragma once

// Auto: hold a target frame rate by trading Speed (frames per model run) against model resolution.
//
// Pure logic, no OptiScaler or D3D types, so it can be simulated on its own. It is fed one frame time per
// rendered frame and answers with the settings to run. All settings sit on one ladder, from best looking (level 0)
// to lightest; the priority only decides the order of the rungs.
//
// The frame rate alone cannot show headroom when it is capped (limiter, vsync) at the target, so headroom is
// found by trying: after a while on target, one rung up; if the rate falls, straight back down, and the next
// try waits twice as long.

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <vector>

namespace DlssNrAuto
{

struct Limits
{
    double targetFps = 60.0;
    int priority = 1;    // 0 keep sharpness, 1 keep it clean, 2 balanced
    int maxPace = 2;     // index into the Speed steps: 0 = 1, 1 = 1.25, 2 = 1.5 ... 8 = 3
    int minScale = 60;   // model resolution, percent
    int maxScale = 100;
    bool canScale = true; // false when the model's resolution is not ours to change (pre-SR at full size)

    bool operator==(const Limits&) const = default;
};

struct Level
{
    int pace = 0;
    int scale = 100;
};

enum class State
{
    Measuring,
    OnTarget,
    Lightening,
    Trying,          // one rung up, watching whether it holds
    WaitingForCut,   // a resolution change is due and waits for a moment where it shows less
    AtLimit,         // lightest allowed, still under target
    OtherLimit       // lightening did nothing: something else limits the frame rate
};

class Controller
{
  public:
    static constexpr double kWindow = 0.5;      // seconds per measurement
    static constexpr double kFirstProbe = 4.0;  // seconds on target before trying a faster Speed rung up
    static constexpr double kMaxProbe = 60.0;
    static constexpr double kFirstScaleProbe = 10.0; // a resolution try rebuilds the model: rarer
    static constexpr double kMaxScaleProbe = 240.0;
    static constexpr double kProbeWatch = 4.0;  // a try that holds this long is kept
    static constexpr double kWaitDown = 3.0;    // longest wait for a cut before lowering the resolution
    static constexpr double kWaitUp = 15.0;     // and before raising it
    static constexpr double kOtherHold = 20.0;

    void Start(const Limits& limits, int currentPace, int currentScale)
    {
        _limits = limits;
        Build();
        _level = Nearest(currentPace, currentScale);
        _probeWait.assign(_ladder.size(), 0.0);
        for (int i = 0; i + 1 < Rungs(); ++i)
            _probeWait[i] = FirstWait(i);
        _otherHold = kOtherHold;
        _probing = false;
        _pending = -1;
        _useless = 0;
        _hold = 0.0;
        _fps = 0.0;
        _state = State::Measuring;
        Settle(1.0);
    }

    void SetLimits(const Limits& limits)
    {
        if (limits == _limits)
            return;

        const Level now = Current();
        Start(limits, now.pace, now.scale);
    }

    Level Current() const { return _ladder.empty() ? Level {} : _ladder[_level]; }
    State Now() const { return _state; }
    double Fps() const { return _fps; }
    int Rung() const { return _level; }
    int Rungs() const { return (int) _ladder.size(); }

    // One rendered frame. quiet: a cut, a history reset or a fast turn, where a model rebuild shows least.
    // Returns true when Current() changed.
    bool Frame(double seconds, bool quiet)
    {
        // Loading screens, alt-tab, a debugger: not the game's frame rate.
        if (seconds <= 0.0 || seconds > 0.25)
        {
            _windowTime = 0.0;
            _windowFrames = 0;
            return false;
        }

        _hold = std::max(0.0, _hold - seconds);

        if (_pending >= 0)
        {
            _pendingFor += seconds;
            const bool down = _pending > _level;

            if (quiet || _pendingFor >= (down ? kWaitDown : kWaitUp))
            {
                const int next = _pending;
                _pending = -1;
                return Move(next);
            }
        }

        if (_settle > 0.0)
        {
            _settle -= seconds;
            return false;
        }

        _windowTime += seconds;
        ++_windowFrames;

        if (_windowTime < kWindow)
            return false;

        const double span = _windowTime;
        _fps = _windowFrames / _windowTime;
        _windowTime = 0.0;
        _windowFrames = 0;

        const bool bad = _fps < _limits.targetFps * 0.965;
        const bool good = _fps >= _limits.targetFps * 0.98;

        _badWindows = bad ? _badWindows + 1 : 0;
        _goodTime = good ? _goodTime + span : 0.0;

        if (_probing)
        {
            _probeTime += span;

            if (_badWindows >= 2)
            {
                _probing = false;
                const double cap = IsScaleRung(_level) ? kMaxScaleProbe : kMaxProbe;
                _probeWait[_level] = std::min(_probeWait[_level] * 2.0, cap);
                _pending = -1;
                return Move(std::min(_level + 1, Rungs() - 1));
            }

            if (_probeTime >= kProbeWatch && _badWindows == 0)
            {
                _probing = false;
                _probeWait[_level] = FirstWait(_level);
            }
        }

        if (good)
        {
            _useless = 0;

            if (_goodTime >= 10.0)
                _otherHold = kOtherHold;
        }

        if (_badWindows >= 2)
            return Lighten();

        if (_pending > _level && good)
            _pending = -1; // the dip passed while we waited

        if (_pending >= 0)
        {
            _state = State::WaitingForCut;
            return false;
        }

        _state = _probing ? State::Trying : State::OnTarget;

        if (!_probing && _level > 0 && _goodTime >= _probeWait[_level - 1])
        {
            _goodTime = 0.0;
            return Go(_level - 1);
        }

        return false;
    }

  private:
    bool Lighten()
    {
        if (_hold > 0.0)
        {
            _state = State::OtherLimit;
            return false;
        }

        if (_pending >= 0 && _pending > _level)
        {
            _state = State::WaitingForCut;
            return false;
        }

        _pending = -1;

        // Did the rungs tried so far buy anything? If not, the limit is not the model: give the quality back.
        if (_useless > 0 && _fps >= _fpsBefore * 1.02)
            _useless = 0;

        const bool bottom = _level >= Rungs() - 1;

        if (_useless >= 3 || (_useless > 0 && bottom))
        {
            _useless = 0;
            _hold = _otherHold;
            _otherHold = std::min(_otherHold * 2.0, 160.0);
            _state = State::OtherLimit;
            return Move(_uselessFrom);
        }

        if (bottom)
        {
            _state = State::AtLimit;
            return false;
        }

        if (_useless == 0)
        {
            _uselessFrom = _level;
            _fpsBefore = _fps;
        }

        ++_useless;
        _state = State::Lightening;
        const int step = _fps < _limits.targetFps * 0.8 ? 2 : 1;
        return Go(std::min(_level + step, Rungs() - 1));
    }

    // To another rung: at once if only Speed changes, at a quiet moment if the resolution does.
    bool Go(int next)
    {
        if (_ladder[next].scale == _ladder[_level].scale)
            return Move(next);

        _pending = next;
        _pendingFor = 0.0;
        _state = State::WaitingForCut;
        return false;
    }

    bool Move(int next)
    {
        if (next == _level)
            return false;

        const bool rebuild = _ladder[next].scale != _ladder[_level].scale;

        if (next < _level && _state != State::OtherLimit)
        {
            _probing = true;
            _probeTime = 0.0;
            _state = State::Trying;
        }

        _level = next;
        Settle(rebuild ? 1.5 : 0.75);
        return true;
    }

    // Whether going from rung i+1 up to rung i changes the resolution.
    bool IsScaleRung(int i) const { return i + 1 < Rungs() && _ladder[i].scale != _ladder[i + 1].scale; }

    double FirstWait(int i) const { return IsScaleRung(i) ? kFirstScaleProbe : kFirstProbe; }

    void Settle(double seconds)
    {
        _settle = seconds;
        _windowTime = 0.0;
        _windowFrames = 0;
        _badWindows = 0;
        _goodTime = 0.0;
    }

    void Build()
    {
        std::vector<int> scales;
        const int top = _limits.maxScale;
        const int bottom = std::min(_limits.minScale, top);

        for (int s = top; s > bottom; s -= 10)
            scales.push_back(s);

        scales.push_back(bottom);

        if (!_limits.canScale)
            scales = { 100 };

        const int paces = std::clamp(_limits.maxPace, 0, 8);
        const int lastScale = (int) scales.size() - 1;
        int p = 0;
        int s = 0;
        bool scaleTurn = true;

        _ladder.clear();
        _ladder.push_back({ 0, scales[0] });

        while (p < paces || s < lastScale)
        {
            bool scale;

            if (p >= paces)
                scale = true;
            else if (s >= lastScale)
                scale = false;
            else if (_limits.priority == 0)
                scale = false;
            else if (_limits.priority == 1)
                scale = true;
            else
                scale = scaleTurn;

            scaleTurn = !scaleTurn;

            if (scale)
                ++s;
            else
                ++p;

            _ladder.push_back({ p, scales[s] });
        }
    }

    int Nearest(int pace, int scale) const
    {
        int best = 0;
        int bestGap = 1 << 30;

        for (int i = 0; i < Rungs(); ++i)
        {
            const int gap = std::abs(_ladder[i].pace - pace) * 10 + std::abs(_ladder[i].scale - scale);

            if (gap < bestGap)
            {
                bestGap = gap;
                best = i;
            }
        }

        return best;
    }

    Limits _limits;
    std::vector<Level> _ladder;
    State _state = State::Measuring;
    int _level = 0;
    int _pending = -1;
    int _windowFrames = 0;
    int _badWindows = 0;
    int _useless = 0;
    int _uselessFrom = 0;
    bool _probing = false;
    double _pendingFor = 0.0;
    double _windowTime = 0.0;
    double _settle = 0.0;
    double _goodTime = 0.0;
    double _probeTime = 0.0;
    std::vector<double> _probeWait; // per rung: how long on target before trying it again
    double _otherHold = kOtherHold;
    double _hold = 0.0;
    double _fps = 0.0;
    double _fpsBefore = 0.0;
};

} // namespace DlssNrAuto
