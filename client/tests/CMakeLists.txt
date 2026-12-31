add_executable(rdm_client_tests test_upscaler.mm test_picture_presenter.mm test_window_upscale.mm test_window_input.mm
  test_connections.mm test_stats_fields.mm test_keyboard_grab.mm test_ime_typist.cpp test_report_book.cpp
  test_app_update.mm test_menu.mm ../app_delegate.mm ../connections.mm ../remote_window.mm ../ime_typist.cpp ../picture_presenter.mm
  ../client_support.mm ../keyboard_grab.mm ../input_source_icon.mm ../app_update.mm ../report_book.cpp)
target_compile_options(rdm_client_tests PRIVATE -fobjc-arc)
target_include_directories(rdm_client_tests PRIVATE ${PROJECT_SOURCE_DIR}/client)
target_link_libraries(rdm_client_tests PRIVATE rdm_upscaler rdmachine::session GTest::gtest_main
  "-framework AppKit" "-framework Carbon" "-framework CoreGraphics" "-framework CoreText" "-framework IOSurface"
  "-framework QuartzCore" "-framework AVFoundation")
include(GoogleTest)
# Needs a Metal device (any Mac this builds on has one); the tests skip without.
# The window tests make a window but never put it on screen.
# No test opens a sound device, for playing or for listening. One at a time:
# they share this program's user defaults.
gtest_discover_tests(rdm_client_tests DISCOVERY_TIMEOUT 30 PROPERTIES RESOURCE_LOCK rdm_client_defaults
                     ENVIRONMENT "RDACCEL_AUDIO_NULL_OUTPUT=1;RDACCEL_AUDIO_NULL_INPUT=1")
