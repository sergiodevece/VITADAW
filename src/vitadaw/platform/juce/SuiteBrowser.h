#pragma once
#include "vitadaw/platform/juce/StudioControls.h"

namespace vitadaw::platform::juce_adapter {
// Enumerates package names in the four conventional folders. No executable
// is loaded by discovery, search or selection. Scan is explicit in the FX window.
class SuiteBrowser final : public juce::Component,private juce::ListBoxModel {
    struct Entry { juce::String name,kind,detail;juce::File file;int native{};bool suite{}; };
public:
    std::function<void(int)> native;
    std::function<void(juce::File)> external;
    SuiteBrowser(){
        for(auto* c:std::initializer_list<juce::Component*>{&list,&search,&all,&suite,&browse,&reload})addAndMakeVisible(c);
        list.setModel(this);list.setRowHeight(44);
        list.setColour(juce::ListBox::backgroundColourId,studio::panel);
        search.setTextToShowWhenEmpty("Find an effect",studio::soft);search.setTitle("Filter effects");
        search.onTextChange=[this]{filter();};
        suite.onClick=[this]{only=true;filter();};all.onClick=[this]{only=false;filter();};
        browse.onClick=[this]{external({});};reload.onClick=[this]{refresh();};
        reload.setTooltip("Refresh package names without loading plug-ins");
        refresh();
    }
    ~SuiteBrowser() override{list.setModel(nullptr);}
    void refresh(){
        allEntries={{"G80","DSP","Gain & tone",{},1,true},{"LAB-T","DSP","Transient shaper",{},2,true}};
        auto discover=[&](juce::File base,bool au){
            auto dir=base.getChildFile(au?"Components":"VST3");
            auto packages=dir.findChildFiles(juce::File::findDirectories,false,au?"*.component":"*.vst3");
            packages.sort();
            for(auto& file:packages) {
                auto name=file.getFileNameWithoutExtension();
                auto id=name.toLowerCase().replace("vitaplug ","");
                const bool brand=name.startsWithIgnoreCase("VitaPlug ")||
                    juce::StringArray{"lab-l8","lab2576c","lab2c","labq8","lab-d","lab-mb8","lab-rc","impossible spaces"}.contains(id);
                allEntries.push_back({name.replace("VitaPlug ",""),au?"AU":"VST3",file.getFullPathName().startsWith("/Library/")?"System package":"User package",file,0,brand});
            }
        };
        for(bool au:{false,true}){
            discover(juce::File::getSpecialLocation(juce::File::userHomeDirectory).getChildFile("Library/Audio/Plug-Ins"),au);
            discover(juce::File{"/Library/Audio/Plug-Ins"},au);
        }
        filter();
    }
    void resized() override{
        auto r=getLocalBounds().reduced(10,8);
        r.removeFromTop(26);
        auto tabs=r.removeFromTop(28);
        suite.setBounds(tabs.removeFromLeft(tabs.getWidth()*2/3).reduced(1));all.setBounds(tabs.reduced(1));
        r.removeFromTop(6);search.setBounds(r.removeFromTop(27));
        auto footer=r.removeFromBottom(30);
        reload.setBounds(footer.removeFromRight(66).reduced(1));browse.setBounds(footer.reduced(1));
        r.removeFromBottom(40);r.removeFromTop(6);list.setBounds(r);
    }
    void paint(juce::Graphics& g) override{
        using namespace studio;g.fillAll(panel);g.setColour(edge);g.drawVerticalLine(0,0,getHeight());
        caption(g,"EFFECTS",{13,7,getWidth()-26,22},12,teal);
        caption(g,juce::String((int)shown.size()),{13,7,getWidth()-26,22},12,soft,true,juce::Justification::centredRight);
        caption(g,"Double-click to insert DSP",{12,getHeight()-75,getWidth()-20,16},11.7f,soft,false);
        caption(g,"or inspect an external package.",{12,getHeight()-59,getWidth()-20,16},11.7f,soft,false);
    }
private:
    void filter(){
        shown.clear();
        for(auto& e:allEntries)if((!only||e.suite)&&(e.name+" "+e.kind).containsIgnoreCase(search.getText().trim()))shown.push_back(e);
        suite.setToggleState(only,juce::dontSendNotification);all.setToggleState(!only,juce::dontSendNotification);
        list.deselectAllRows();list.updateContent();list.repaint();repaint();
    }
    int getNumRows() override{return static_cast<int>(shown.size());}
    juce::String getTooltipForRow(int i) override{
        return juce::isPositiveAndBelow(i,getNumRows())?(shown[i].native?"Insert on selected audio track":shown[i].file.getFullPathName()):juce::String{};
    }
    void paintListBoxItem(int i,juce::Graphics& g,int w,int h,bool active) override {
        if(!juce::isPositiveAndBelow(i,getNumRows()))return;
        using namespace studio;auto& e=shown[i];
        if(active)g.fillAll(juce::Colour{0xff2a454e});
        g.setColour(edge);g.drawHorizontalLine(h-1,2,w-2);
        caption(g,e.name,{5,3,w-9,19},13.8f,foreground);
        caption(g,e.kind,{5,21,41,17},10.8f,e.native?teal:juce::Colour{0xff96c2ef});
        caption(g,e.detail,{46,21,w-47,17},11,soft,false);
    }
    void listBoxItemDoubleClicked(int i,const juce::MouseEvent&) override{activate(i);}
    void returnKeyPressed(int i) override{activate(i);}
    void activate(int i){
        if(!juce::isPositiveAndBelow(i,getNumRows()))return;
        const auto e=shown[i];if(e.native)native(e.native);else external(e.file);
    }
    juce::ListBox list;juce::TextEditor search;
    juce::TextButton suite{"Audio Pro"},all{"All"},browse{"External FX..."},reload{"Refresh"};
    bool only{true};std::vector<Entry> allEntries,shown;
};
}
