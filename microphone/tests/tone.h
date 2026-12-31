#pragma once
// The sound the checks put through the installed driver: a function of the
// sample's position on the device's time line alone, so that whoever records
// it can tell for every sample whether it is the right one in its place.
#include <cmath>

namespace rdm::microphone {

inline float Tone(double at) {
  return 0.2f * static_cast<float>(std::sin(at * 0.05) * (0.6 + 0.4 * std::sin(at * 0.00037)));
}

}  // namespace rdm::microphone
