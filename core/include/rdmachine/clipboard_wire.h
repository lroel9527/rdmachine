#pragma once
// The clipboard's messages on the picture connection (docs/protocol.md,
// "剪贴板"): rdaccel application messages, reliable, ordered and encrypted.
//
// Version 3: nothing leaves a computer until the other side pastes it.
// Version 4: copied files and folders too (an announcement lists them,
// file_transfer.h carries them).
// Version 5: announcement ids are unique (random, not counted per session),
// so a paste of files goes on across new copies and reconnects; fetches may
// go on from where an earlier one stopped.
// Version 6: a hello says which copy announced in an earlier session is still
// on the clipboard ("current"); an announcement is confirmed (an ack with its
// id and 0 bytes); a copy of many files is announced by their
// number and listed when somebody pastes; announcements and lists may come
// packed (Zstandard).
//   hello    (both ways, first)  {"version":3}
//   announce (copying side)      something was copied: its formats, nothing else
//   request  (pasting side)      an application is pasting: send this format
//   offer    (copying side)      the answer: the format's size
//   data     (copying side)      its bytes, in order
//   ack      (pasting side)      how many bytes are written
//   cancel   (either side)       an offer is given up
// A peer that never says hello (or says an earlier version) is an older
// version: the server gives it plain text as kClipboardTextMessageType, as
// before. A version 3 peer gets no files (their names come as text).
//
// Platform independent: encoding and checks only.
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "rdmachine/file_transfer.h"

namespace rdm {

// Plain UTF-8 text, the only clipboard message before version 1
// (rdaccel's RDA_MSG_CLIPBOARD_TEXT).
constexpr uint32_t kClipboardTextMessageType = 1;
// rdaccel application message types (RDA_MSG_USER_FIRST + 5 ... + 11).
constexpr uint32_t kClipboardHelloMessageType = 0x10005;
constexpr uint32_t kClipboardOfferMessageType = 0x10006;
constexpr uint32_t kClipboardDataMessageType = 0x10007;
constexpr uint32_t kClipboardAckMessageType = 0x10008;
constexpr uint32_t kClipboardCancelMessageType = 0x10009;
constexpr uint32_t kClipboardAnnounceMessageType = 0x1000A;
constexpr uint32_t kClipboardRequestMessageType = 0x1000B;
constexpr uint32_t kClipboardPackedMessageType = 0x10017;  // an announcement or a list, compressed

constexpr int kClipboardVersion = 6;
// The first version that fetches at paste time (announce, request, ...).
constexpr int kClipboardPromiseVersion = 3;
// The first version with files.
constexpr int kClipboardFilesVersion = 4;
// The first version whose announcement ids are unique across sessions.
constexpr int kClipboardUniqueCopyVersion = 5;
// The first version that says "current", counts files and packs.
constexpr int kClipboardCurrentVersion = 6;

// Formats, as MIME types (the same names on every system).
inline constexpr std::string_view kMimeText = "text/plain";  // UTF-8
inline constexpr std::string_view kMimeRtf = "text/rtf";
inline constexpr std::string_view kMimeHtml = "text/html";   // UTF-8
inline constexpr std::string_view kMimePng = "image/png";

struct ClipboardHello {
  int version = kClipboardVersion;
  // The last copy announced to this peer in an earlier session: `current` when
  // it is still what is on the clipboard (a paste of it works again), `gone`
  // when something else has been copied since. Neither when this side cannot
  // say: there was none, or its program has been started anew.
  uint64_t current = 0;
  uint64_t gone = 0;

  bool operator==(const ClipboardHello&) const = default;
};

std::string EncodeClipboardHello(const ClipboardHello& h);
std::optional<ClipboardHello> DecodeClipboardHello(std::string_view payload);

// announce: {"id":3,"formats":["text/plain","image/png"]}, and from version
// 4 "files":[...] (file_transfer.h's entries, a name each) when files or
// folders were copied.
struct ClipboardAnnounce {
  uint64_t id = 0;  // the copying side's (version 5: random, unique; earlier: counted)
  std::vector<std::string> formats;
  std::vector<FileEntry> files;
  // How many files were copied, when `files` does not list them ("count"):
  // up to kMaxCopiedFiles they are listed on request, more are not offered.
  uint64_t file_count = 0;

  bool operator==(const ClipboardAnnounce&) const = default;
};
std::string EncodeClipboardAnnounce(const ClipboardAnnounce& a);
std::optional<ClipboardAnnounce> DecodeClipboardAnnounce(std::string_view payload);

// packed: the type of the message inside (4 bytes, little endian), then its
// payload as one Zstandard frame that records its size. Empty when it is over
// kMaxUnpackedBytes, which the other side would not take.
constexpr size_t kMaxUnpackedBytes = 64u << 20;
std::string PackClipboardMessage(uint32_t type, std::string_view payload);
struct UnpackedMessage {
  uint32_t type = 0;
  std::string payload;
};
std::optional<UnpackedMessage> UnpackClipboardMessage(std::string_view payload);

// request: {"announce":3,"id":1,"format":"text/plain"}
struct ClipboardRequest {
  uint64_t announce = 0;
  uint64_t id = 0;  // the pasting side's own numbering; the offer answering it says so
  std::string format;

  bool operator==(const ClipboardRequest&) const = default;
};
std::string EncodeClipboardRequest(const ClipboardRequest& r);
std::optional<ClipboardRequest> DecodeClipboardRequest(std::string_view payload);

// offer: {"id":4,"request":1,"format":"text/plain","size":12}; or, when the
// request cannot be answered, {"id":4,"request":1,"skipped":"gone"} ("gone":
// copied over since; "too_large": over the limit).
struct ClipboardOffer {
  uint64_t id = 0;       // the sender's own numbering
  uint64_t request = 0;  // the request it answers
  std::string format;
  uint64_t size = 0;
  std::string skipped;

  bool operator==(const ClipboardOffer&) const = default;
};
std::string EncodeClipboardOffer(const ClipboardOffer& o);
std::optional<ClipboardOffer> DecodeClipboardOffer(std::string_view payload);

// data: id, offset (little endian: 8 + 8 bytes), then the bytes.
struct ClipboardDataHeader {
  uint64_t id = 0;
  uint64_t offset = 0;
};
constexpr size_t kClipboardDataHeaderSize = 16;
std::string EncodeClipboardData(const ClipboardDataHeader& h, std::string_view bytes);
// The header, with the bytes after it in *bytes (pointing into payload).
std::optional<ClipboardDataHeader> DecodeClipboardData(std::string_view payload, std::string_view* bytes);

// ack: id, bytes written so far (8 + 8).
struct ClipboardAck {
  uint64_t id = 0;
  uint64_t bytes = 0;

  bool operator==(const ClipboardAck&) const = default;
};
std::string EncodeClipboardAck(const ClipboardAck& a);
std::optional<ClipboardAck> DecodeClipboardAck(std::string_view payload);

// cancel: {"id":7,"from_sender":true,"reason":"superseded"}. from_sender
// tells which side's offer `id` numbers (each side numbers its own).
struct ClipboardCancel {
  uint64_t id = 0;
  bool from_sender = false;
  std::string reason;  // "superseded", "refused", "too_large", "error", ...

  bool operator==(const ClipboardCancel&) const = default;
};
std::string EncodeClipboardCancel(const ClipboardCancel& c);
std::optional<ClipboardCancel> DecodeClipboardCancel(std::string_view payload);

}  // namespace rdm
