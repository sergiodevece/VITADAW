#pragma once
#include <juce_gui_basics/juce_gui_basics.h>
#include "vitadaw/mixer/Metering.h"
#include <cmath>

namespace vitadaw::platform::juce_adapter {
namespace studio {
inline const juce::Colour base{0xff14191f}, panel{0xff202832}, edge{0xff39404c},
    teal{0xff52daca}, foreground{0xffeef3f8}, soft{0xffa4b5c5}, well{0xff10161c},
    danger{0xfffb6f76}, gold{0xffe7b66f};
inline void caption(juce::Graphics& g, const juce::String& s, juce::Rectangle<int> r,
                    float size=11.5f,juce::Colour c=soft,bool bold=true,
                    juce::Justification align=juce::Justification::centredLeft) {
    g.setColour(c);
    g.setFont(juce::FontOptions{size,bold ? juce::Font::bold : juce::Font::plain});
    g.drawText(s,r,align,true);
}
class Icon final : public juce::TextButton {
public:
    enum Symbol {home, stop, play, pause, record, cycle, click, undo, redo, save};
    Icon(Symbol sym,const char* label) : juce::TextButton(label),symbol(sym) {
        setTooltip(label);setTitle(label);setMouseClickGrabsKeyboardFocus(false);
    }
    void paintButton(juce::Graphics& g,bool over,bool pressed) override {
        const auto active=getToggleState();
        auto r=getLocalBounds().toFloat();
        const auto accent=symbol==record ? danger : (symbol==cycle ? gold : teal);
        g.setColour(active?accent:(over||pressed ? edge : panel));
        g.fillRoundedRectangle(r.reduced(1),5);
        auto fg=active?well:(symbol==record?danger:(symbol==play?teal:foreground));
        if(!isEnabled())fg=fg.withMultipliedAlpha(.35f);
        g.setColour(fg);
        const auto x=r.getCentreX(),y=r.getCentreY();
        juce::Path p;
        switch(symbol){
            case home:g.fillRect(x-8,y-7,2.f,14.f);p.addTriangle(x-5,y,x+6,y-7,x+6,y+7);break;
            case play:p.addTriangle(x-5,y-8,x+8,y,x-5,y+8);break;
            case stop:g.fillRoundedRectangle(x-6,y-6,12,12,1.6f);break;
            case pause:g.fillRect(x-6,y-7,4.f,14.f);g.fillRect(x+2,y-7,4.f,14.f);break;
            case record:g.fillEllipse(x-7,y-7,14,14);break;
            case cycle:
                p.startNewSubPath(x-8,y+1);p.lineTo(x-8,y-2);p.quadraticTo(x-8,y-5,x-4,y-5);p.lineTo(x+6,y-5);
                p.startNewSubPath(x+8,y-1);p.lineTo(x+8,y+2);p.quadraticTo(x+8,y+5,x+4,y+5);p.lineTo(x-6,y+5);
                g.strokePath(p,juce::PathStrokeType(1.7f));p.clear();
                p.addTriangle(x+4,y-9,x+9,y-5,x+4,y-1);p.addTriangle(x-4,y+1,x-9,y+5,x-4,y+9);break;
            case click:
                p.startNewSubPath(x-7,y+7);p.lineTo(x-2,y-7);p.lineTo(x+2,y-7);p.lineTo(x+7,y+7);p.closeSubPath();
                g.strokePath(p,juce::PathStrokeType(1.7f));p.clear();
                g.drawLine(x-2,y+5,x+8,y-6,1.8f);g.fillEllipse(x+2,y-4,4,4);break;
            case undo:case redo:{
                float s=symbol==undo ? 1.f:-1.f;
                p.startNewSubPath(x-5*s,y-4);p.cubicTo(x+7*s,y-5,x+9*s,y-2,x+7*s,y+6);
                g.strokePath(p,juce::PathStrokeType(1.8f));p.clear();p.addTriangle(x-8*s,y-4,x-2*s,y-9,x-2*s,y+1);break;
            }
            case save:g.drawRoundedRectangle(x-7,y-7,14,14,2,1.6f);g.fillRect(x-4,y-7,8.f,5.f);g.drawRect(x-4,y+1,8.f,6.f,1.4f);break;
        }
        g.fillPath(p);
        if(hasKeyboardFocus(false)) {g.setColour(teal);g.drawRoundedRectangle(r.reduced(1),5,1.4f);}
    }
private:Symbol symbol;
};

class Counter final : public juce::Component {
public:
    void update(juce::String bars,juce::String clock,bool capture) {
        if(bars!=music||clock!=time||capture!=rec){music=bars;time=clock;rec=capture;repaint();}
    }
    void paint(juce::Graphics& g) override {
        g.setColour(well);g.fillRoundedRectangle(getLocalBounds().toFloat(),5);
        const auto mid=juce::Justification::centred;
        caption(g,music,{2,0,getWidth()-4,26},19,rec?danger:teal,true,mid);
        caption(g,time,{1,24,getWidth()-2,17},12,foreground,false,mid);
    }
private:juce::String music{"1   1   000"},time{"00:00.000"};bool rec{};
};
class Levels final : public juce::Component, public juce::SettableTooltipClient {
public:
    Levels(){setTooltip("Input and stereo master peaks. Click to reset the overload indicator.");}
    void update(mixer::StereoPeak in,mixer::StereoPeak out) {
        float v[]={in.left,in.right,out.left,out.right};
        bool changed=false;
        for(int i=0;i<4;i++){
            const auto value=std::max(v[i],levels[i]*.86f);
            changed|=value!=levels[i];
            levels[i]=value<.0005f?0.f:value;
            clipped[i]|=v[i]>=1.f;
        }
        if(changed)repaint();
    }
    void mouseDown(const juce::MouseEvent&) override{clipped.fill(false);repaint();}
    void paint(juce::Graphics& g) override{
        for(int k=0;k<2;k++){
            int x=k*getWidth()/2;
            caption(g,k?"OUT":"IN",{x,0,29,getHeight()},11);
            float w=getWidth()/2-44;
            for(int j=0;j<2;j++){
                int i=k*2+j;float y=getHeight()/2.f-6.f+7*j;
                g.setColour(well);g.fillRect(x+29.f,y,w,5.f);
                auto p=juce::jlimit(0.f,1.f,1.f+20.f*std::log10(std::max(.0001f,levels[i]))/60.f);
                g.setColour(p>.95f?gold:teal);g.fillRect(x+29.f,y,w*p,5.f);
                g.setColour(clipped[i]?danger:edge);g.fillRect(x+32.f+w,y,4.f,5.f);
            }
        }
    }
private:std::array<float,4> levels{};std::array<bool,4> clipped{};
};
} // studio
} // namespace
