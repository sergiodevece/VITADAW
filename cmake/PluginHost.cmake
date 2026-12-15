# The scanner and offline render always run in the sibling process.
# An explicitly approved VST3 monitor instance can run on a DAW worker.
juce_add_console_app(vitadaw_plugin_host PRODUCT_NAME "VitaDAWPluginHost")
target_sources(vitadaw_plugin_host PRIVATE src/vitadaw/platform/host/PluginHost.cpp)
target_compile_features(vitadaw_plugin_host PRIVATE cxx_std_20)
target_compile_definitions(vitadaw_plugin_host PRIVATE
    JUCE_PLUGINHOST_VST3=1 JUCE_PLUGINHOST_AU=$<BOOL:${APPLE}>
    JUCE_USE_FLAC=0 JUCE_USE_MP3AUDIOFORMAT=0 JUCE_USE_OGGVORBIS=0
    JUCE_USE_CURL=0 JUCE_WEB_BROWSER=0)
target_link_libraries(vitadaw_plugin_host PRIVATE
    juce::juce_audio_processors_headless juce::juce_audio_formats
    nlohmann_json::nlohmann_json)
add_dependencies(vitadaw_app vitadaw_plugin_host)
add_custom_command(TARGET vitadaw_app POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:vitadaw_plugin_host>"
        "$<TARGET_FILE_DIR:vitadaw_app>/$<TARGET_FILE_NAME:vitadaw_plugin_host>"
    VERBATIM)
# Re-run the post-build copy if only the helper changes (Makefiles/Ninja).
set_property(TARGET vitadaw_app APPEND PROPERTY LINK_DEPENDS "$<TARGET_FILE:vitadaw_plugin_host>")
target_sources(vitadaw_app PRIVATE src/vitadaw/platform/juce/ExternalPluginWindow.cpp src/vitadaw/platform/juce/HostedEffect.cpp)
if(VITADAW_BUILD_TESTS)
    # This opt-in test opens a window and loads one explicitly selected VST3.
    add_executable(vitadaw_external_fx_smoke EXCLUDE_FROM_ALL
        tests/ExternalPluginWindowSmoke.cpp
        src/vitadaw/platform/juce/ExternalPluginWindow.cpp
        src/vitadaw/platform/juce/HostedEffect.cpp
        src/vitadaw/platform/juce/JuceAudioDeviceAdapter.cpp)
    target_link_libraries(vitadaw_external_fx_smoke PRIVATE vitadaw_core
        juce::juce_audio_devices juce::juce_audio_formats juce::juce_gui_basics)
    target_compile_definitions(vitadaw_external_fx_smoke PRIVATE
        JUCE_USE_FLAC=0 JUCE_USE_MP3AUDIOFORMAT=0 JUCE_USE_OGGVORBIS=0 JUCE_USE_CURL=0 JUCE_WEB_BROWSER=0)
    # Only the native file chooser is replaced by a fixture path in the smoke executable.
    set_property(SOURCE src/vitadaw/platform/juce/ExternalPluginWindow.cpp APPEND PROPERTY
        COMPILE_DEFINITIONS "$<$<STREQUAL:$<TARGET_PROPERTY:NAME>,vitadaw_external_fx_smoke>:VITADAW_FX_SMOKE=1>")
    add_dependencies(vitadaw_external_fx_smoke vitadaw_plugin_host)
    set_property(TARGET vitadaw_external_fx_smoke APPEND PROPERTY LINK_DEPENDS "$<TARGET_FILE:vitadaw_plugin_host>")
    add_custom_command(TARGET vitadaw_external_fx_smoke POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:vitadaw_plugin_host>"
            "$<TARGET_FILE_DIR:vitadaw_external_fx_smoke>/$<TARGET_FILE_NAME:vitadaw_plugin_host>"
        VERBATIM)
endif()

# JUCE's VST3 format is needed for editor windows and live monitor playback.
# Keep the processor dependency out of the engine and all normal tests.
function(vitadaw_enable_monitor target)
    target_link_libraries(${target} PRIVATE juce::juce_audio_processors)
    if(APPLE)
        target_link_libraries(${target} PRIVATE "-framework CoreAudioKit")
    endif()
    target_compile_definitions(${target} PRIVATE JUCE_PLUGINHOST_VST3=1 JUCE_PLUGINHOST_AU=$<BOOL:${APPLE}>)
endfunction()
vitadaw_enable_monitor(vitadaw_app)
if(VITADAW_BUILD_TESTS)
    vitadaw_enable_monitor(vitadaw_external_fx_smoke)
    add_executable(vitadaw_monitor_smoke EXCLUDE_FROM_ALL tests/MonitorPluginSmoke.cpp)
    target_include_directories(vitadaw_monitor_smoke PRIVATE src)
    target_compile_features(vitadaw_monitor_smoke PRIVATE cxx_std_20)
    target_compile_definitions(vitadaw_monitor_smoke PRIVATE JUCE_USE_CURL=0 JUCE_WEB_BROWSER=0)
    vitadaw_enable_monitor(vitadaw_monitor_smoke)
endif()
