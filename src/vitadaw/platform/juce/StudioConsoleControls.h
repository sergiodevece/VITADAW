#pragma once
#include "vitadaw/mixer/Metering.h"
#include <juce_gui_basics/juce_gui_basics.h>
#include <algorithm>
#include <cmath>

namespace vitadaw::platform::juce_adapter::console {

// VACE 00 is a presentation palette. A track's own accent and the
// processor catalogue stay independent of these view-only colours.
inline const juce::Colour ink{0xff000000}, panel{0xff101613}, edge{0xff37463e},
    pale{0xffdeebe3}, muted{0xffa6bbad}, mint{0xff65ff95}, gold{0xffe7b66f},
    coral{0xffff6d71}, iris{0xffa99bee};

inline juce::Font font(float px, bool bold = false) {
    return juce::Font{juce::FontOptions{px, bold ? juce::Font::bold : juce::Font::plain}};
}

// This look is assigned to individual sliders so buttons, popups and text
// editors in other panels keep the application look and keyboard behaviour.
class DialLook final : public juce::LookAndFeel_V4 {
public:
    DialLook() {
        setColour(juce::Slider::textBoxOutlineColourId, edge);
        setColour(juce::Slider::textBoxBackgroundColourId, ink);
        setColour(juce::Slider::textBoxTextColourId, pale);
        setColour(juce::Slider::trackColourId, mint);
        setColour(juce::Slider::thumbColourId, pale);
        setColour(juce::Slider::backgroundColourId, ink);
        setColour(juce::TextEditor::backgroundColourId, ink);
        setColour(juce::TextEditor::textColourId, pale);
    }

    juce::Label* createSliderTextBox(juce::Slider& s) override {
        auto* l = juce::LookAndFeel_V4::createSliderTextBox(s);
        l->setFont(font(12.5f));
        l->setBorderSize({1,1,1,1});
        return l;
    }

    int getSliderThumbRadius(juce::Slider& s) override {
        return s.getSliderStyle() == juce::Slider::LinearVertical ? 10 : 5;
    }

    // Use the slider's *actual* skew and text-box insets for tick positions.
    // These are fader dB, not the sample-peak scale shown alongside.
    void drawLinearSlider(juce::Graphics& g, int x, int y, int width, int height,
                          float pos, float minPos, float maxPos,
                          juce::Slider::SliderStyle style, juce::Slider& s) override {
        if (style != juce::Slider::LinearVertical) {
            juce::LookAndFeel_V4::drawLinearSlider(g,x,y,width,height,pos,minPos,maxPos,style,s);
            return;
        }
        const float cx = x + width * 0.32f;
        const auto accent = s.findColour(juce::Slider::trackColourId);
        g.setColour(ink);
        g.fillRoundedRectangle(cx-3.f,y-3.f,6.f,height+6.f,3.f);
        g.setColour(accent.withAlpha(.64f));
        g.fillRoundedRectangle(cx-1.f,pos,2.f,std::max(0.f,y+height-pos),1.f);
        g.setFont(font(10.5f));
        auto last = -100.f;
        for (auto v : {12,6,0,-6,-12,-18,-24,-36,-48,-60,-100}) {
            const auto p = s.getPositionOfValue(v);
            const bool unity = v == 0;
            const bool mark = unity || (p-last >= 12.f && (v!=6 || p+12 <= s.getPositionOfValue(0)));
            g.setColour(unity ? accent : mark ? muted : edge);
            g.drawHorizontalLine(juce::roundToInt(p),cx+12,cx+(unity?24:19));
            if (mark) {
                last=p;
                const auto label = v==-100 ? juce::String{"MIN"} :
                    (v>0 ? "+" : "") + juce::String(v);
                g.drawText(label,juce::roundToInt(cx)+24,juce::roundToInt(p)-6,24,12,juce::Justification::centredLeft);
            }
        }
        const auto cap=juce::Rectangle<float>{cx-13,pos-9,26,18};
        g.setColour(ink);
        g.fillRoundedRectangle(cap.expanded(1),3);
        g.setColour(s.isMouseOverOrDragging() || s.hasKeyboardFocus(false) ? accent : pale);
        g.fillRoundedRectangle(cap,2);
        g.setColour(ink);
        g.fillRect(cx-13,pos-1,26.f,2.f);
        g.setColour(edge.withAlpha(.5f));
        for(auto offset:{-5.f,5.f}) g.fillRect(cx-8,pos+offset,16.f,1.f);
    }

