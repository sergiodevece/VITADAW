#pragma once
#include <array>
#include <cmath>

namespace labt
{
struct Parameters
{
    float attack = 0.0f;
    float sustain = 0.0f;
    float shape = 0.0f;
    float sensitivity = 50.0f;
    float smooth = 25.0f;
    float drive = 0.0f;
    float hpf = 0.0f;
    float mix = 100.0f;
    float output = 0.0f;
    bool linked = true;
    bool bypass = false;
};

struct Frame
{
    std::array<float, 2> wet {};
    std::array<float, 2> output {};
    std::array<float, 2> gainDb {};
};

// All storage is fixed. prepare() runs outside the audio callback.
class TransientShaper
{
public:
    void prepare(double rate, const Parameters& initial = {});
    void setParameters(const Parameters& parameters);
    Frame process(float left, float right, int channels);

private:
    struct Ramp
    {
        float current = 0.0f, target = 0.0f, step = 0.0f;
        int remaining = 0;
        void reset(float value);
        void set(float value, int samples);
        float next();
    };
    struct Detector
    {
        float fast = 0.0f, slow = 0.0f, gain = 0.0f, hold = 0.0f;
        float age = 10.0f, strength = 0.0f;
        bool armed = true;
    };
    struct Highpass
    {
        float input = 0.0f, output = 0.0f;
        float process(float sample, float pole);
    };
    float detect(Detector&, float magnitude, float attack, float sustain,
                 float sensitivity, float gainPole);
    static float finite(float value, float fallback, float minimum, float maximum);
    double sampleRate = 48000.0;
    float dt = 1.0f / 48000.0f;
    float fastRelease = 0.0f, slowAttack = 0.0f, slowRelease = 0.0f;
    int rampLength = 480;
    std::array<Detector, 3> detectors {};
    std::array<std::array<Highpass, 2>, 2> filters {};
    Ramp attack, sustain, shape, sensitivity, gainPole, drive, hpfPole, hpfBlend;
    Ramp mix, output, link, bypass;
};
}
