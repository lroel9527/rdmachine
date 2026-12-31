# RDMachine Microphone: the driver of the microphone applications on the
# server see (docs/microphone.md, 4). packaging/macos/make-microphone-driver.sh
# puts the binary into "RDMachine Microphone.driver".
add_library(rdmachine-microphone MODULE driver.cpp)
set_target_properties(rdmachine-microphone PROPERTIES PREFIX "" SUFFIX ""
  LIBRARY_OUTPUT_DIRECTORY ${CMAKE_RUNTIME_OUTPUT_DIRECTORY})
# An exception that left the driver would end macOS's sound service.
target_compile_options(rdmachine-microphone PRIVATE -fno-exceptions -fno-rtti -fvisibility=hidden)
target_link_options(rdmachine-microphone PRIVATE LINKER:-dead_strip_dylibs)
target_link_libraries(rdmachine-microphone PRIVATE "-framework CoreFoundation")

# The driver's devices as others see them, and a look at them from outside.
add_library(rdm_microphone_devices STATIC devices.cpp)
target_include_directories(rdm_microphone_devices PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(rdm_microphone_devices PUBLIC "-framework CoreAudio" "-framework CoreFoundation")
add_executable(rdmachine-microphone-probe probe.cpp)
target_link_libraries(rdmachine-microphone-probe PRIVATE rdm_microphone_devices "-framework AudioToolbox")
