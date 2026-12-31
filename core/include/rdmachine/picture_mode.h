#pragma once
// How the picture is sent ("文字模式", docs/protocol.md). Text mode is for
// links far too slow for the whole picture (tens of kbps to a few hundred):
// the server spends what there is on text that is sharp, and photos and
// video update a few times a second at most. The client asks, as it is the
// one that knows its link; the server tells rdaccel (rda_host_set_text_mode),
// which does the work.
//
// Platform independent: the message only.
#include <cstdint>
#include <optional>
#include <string>

namespace rdm {

// rdaccel application message type (RDA_MSG_USER_FIRST + 4), client to
// server: change the picture mode of the running session.
constexpr uint32_t kPictureModeMessageType = 0x10004;

struct PictureMode {
  bool text_mode = false;

  bool operator==(const PictureMode&) const = default;
};

// JSON: {"text_mode":true}
std::string EncodePictureMode(const PictureMode& m);
// nullopt for anything that is not a JSON object; a missing or mistyped
// field keeps its default (so later fields can be added).
std::optional<PictureMode> DecodePictureMode(const std::string& payload);

// rdaccel application message type (RDA_MSG_USER_FIRST + 0x16), client to
// server: whether anybody can see the picture ("看不见时不发画面",
// docs/protocol.md). Paused: the client's window is minimized, covered, on
// another desktop, or its screen is locked; the server tells rdaccel
// (rda_host_set_picture_paused), which sends no picture until it is seen
// again. It is about the picture of the connection it comes on: each display
// of an extended desktop has its own window and its own pause. A session
// starts unpaused.
constexpr uint32_t kPictureControlMessageType = 0x10016;

struct PictureControl {
  bool paused = false;

  bool operator==(const PictureControl&) const = default;
};

// JSON: {"paused":true}. Decoding as DecodePictureMode.
std::string EncodePictureControl(const PictureControl& m);
std::optional<PictureControl> DecodePictureControl(const std::string& payload);

}  // namespace rdm
