#pragma once
// What the client saw of a session, for the server's log ("客户端的情况",
// docs/protocol.md). Some faults show only at the client: pictures that came
// and were not shown, a network that went silent, a decoder that gave up. Its
// own log stays on a computer that nobody looks at from here, so it says in
// numbers what it saw: who it is when a session starts, then about once a
// minute while pictures come. The server writes a line of each.
//
// Numbers, versions and a few fixed words only. Never what is typed, copied
// or shown, and no names of windows, applications or files.
//
// Platform independent: the message and its line.
#include <cstdint>
#include <optional>
#include <string>

namespace rdm {

// rdaccel application message type (RDA_MSG_USER_FIRST + 0x18), client to
// server. A server older than 7.6.2 ignores it.
constexpr uint32_t kClientReportMessageType = 0x10018;

struct ClientReport {
  // Said when a session starts, and again after it moved.
  struct Who {
    std::string version;            // rdmachine's: "7.6.2"
    int64_t build = 0;              // of the application (its commit count); 0 = not known
    std::string system;             // macOS: "27.3"
    int32_t width = 0, height = 0;  // the picture's part of the window, in points
    double scale = 0;               // that screen's pixels per point
    bool full_screen = false;
    // This window lost a session before: why it ended, as the client saw it
    // ("connection_lost"), and how long ago. Empty: it did not.
    std::string lost;
    double away_s = 0;

    bool operator==(const Who&) const = default;
  };
  std::optional<Who> who;

  // Since the last report. Times in milliseconds unless they say otherwise.
  struct Seen {
    double seconds = 0;            // how long that is
    uint64_t came = 0, shown = 0;  // pictures; one that is followed by the next before its turn is not shown
    double late = 0, latest = 0;   // from a picture's coming to its being on the screen: on average, at most
    double enlarging = 0;          // of that, enlarging it took at most (docs/upscaler.md)
    // Inputs on a still screen (a key, a click, a scroll) and how long until
    // the picture that answered was on the screen: the overlay's 操作到画面.
    uint64_t answers = 0;
    double answer = 0, slowest = 0;
    uint64_t silences = 0;  // times that nothing was heard from the server for some seconds
    double silent_s = 0;    // ... the longest
    uint64_t decode_errors = 0, keyframes = 0;  // keyframes: asked for

    bool operator==(const Seen&) const = default;
  };
  std::optional<Seen> seen;

  // This computer's microphone was open for an application over there
  // (docs/microphone.md), said once it is not any more. Numbers only, nothing
  // of the sound.
  struct Microphone {
    double seconds = 0;
    uint64_t packets = 0;  // 20 ms each
    // From opening it to its first sound; and to the echo's being cancelled.
    // Negative: that did not happen.
    double start_ms = -1, cancel_ms = -1;
    double first_db = 0, after_db = 0;  // mean levels, dBFS: the first 5 s, and after them
    std::string problem;                // MicrophoneOffer::problem at the end

    bool operator==(const Microphone&) const = default;
  };
  std::optional<Microphone> microphone;

  bool operator==(const ClientReport&) const = default;
};

// JSON: {"who":{...}}, {"seen":{...}} or {"microphone":{...}}, or several.
std::string EncodeClientReport(const ClientReport& r);
// nullopt for anything that is not a JSON object with one of them; missing
// and mistyped fields keep their defaults (so later fields can be added).
std::optional<ClientReport> DecodeClientReport(const std::string& payload);

// The line for the log.
std::string DescribeClientReport(const ClientReport& r);

// `s` for a log line when it came over the network: letters, digits, '.', '_'
// and '-' as they are, anything else as '?', 32 characters at most.
std::string PlainWord(const std::string& s);

}  // namespace rdm
