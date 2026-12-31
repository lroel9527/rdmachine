# The driver in the tests' own process, with a host of theirs: the sound
# service has no part in it and no audio device is opened
# (docs/microphone.md, 1.1, M5).
add_executable(rdm_microphone_tests test_sample_store.cpp test_driver.cpp ../driver.cpp)
target_include_directories(rdm_microphone_tests PRIVATE ${PROJECT_SOURCE_DIR}/microphone)
target_compile_definitions(rdm_microphone_tests PRIVATE
  RDM_TEST_DRIVER_BINARY="$<TARGET_FILE:rdmachine-microphone>"
  RDM_TEST_DRIVER_PLIST="${PROJECT_SOURCE_DIR}/packaging/macos/microphone-Info.plist.in")
target_link_libraries(rdm_microphone_tests PRIVATE GTest::gtest_main "-framework CoreFoundation")
add_dependencies(rdm_microphone_tests rdmachine-microphone)
include(GoogleTest)
gtest_discover_tests(rdm_microphone_tests PROPERTIES ENVIRONMENT "RDACCEL_AUDIO_NULL_OUTPUT=1;RDACCEL_AUDIO_NULL_INPUT=1")
# It cannot make a sound: it refers to no function that could (M4).
add_test(NAME MicrophoneDriver.RefersToNothingThatCouldPlay
  COMMAND ${PROJECT_SOURCE_DIR}/packaging/macos/check-microphone-driver.sh $<TARGET_FILE:rdmachine-microphone>)

# Records from the installed driver (listen.sh); not run by ctest.
add_executable(rdm_microphone_listen listen.mm)
set_source_files_properties(listen.mm PROPERTIES COMPILE_OPTIONS -fobjc-arc)
target_link_libraries(rdm_microphone_listen PRIVATE rdm_microphone_devices "-framework AVFoundation" "-framework Foundation")
