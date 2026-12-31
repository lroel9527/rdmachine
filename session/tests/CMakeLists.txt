add_executable(rdm_session_tests
  test_storage.cpp
  test_live_stats.cpp
  test_kept_desktop.cpp
  test_capture_keeper.cpp
  test_remote_session.cpp
  test_media_e2e.cpp
  test_daemon.cpp
  test_daemon_e2e.cpp
  test_virtual_microphone.cpp
  test_ime_bridge.cpp test_ime_state_tracker.cpp test_ime_key_judge.cpp test_input_icon_cache.cpp)
# The real NSPasteboard; needs a logged-in session (a pasteboard server).
# The real virtual display (RDM_TEST_VIRTUAL_DESKTOP=1: it rearranges the displays).
# The File Provider extension, in the test's own process (no domain is added).
target_sources(rdm_session_tests PRIVATE test_system_clipboard_mac.mm test_virtual_desktop_mac.mm test_file_target_mac.mm
  ${PROJECT_SOURCE_DIR}/fileprovider/files_extension.m)
set_source_files_properties(test_system_clipboard_mac.mm test_virtual_desktop_mac.mm test_file_target_mac.mm
  ${PROJECT_SOURCE_DIR}/fileprovider/files_extension.m PROPERTIES COMPILE_OPTIONS -fobjc-arc)
target_link_libraries(rdm_session_tests PRIVATE "-framework UniformTypeIdentifiers")
target_link_libraries(rdm_session_tests PRIVATE rdmachine::session GTest::gtest_main)
target_include_directories(rdm_session_tests PRIVATE ${PROJECT_SOURCE_DIR}/core/tests)
include(GoogleTest)
# One at a time: the end-to-end tests capture the real screen (two
# ScreenCaptureKit streams starting at once can hang on macOS) and the Mac
# clipboard tests share the system pasteboard.
# The sound player never opens an output device in a test (rdaccel's null
# device, forced by the variable whatever a test asks for; docs/audio.md), and
# no test opens a microphone (docs/microphone.md, M5).
gtest_discover_tests(rdm_session_tests DISCOVERY_TIMEOUT 30 PROPERTIES RESOURCE_LOCK rdm_screen_and_pasteboard
                     ENVIRONMENT "RDACCEL_AUDIO_NULL_OUTPUT=1;RDACCEL_AUDIO_NULL_INPUT=1")
