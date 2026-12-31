#include "rdmachine/microphone_wire.h"

#include <cstdio>

#include <nlohmann/json.hpp>

#include "rdmachine/client_report.h"

namespace rdm {
namespace {

constexpr MicrophoneState kStates[] = {MicrophoneState::kNoDriver,  MicrophoneState::kOff,   MicrophoneState::kLoginWindow,
                                       MicrophoneState::kAvailable, MicrophoneState::kReady, MicrophoneState::kRecording};

nlohmann::json Parse(const std::string& payload) {
  return nlohmann::json::parse(payload, nullptr, /*allow_exceptions=*/false);
}

}  // namespace

std::string EncodeMicrophoneOffer(const MicrophoneOffer& m) {
  nlohmann::json j = {{"on", m.on}};
  if (!m.problem.empty()) j["problem"] = m.problem;
  return j.dump();
}

std::optional<MicrophoneOffer> DecodeMicrophoneOffer(const std::string& payload) {
  const nlohmann::json j = Parse(payload);
  if (!j.is_object()) return std::nullopt;
  MicrophoneOffer m;
  if (auto it = j.find("on"); it != j.end() && it->is_boolean()) m.on = it->get<bool>();
  if (auto it = j.find("problem"); it != j.end() && it->is_string()) m.problem = PlainWord(it->get<std::string>());
  return m;
}

const char* MicrophoneStateName(MicrophoneState s) {
  switch (s) {
    case MicrophoneState::kNoDriver: return "no_driver";
    case MicrophoneState::kOff: return "off";
    case MicrophoneState::kLoginWindow: return "login_window";
    case MicrophoneState::kAvailable: return "available";
    case MicrophoneState::kReady: return "ready";
    case MicrophoneState::kRecording: return "recording";
  }
  return "";
}

std::string EncodeMicrophoneState(MicrophoneState s) {
  return nlohmann::json{{"state", MicrophoneStateName(s)}}.dump();
}

std::optional<MicrophoneState> DecodeMicrophoneState(const std::string& payload) {
  const nlohmann::json j = Parse(payload);
  if (!j.is_object()) return std::nullopt;
  const auto it = j.find("state");
  if (it == j.end() || !it->is_string()) return std::nullopt;
  for (MicrophoneState s : kStates) {
    if (it->get_ref<const std::string&>() == MicrophoneStateName(s)) return s;
  }
  return std::nullopt;
}

std::string MicrophoneLine(std::optional<MicrophoneState> state, const std::string& problem, double kbps) {
  auto off = [](const char* why) { return std::string("Mic: off (") + why + ")"; };
  if (!state) return off("needs a newer server");
  switch (*state) {
    case MicrophoneState::kNoDriver: return off("server's driver is not installed");
    case MicrophoneState::kOff: return off("server's setting, or view only");
    case MicrophoneState::kLoginWindow: return off("login window");
    default: break;
  }
  if (problem == "no_permission") return off("this Mac needs the Microphone permission");
  if (problem == "no_device") return off("this Mac has no microphone");
  if (problem == "not_taken") return off("the server does not take it");
  if (!problem.empty()) return off("this Mac's microphone does not open");
  if (*state == MicrophoneState::kAvailable) return "Mic: starting";
  if (*state == MicrophoneState::kReady) return "Mic: ready";
  if (kbps <= 0) return "Mic: in use";
  char b[48];
  std::snprintf(b, sizeof b, "Mic: in use · %.0f kbps", kbps);
  return b;
}

}  // namespace rdm
