if(VITADAW_BUILD_APP)
    target_sources(vitadaw_app PRIVATE
        src/vitadaw/platform/juce/MidiMedia.cpp
        src/vitadaw/platform/juce/MidiEditor.cpp)

    if(VITADAW_BUILD_TESTS)
        add_executable(vitadaw_midi_media_tests
            tests/MidiMediaTests.cpp
            src/vitadaw/platform/juce/MidiMedia.cpp
            src/vitadaw/platform/juce/JuceAudioDeviceAdapter.cpp)
        target_link_libraries(vitadaw_midi_media_tests PRIVATE vitadaw_core
            juce::juce_audio_devices juce::juce_audio_formats)
        target_compile_definitions(vitadaw_midi_media_tests PRIVATE
            JUCE_USE_FLAC=0 JUCE_USE_MP3AUDIOFORMAT=0 JUCE_USE_OGGVORBIS=0 JUCE_USE_CURL=0)
        add_test(NAME vitadaw_midi_media_tests COMMAND vitadaw_midi_media_tests)

        # Explicit opt-in because it opens a short-lived native window.
        add_executable(vitadaw_midi_editor_smoke EXCLUDE_FROM_ALL
            tests/MidiEditorSmoke.cpp
            src/vitadaw/platform/juce/MidiEditor.cpp
            src/vitadaw/platform/juce/MidiMedia.cpp
            src/vitadaw/platform/juce/JuceAudioDeviceAdapter.cpp)
        target_link_libraries(vitadaw_midi_editor_smoke PRIVATE vitadaw_core
            juce::juce_audio_devices juce::juce_audio_formats juce::juce_gui_basics)
        target_compile_definitions(vitadaw_midi_editor_smoke PRIVATE
            JUCE_USE_FLAC=0 JUCE_USE_MP3AUDIOFORMAT=0 JUCE_USE_OGGVORBIS=0 JUCE_USE_CURL=0 JUCE_WEB_BROWSER=0)
    endif()
endif()

if(VITADAW_BUILD_TESTS)
    add_executable(vitadaw_midi_preview_tests tests/MidiPreviewTests.cpp)
    target_link_libraries(vitadaw_midi_preview_tests PRIVATE vitadaw_core)
    add_test(NAME vitadaw_midi_preview_tests COMMAND vitadaw_midi_preview_tests)
endif()
