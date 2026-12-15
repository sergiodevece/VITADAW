#pragma once
#include <juce_gui_basics/juce_gui_basics.h>

namespace vitadaw::platform::juce_adapter {
class StudioStyle final : public juce::LookAndFeel_V4 {
public:
    StudioStyle() {
        setColour(juce::TextButton::buttonColourId,juce::Colour{0xff303b4b});
        setColour(juce::TextButton::buttonOnColourId,juce::Colour{0xff1e6e64});
        setColour(juce::TextButton::textColourOffId,juce::Colour{0xffe6edf7});
        setColour(juce::Slider::thumbColourId,juce::Colour{0xff79d9cc});
        setColour(juce::Slider::trackColourId,juce::Colour{0xff418d88});
        setColour(juce::Slider::backgroundColourId,juce::Colour{0xff131924});
        setColour(juce::Slider::textBoxOutlineColourId,juce::Colour{0xff3d495b});
        setColour(juce::TextEditor::backgroundColourId,juce::Colour{0xff101720});
        setColour(juce::TextEditor::outlineColourId,juce::Colour{0xff435265});
        setColour(juce::ComboBox::outlineColourId,juce::Colour{0xff435265});
        setColour(juce::ComboBox::backgroundColourId,juce::Colour{0xff242e3a});
        setColour(juce::ScrollBar::thumbColourId,juce::Colour{0xff65809a});
    }
    juce::Font getTextButtonFont(juce::TextButton&,int height) override {
        return juce::Font{juce::FontOptions{std::clamp(height*0.52F,11.0F,14.0F)}};
    }
    void drawButtonBackground(juce::Graphics& g,juce::Button& b,const juce::Colour& base,
                              bool hover,bool down) override {
        auto color=base;
        if(!b.isEnabled()) color=color.withAlpha(0.42F);
        else if(down) color=color.darker(0.23F);
        else if(hover) color=color.brighter(0.17F);
        auto bounds=b.getLocalBounds().toFloat().reduced(0.65F);
        g.setColour(color);
        g.fillRoundedRectangle(bounds,4.0F);
        g.setColour(b.hasKeyboardFocus(false) ? juce::Colour{0xff82ddce} : color.brighter(0.13F));
        g.drawRoundedRectangle(bounds,4.0F,1.0F);
    }
};
} // namespace vitadaw::platform::juce_adapter
