#pragma once

#include "vitadaw/audio/SignalAnalysis.h"
#include <juce_gui_basics/juce_gui_basics.h>

namespace vitadaw::platform::juce_adapter {

class SpectrumPanel final : public juce::Component {
public:
    void display(const audio::SignalAnalysis& analysis, juce::String fileName) {
        data_ = analysis;
        name_ = std::move(fileName);
        repaint();
    }

    void paint(juce::Graphics& g) override {
        auto body = getLocalBounds();
        g.setColour(juce::Colour{0xff10151b});
        g.fillRoundedRectangle(body.toFloat(), 6.0f);
        body.reduce(12, 8);
        const auto muted = juce::Colour{0xffaebdcc};
        const auto accent = juce::Colour{0xff69deca};
        g.setColour(muted);
        g.setFont(14.0f);
        if (!data_.frames) {
            g.drawText("Select Analyze file to inspect a WAV or AIFF.", body.withTrimmedBottom(24),
                       juce::Justification::centred);
            g.drawText("Sample peak   /   RMS   /   Stereo correlation   /   Relative spectrum",
                       body.withTrimmedTop(24), juce::Justification::centred);
            return;
        }
        auto heading = body.removeFromTop(20);
        g.drawText(juce::String(data_.rate, 0) + " Hz   /   " +
                   juce::String(static_cast<juce::int64>(data_.frames)) + " frames",
                   heading.removeFromRight(243), juce::Justification::centredRight);
        g.setColour(accent);
        g.drawText(name_, heading, juce::Justification::centredLeft);
        g.setColour(juce::Colours::white);
        auto level = [&](const auto& values) {
            const auto db = [](double x) {
                return x > 0 ? juce::String(20.0 * std::log10(x), 2) : juce::String("-inf");
            };
            return db(values[0]) + (data_.channels == 2 ? " / " + db(values[1]) : juce::String{});
        };
        g.drawText("Peak   " + level(data_.peak) + " dBFS      RMS   " + level(data_.rms) + " dBFS",
                   body.removeFromTop(20), juce::Justification::centredLeft);
        g.setColour(muted);
        g.setFont(13.0f);
        auto row = body.removeFromTop(21);
        const auto corr = data_.correlation ? juce::String(*data_.correlation, 3) : juce::String("n/a");
        g.drawText("L/R correlation   " + corr, row.removeFromLeft(171), juce::Justification::centredLeft);
        g.drawText("Hann 2048   /   Relative power   /   Highest bin   " +
                   (data_.dominantHz ? juce::String(*data_.dominantHz, 1) + " Hz" : juce::String("n/a")),
                   row, juce::Justification::centredRight);
        auto plot = body.withTrimmedBottom(18).withTrimmedLeft(32).withTrimmedRight(16).reduced(0, 4);
        const auto low = data_.rate / audio::SignalAnalysis::fftSize;
        const auto high = data_.rate / 2;
        const auto xAt = [&](double hz) {
            return plot.getX() + float(std::log(hz / low) / std::log(high / low)) * plot.getWidth();
        };
        const auto yAt = [&](double dB) {
            return plot.getY() - float(dB / 80.0) * plot.getHeight();
        };
        for (auto db : {0, -40, -80}) {
            const auto y = juce::roundToInt(yAt(db));
            g.setColour(muted);
            g.drawText(juce::String(db), body.getX(), y - 8, 26, 16, juce::Justification::centredRight);
            g.setColour(juce::Colour{0xff2e3b46});
            g.drawHorizontalLine(y, float(plot.getX()), float(plot.getRight()));
        }
        for (auto hz : {20, 50, 100, 200, 500, 1000, 2000, 5000, 10000, 20000, 50000, 100000}) {
            if (hz < low || hz > high) continue;
            const auto x = juce::roundToInt(xAt(hz));
            g.setColour(juce::Colour{0xff2e3b46});
            g.drawVerticalLine(x, float(plot.getY()), float(plot.getBottom()));
            g.setColour(muted);
            g.drawText(hz < 1000 ? juce::String(hz) : juce::String(hz / 1000) + "k",
                       x - 21, plot.getBottom() + 4, 42, 16, juce::Justification::centred);
        }
        if (!data_.dominantHz) return;
        juce::Path line;
        for (std::size_t i = 1; i < data_.relativePower.size(); ++i) {
            const auto x = xAt(low * i);
            const auto y = yAt(10.0 * std::log10(std::max(data_.relativePower[i], 1.0e-8)));
            if (i == 1) line.startNewSubPath(x, y);
            else line.lineTo(x, y);
        }
        g.setColour(accent);
        g.strokePath(line, juce::PathStrokeType(1.5f));
    }

private:
    audio::SignalAnalysis data_;
    juce::String name_;
};

} // namespace vitadaw::platform::juce_adapter
