#pragma once

// Auto: hold a target frame rate by raising or lowering Speed (frames per model run). Speed is the one lever
// that does not rebuild the model, so changing it causes no hitch.
//
// Pure logic, no OptiScaler or D3D types, so it can be simulated on its own. It is fed one frame time per
// rendered frame and answers with the Speed step to run: 0 = the model every frame, 1 = 1.25, 2 = 1.5 ... 8 = 3.
//
// The frame rate alone cannot show headroom when it is capped (limiter, vsync) at the target, so headroom is
// found by trying: after a while on target, one step back towards quality; if the rate falls, straight back,
// and the next try of that step waits twice as long.

#include <algorithm>

namespace DlssNrAuto
{

struct Limits
{
    double targetFps = 60.0;
    int maxStep = 2;

    bool operator==(const Limits&) const = default;
};

enum class State
{
    Measuring,
    OnTarget,
    Lightening,
    Trying,    // one step towards quality, watching whether it holds
    AtLimit,   // highest Speed allowed, still under target
    OtherLimit // raising Speed did nothing: something else limits the frame rate
};

class Controller
{
  public:
    static constexpr int kSteps = 9;
    static constexpr double kWindow = 0.5;     // seconds per measurement
    static constexpr double kFirstProbe = 4.0; // seconds on target before trying a step towards quality
    static constexpr double kMaxProbe = 60.0;
    static constexpr double kProbeWatch = 4.0; // a try that holds this long is kept
    static constexpr double kOtherHold = 20.0;

    void Start(const Limits& limits, int currentStep)
    {
        _limits = limits;
        _limits.maxStep = std::clamp(limits.maxStep, 0, kSteps - 1);
        _asked = limits;
        _step = std::clamp(currentStep, 0, _limits.maxStep);

        for (double& wait : _probeWait)
            wait = kFirstProbe;

        _probing = false;
        _useless = 0;
        _hold = 0.0;
        _otherHold = kOtherHold;
        _fps = 0.0;
        _state = State::Measuring;
        Settle(1.0);
    }

    void SetLimits(const Limits& limits)
    {
        if (!(limits == _asked))
            Start(limits, _step);
    }

    int Step() const { return _step; }
    State Now() const { return _state; }
    double Fps() const { return _fps; }

    // One rendered frame. Returns true when Step() changed.
    bool Frame(double seconds)
    {
        // Loading screens, alt-tab, a debugger: not the game's frame rate.
        if (seconds <= 0.0 || seconds > 0.25)
        {
            _windowTime = 0.0;
            _windowFrames = 0;
            return false;
        }

        _hold = std::max(0.0, _hold - seconds);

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

        if (good)
        {
            _useless = 0;

            if (_goodTime >= 10.0)
                _otherHold = kOtherHold;
        }

        if (_probing)
        {
            _probeTime += span;

            if (_badWindows >= 2)
            {
                _probing = false;
                _probeWait[_step] = std::min(_probeWait[_step] * 2.0, kMaxProbe);
                _state = State::Lightening;
                return Move(std::min(_step + 1, _limits.maxStep));
            }

            if (_probeTime >= kProbeWatch && _badWindows == 0)
            {
                _probing = false;
                _probeWait[_step] = kFirstProbe;
            }
        }

        if (_badWindows >= 2)
            return Lighten();

        _state = _probing ? State::Trying : State::OnTarget;

        if (!_probing && _step > 0 && _goodTime >= _probeWait[_step - 1])
        {
            _probing = true;
            _probeTime = 0.0;
            _state = State::Trying;
            return Move(_step - 1);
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

        // Did the steps tried so far buy anything? If not, the limit is not the model: give the quality back.
        if (_useless > 0 && _fps >= _fpsBefore * 1.02)
            _useless = 0;

        const bool top = _step >= _limits.maxStep;

        if (_useless >= 3 || (_useless > 0 && top))
        {
            _useless = 0;
            _hold = _otherHold;
            _otherHold = std::min(_otherHold * 2.0, 160.0);
            _state = State::OtherLimit;
            return Move(_uselessFrom);
        }

        if (top)
        {
            _state = State::AtLimit;
            return false;
        }

        if (_useless == 0)
        {
            _uselessFrom = _step;
            _fpsBefore = _fps;
        }

        ++_useless;
        _state = State::Lightening;
        return Move(std::min(_step + (_fps < _limits.targetFps * 0.8 ? 2 : 1), _limits.maxStep));
    }

    bool Move(int next)
    {
        if (next == _step)
            return false;

        _step = next;
        Settle(0.75);
        return true;
    }

    void Settle(double seconds)
    {
        _settle = seconds;
        _windowTime = 0.0;
        _windowFrames = 0;
        _badWindows = 0;
        _goodTime = 0.0;
    }

    Limits _limits; // as used
    Limits _asked;  // as given, to notice a change
    State _state = State::Measuring;
    int _step = 0;
    int _windowFrames = 0;
    int _badWindows = 0;
    int _useless = 0;
    int _uselessFrom = 0;
    bool _probing = false;
    double _windowTime = 0.0;
    double _settle = 0.0;
    double _goodTime = 0.0;
    double _probeTime = 0.0;
    double _probeWait[kSteps] = {};
    double _hold = 0.0;
    double _otherHold = kOtherHold;
    double _fps = 0.0;
    double _fpsBefore = 0.0;
};

} // namespace DlssNrAuto
