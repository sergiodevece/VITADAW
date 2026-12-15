#include "TransientShaper.h"
#include <algorithm>

namespace labt
{
void TransientShaper::Ramp::reset(float value)
{
    current = target = value;
    remaining = 0;
    step = 0.0f;
}
void TransientShaper::Ramp::set(float value, int samples)
{
    if (value == target)
        return;
    target = value;
    remaining = samples;
    step = (target - current) / static_cast<float>(samples);
}
float TransientShaper::Ramp::next()
{
    if (remaining > 0)
    {
        current += step;
        if (--remaining == 0)
            current = target;
    }
    return current;
}
float TransientShaper::Highpass::process(float sample, float pole)
{
    // Bilinear one-pole HPF, unity at Nyquist. Two stages give 12 dB/oct.
    output = pole * output + 0.5f * (1.0f + pole) * (sample - input);
    input = sample;
    return output;
}
float TransientShaper::finite(float value, float fallback, float lo, float hi)
{
    return std::isfinite(value) ? std::clamp(value, lo, hi) : fallback;
}
void TransientShaper::prepare(double rate, const Parameters& p)
{
    sampleRate = std::isfinite(rate) && rate >= 8000.0 ? rate : 48000.0;
    dt = static_cast<float>(1.0 / sampleRate);
    rampLength = std::max(1, static_cast<int>(sampleRate * 0.01));
    fastRelease = std::exp(-dt / 0.010f);
    slowAttack = std::exp(-dt / 0.025f);
    slowRelease = std::exp(-dt / 0.120f);
    detectors = {};
    filters = {};
    setParameters(p);
    for (auto* ramp : { &attack, &sustain, &shape, &sensitivity, &gainPole, &drive,
                        &hpfPole, &hpfBlend, &mix, &output, &link, &bypass })
        ramp->reset(ramp->target);
}
void TransientShaper::setParameters(const Parameters& p)
{
    attack.set(finite(p.attack, 0, -100, 100) * 0.01f, rampLength);
    sustain.set(finite(p.sustain, 0, -100, 100) * 0.01f, rampLength);
    shape.set(finite(p.shape, 0, -100, 100) * 0.01f, rampLength);
    sensitivity.set(finite(p.sensitivity, 50, 0, 100) * 0.01f, rampLength);
    const auto smoothing = finite(p.smooth, 25, 0, 100) * 0.01f;
    gainPole.set(std::exp(-dt / (0.0003f + 0.035f * smoothing * smoothing)), rampLength);
    drive.set(finite(p.drive, 0, 0, 100) * 0.01f, rampLength);
    const auto cutoff = finite(p.hpf, 0, 0, 500);
    const auto tangent = std::tan(3.14159265358979323846f * std::max(20.0f, cutoff) * dt);
    hpfPole.set((1.0f - tangent) / (1.0f + tangent), rampLength);
    hpfBlend.set(cutoff >= 20.0f ? 1.0f : 0.0f, rampLength);
    mix.set(finite(p.mix, 100, 0, 100) * 0.01f, rampLength);
    output.set(std::pow(10.0f, finite(p.output, 0, -18, 18) * 0.05f), rampLength);
    link.set(p.linked ? 1.0f : 0.0f, rampLength);
    bypass.set(p.bypass ? 1.0f : 0.0f, rampLength);
}
float TransientShaper::detect(Detector& d, float magnitude, float a, float s,
                              float sensitivityValue, float smoothingPole)
{
    // A small peak tolerance lets sampled periodic signals refresh the hold
    // even when adjacent cycles land between sample instants.
    if (magnitude >= d.fast * 0.995f)
    {
        d.fast = std::max(d.fast, magnitude);
        d.hold = 0.025f;
    }
    else if (d.hold > 0.0f)
        d.hold -= dt;
    else
        d.fast = std::max(magnitude, d.fast * fastRelease);
    const float pole = d.fast > d.slow ? slowAttack : slowRelease;
    d.slow = pole * d.slow + (1.0f - pole) * d.fast;
    // Relative novelty, with a sensitivity-controlled absolute noise floor.
    const float floor = std::pow(10.0f, (-30.0f - 42.0f * sensitivityValue) * 0.05f);
    const float novelty = (d.fast - d.slow) / (d.slow + floor);
    if (novelty < 0.18f || d.fast < floor * 0.5f)
        d.armed = true;
    if (d.armed && novelty > 0.55f && d.age > 0.035f)
    {
        d.age = 0.0f;
        d.strength = std::clamp(novelty, 0.0f, 1.0f);
        d.armed = false;
    }
    d.age = std::min(10.0f, d.age + dt);
    const float attackWeight = d.strength * std::exp(-d.age / 0.012f);
    // Preserve the first 25 ms of each detected hit for sustain-only moves.
    const float tailGate = std::clamp((d.age - 0.025f) / 0.035f, 0.0f, 1.0f);
    const float falling = std::clamp((d.slow - d.fast) / (d.slow + floor), 0.0f, 1.0f);
    const float activity = d.fast / (d.fast + floor);
    const float desired = 12.0f * a * attackWeight + 18.0f * s * falling * tailGate * activity;
    d.gain = smoothingPole * d.gain + (1.0f - smoothingPole) * desired;
    if (std::abs(d.gain) < 1.0e-12f)
        d.gain = 0.0f;
    return d.gain;
}
Frame TransientShaper::process(float left, float right, int channels)
{
    const float a = std::tanh(attack.next() - shape.next());
    const float s = std::tanh(sustain.next() + shape.current);
    const float sense = sensitivity.next();
    const float smoothingPole = gainPole.next();
    const float driveAmount = drive.next();
    const float filterPole = hpfPole.next();
    const float filterMix = hpfBlend.next();
    const float mixAmount = mix.next();
    const float outputGain = output.next();
    const float linking = link.next();
    const float bypassAmount = bypass.next();
    // Ignore non-finite host input and bound exceptional amplitudes before nonlinear maths.
    const std::array<float, 2> dry { finite(left, 0, -1.0e6f, 1.0e6f),
                                   finite(right, 0, -1.0e6f, 1.0e6f) };
    std::array<float, 2> detected {};
    for (int ch = 0; ch < 2; ++ch)
    {
        const float filtered = filters[ch][1].process(filters[ch][0].process(dry[ch], filterPole), filterPole);
        detected[ch] = std::abs(dry[ch] + filterMix * (filtered - dry[ch]));
    }
    const float linkedGain = detect(detectors[2], std::max(detected[0], channels == 2 ? detected[1] : 0.0f),
                                    a, s, sense, smoothingPole);
    Frame frame;
    for (int ch = 0; ch < channels; ++ch)
    {
        const float independent = detect(detectors[ch], detected[ch], a, s, sense, smoothingPole);
        frame.gainDb[ch] = channels == 1 ? independent : independent + linking * (linkedGain - independent);
        const float shaped = dry[ch] * std::pow(10.0f, frame.gainDb[ch] * 0.05f);
        // Continuous blend into tanh soft clipping. Exact identity when drive is zero.
        const float driveGain = 1.0f + 7.0f * driveAmount;
        const float saturated = std::tanh(driveGain * shaped) / std::sqrt(driveGain);
        frame.wet[ch] = shaped + driveAmount * (saturated - shaped);
        const float mixed = dry[ch] + mixAmount * (frame.wet[ch] - dry[ch]);
        const float trimmed = mixed * outputGain;
        frame.output[ch] = bypassAmount == 1.0f ? dry[ch] : trimmed + bypassAmount * (dry[ch] - trimmed);
    }
    return frame;
}
}
