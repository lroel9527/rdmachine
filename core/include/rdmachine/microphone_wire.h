#pragma once
// The client's microphone for the applications on the server ("麦克风",
// docs/protocol.md; docs/microphone.md): the client offers it, the server says
// how things stand. The client opens its microphone only while the server
// says that an application records, and closes it when none does any more.
//
// Platform independent: the messages only. The voice itself goes in rdaccel's
// datagrams (rda_viewer_submit_voice).
#include <cstdint>
#include <optional>
#include <string>

namespace rdm {

// rdaccel application message type (RDA_MSG_USER_FIRST + 0x19), client to
// server, on the main picture's connection: said on every new one while the
// user has it switched on, and on every change. A server older than 7.7.0
// ignores it.
constexpr uint32_t kMicrophoneOfferMessageType = 0x10019;

struct MicrophoneOffer {
  bool on = false;
  // Why it gives no sound, for the server's menu and log: "no_permission",
  // "no_device", "failed", or "not_taken" (it is heard here, and the picture's
  // connection does not take it). Empty: nothing is wrong as far as it knows.
  std::string problem;

  bool operator==(const MicrophoneOffer&) const = default;
};

// JSON: {"on":true}, {"on":true,"problem":"no_permission"}
std::string EncodeMicrophoneOffer(const MicrophoneOffer& m);
// nullopt for anything that is not a JSON object; a missing or mistyped
// field keeps its default (so later fields can be added).
std::optional<MicrophoneOffer> DecodeMicrophoneOffer(const std::string& payload);

// rdaccel application message type (RDA_MSG_USER_FIRST + 0x1A), server to
// client: once when the picture connection is up, then on every change. A
// client that never hears it talks to an older server.
constexpr uint32_t kMicrophoneStateMessageType = 0x1001A;

// Always exactly one of these.
enum class MicrophoneState {
  kNoDriver,     // the driver is not installed, or macOS has not loaded it
  kOff,          // the server's setting is off, or the session is view-only
  kLoginWindow,  // the server is at the login window: no applications there
  kAvailable,    // it could be used; the client does not offer it
  kReady,        // the microphone is there and nobody records from it
  kRecording,    // an application records: the client's microphone is to be open
};

// "no_driver", "off", "login_window", "available", "ready", "recording".
const char* MicrophoneStateName(MicrophoneState s);

// JSON: {"state":"recording"}
std::string EncodeMicrophoneState(MicrophoneState s);
// nullopt also for a state this version does not know: whatever it means, it
// is no reason to open a microphone.
std::optional<MicrophoneState> DecodeMicrophoneState(const std::string& payload);

// The client overlay's line while its user has the microphone switched on
// (docs/microphone.md, 2). `state`: what the server said (none: it is older);
// `problem`: this side's, as in MicrophoneOffer; `kbps`: what goes out now.
std::string MicrophoneLine(std::optional<MicrophoneState> state, const std::string& problem, double kbps);

}  // namespace rdm