    void drawRotarySlider(juce::Graphics& g, int x, int y, int w, int h,
                          float pos, float a, float b, juce::Slider& s) override {
        const auto centre=juce::Rectangle<float>(x,y,w,h).getCentre();
        const float r = .5f * std::min(w,h) - 3.f;
        if (r<3) return;
        const auto outer = juce::Rectangle<float>{2*r,2*r}.withCentre(centre);
        const auto accent = s.findColour(juce::Slider::trackColourId);
        const auto end = a + pos * (b-a);
        const auto origin = s.getMinimum()<0 && s.getMaximum()==-s.getMinimum() ? (a+b)*.5f : a;
        auto arc = [&](float from,float to,juce::Colour colour) {
            juce::Path p;
            p.addCentredArc(centre.x,centre.y,r,r,0.f,from,to,true);
            g.setColour(colour);
            g.strokePath(p,juce::PathStrokeType(r>19 ? 3.2f : 2.f,
                juce::PathStrokeType::curved,juce::PathStrokeType::rounded));
        };
        arc(a,b,edge.brighter(.22f));
        arc(std::min(origin,end),std::max(origin,end),accent);
        g.setColour(ink);
        g.fillEllipse(outer.reduced(3));
        g.setColour(s.isMouseOverOrDragging() ? accent.withAlpha(.52f) : edge);
        g.drawEllipse(outer.reduced(3.5f),1);
        if (r>42.f) {
            g.setColour(panel);
            g.fillEllipse(outer.reduced(12.f));
            for(int i=0;i<25;++i) {
                const auto angle=a+(b-a)*i/24.f;
                const auto major=i%3==0;
                g.setColour(major?muted:edge);
                g.drawLine({centre.getPointOnCircumference(r-5.f,angle),
                            centre.getPointOnCircumference(r-(major?11.f:8.f),angle)},major?1.5f:1.f);
            }
            g.setColour(accent);
            g.fillEllipse(juce::Rectangle<float>{6.f,6.f}.withCentre(centre));
        }
        g.setColour(pale);
        g.drawLine({centre.getPointOnCircumference(.18f*r,end),
                    centre.getPointOnCircumference(r-4.f,end)},r>19 ? 2.5f : 1.65f);
    }
};

inline void configureDial(juce::Slider& s, DialLook& look, juce::Colour accent,
                          int textWidth=76, bool below=true) {
    s.setLookAndFeel(&look);
    s.setSliderStyle(juce::Slider::RotaryHorizontalVerticalDrag);
    s.setRotaryParameters(juce::MathConstants<float>::pi*1.25f,
                          juce::MathConstants<float>::pi*2.75f,true);
    s.setMouseDragSensitivity(200);
    s.setScrollWheelEnabled(false);
    s.setTextBoxStyle(below?juce::Slider::TextBoxBelow:juce::Slider::TextBoxRight,false,textWidth,20);
    s.setColour(juce::Slider::trackColourId,accent);
}

// Peak accumulation covers snapshots consumed while the mixer is visible.
// This is neither an intersample detector nor a calibrated loudness meter.
class PeakMeter final : public juce::Component, public juce::SettableTooltipClient {
public:
    PeakMeter() {
        setTitle("Stereo peak hold");
        setTooltip("Sample peaks in dBFS. Red locks at 0 dBFS. Click to reset.");
        setMouseCursor(juce::MouseCursor::PointingHandCursor);
    }
    void reset() {
        hold={}; value={};
        repaint();
    }
    float maximum() const noexcept { return std::max(hold.left,hold.right); }
    bool overloaded() const noexcept { return maximum() >= 1.f; }
    void push(mixer::StereoPeak next) {
        const auto last=value;
        auto one=[](float sample, float& view, float& peak) {
            if (!std::isfinite(sample)) sample=0;
            peak=std::max(peak,sample);
            view=std::max(sample,view*.90f);
            if(view < .0001f) view=0.f;
        };
        one(next.left,value.left,hold.left);
        one(next.right,value.right,hold.right);
        if (last!=value || next.left>0 || next.right>0) repaint();
    }
    void mouseDown(const juce::MouseEvent&) override { reset(); }
    void paint(juce::Graphics& g) override {
        auto area=getLocalBounds();
        auto number=area.removeFromBottom(20);
        const auto meter=area.reduced(1,10);
        if (meter.isEmpty()) return;
        auto fraction=[](float peak) {
            return std::clamp(1.f+20.f*std::log10(std::max(.001f,peak))/60.f,0.f,1.f);
        };
        const int half=meter.getWidth()/2;
        auto bar=[&](int x,float p,float held) {
            const auto h=meter.getHeight();
            const auto y=meter.getBottom();
            const int pixels=juce::roundToInt(h*fraction(p));
            const int cap=juce::roundToInt(h*fraction(held));
            g.setColour(ink);
            g.fillRect(x,y-h,half-1,h);
            g.setColour(mint);
            g.fillRect(x,y-pixels,half-1,pixels);
            if (p>.501187f) {
                g.setColour(gold);
                g.fillRect(x,y-pixels,half-1,std::max(0,pixels-juce::roundToInt(.9f*h)));
            }
            if (cap>0) {
                g.setColour(held>=1.f ? coral : pale);
                g.fillRect(x,y-cap,half-1,2);
            }
            g.setColour(held>=1.f ? coral : edge);
            g.fillRect(x,meter.getY()-7,half-1,4);
        };
        bar(meter.getX(),value.left,hold.left);
        bar(meter.getX()+half,value.right,hold.right);
        g.setColour(ink.withAlpha(.73f));
        for (int i=1;i<10;++i)
            g.drawHorizontalLine(meter.getY()+meter.getHeight()*i/10,meter.getX(),meter.getRight());
        g.setColour(overloaded() ? coral : muted);
        g.setFont(font(10.5f,true));
        const auto db=20.f*std::log10(std::max(maximum(),.00001f));
        const juce::String label = maximum() < .001f ? juce::String{"--"} :
            juce::String{db>0.f?"+":""}+juce::String(db,1);
        g.drawFittedText(label,number,juce::Justification::centred,1);
    }
private:
    mixer::StereoPeak value{},hold{};
};

} // namespace vitadaw::platform::juce_adapter::console
