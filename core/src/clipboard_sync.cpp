#include "rdmachine/clipboard_sync.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <map>
#include <utility>

namespace rdm {

std::optional<ClipboardMode> ParseClipboardMode(std::string_view s) {
  if (s == "both") return ClipboardMode::kBoth;
  if (s == "send") return ClipboardMode::kSend;
  if (s == "receive") return ClipboardMode::kReceive;
  if (s == "off") return ClipboardMode::kOff;
  return std::nullopt;
}

const char* ClipboardModeName(ClipboardMode m) {
  switch (m) {
    case ClipboardMode::kBoth:
      return "both";
    case ClipboardMode::kSend:
      return "send";
    case ClipboardMode::kReceive:
      return "receive";
    case ClipboardMode::kOff:
      return "off";
  }
  return "?";
}

bool IsValidUtf8(std::string_view s) {
  size_t i = 0;
  const size_t n = s.size();
  while (i < n) {
    const auto c = static_cast<unsigned char>(s[i]);
    if (c < 0x80) {
      ++i;
      continue;
    }
    size_t len;
    uint32_t cp;
    if ((c & 0xE0) == 0xC0) {
      len = 2;
      cp = c & 0x1F;
    } else if ((c & 0xF0) == 0xE0) {
      len = 3;
      cp = c & 0x0F;
    } else if ((c & 0xF8) == 0xF0) {
      len = 4;
      cp = c & 0x07;
    } else {
      return false;
    }
    if (n - i < len) return false;
    for (size_t k = 1; k < len; ++k) {
      const auto cc = static_cast<unsigned char>(s[i + k]);
      if ((cc & 0xC0) != 0x80) return false;
      cp = (cp << 6) | (cc & 0x3F);
    }
    static constexpr uint32_t kMin[] = {0, 0, 0x80, 0x800, 0x10000};
    if (cp < kMin[len] || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
    i += len;
  }
  return true;
}

const std::string* ClipboardContent::Find(std::string_view mime) const {
  for (const auto& f : formats) {
    if (f.mime == mime) return &f.data;
  }
  return nullptr;
}

ClipboardContent ClipboardContent::Text(std::string text) {
  ClipboardContent c;
  c.formats.push_back({std::string(kMimeText), std::move(text)});
  return c;
}

namespace {

// Data messages: small enough to interleave with other messages, large
// enough to keep the per-message cost low.
constexpr size_t kChunk = 128 * 1024;
// What the peer may have queued here before the sync thread takes it: twice
// what one of these has on its way at most; more means a broken peer.
constexpr size_t kMaxQueuedBytes = 96u << 20;
// Up to here a format goes on the message channel, ahead of the picture and of
// any file on its way; more goes below the picture (rdaccel's bulk channel).
constexpr size_t kShort = 64 * 1024;
// How much of it may be on its way there without an acknowledgement: with a
// file's 32 MiB (FileTransfer) less than an older peer queues (64 MiB).
constexpr uint64_t kMaxUnacked = 16ull << 20;
// An announcement goes packed from here on, and lists its files as long as it
// stays under the second number (what 1000 files took before version 6).
constexpr size_t kPackFrom = 1024;
constexpr size_t kMaxAnnouncement = 64 * 1024;
// Not a message type: a promise asking the sync thread to fetch (no format:
// the list of the copy's files).
constexpr uint32_t kLocalFetchEvent = 0;

uint64_t SteadyUs() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

bool CanSend(ClipboardMode m) { return m == ClipboardMode::kBoth || m == ClipboardMode::kSend; }
bool CanReceive(ClipboardMode m) { return m == ClipboardMode::kBoth || m == ClipboardMode::kReceive; }

bool KnownMime(std::string_view m) { return m == kMimeText || m == kMimeRtf || m == kMimeHtml || m == kMimePng; }
bool TextMime(std::string_view m) { return m == kMimeText || m == kMimeHtml; }

std::string Mib(uint64_t bytes) {
  char buf[32];
  snprintf(buf, sizeof buf, "%.1f MiB", static_cast<double>(bytes) / (1 << 20));
  return buf;
}

}  // namespace

// ---- promises ------------------------------------------------------------

struct ClipboardPromise::Hub {
  struct Result {
    bool requested = false;
    bool done = false;
    bool ok = false;
    std::string data;
    uint64_t progress_us = 0;  // last sign of life (steady clock)
  };
  std::mutex mu;
  std::condition_variable cv;
  ClipboardSync* sync = nullptr;  // null once the sync has stopped
  uint64_t announce = 0;          // the peer's current announcement; promises of others are void
  std::map<std::string, Result> results;  // by MIME type
  // The files of a copy that was announced by their number.
  enum class List { kNotAsked, kAsked, kHere, kFailed } list = List::kNotAsked;
  std::vector<std::string> paths;
};

ClipboardPromise::ClipboardPromise(std::shared_ptr<Hub> hub, uint64_t announce, std::vector<std::string> formats,
                                   Files files)
    : hub_(std::move(hub)), announce_(announce), formats_(std::move(formats)), files_(std::move(files)) {}

std::optional<std::string> ClipboardPromise::FilePath(size_t i, const std::function<bool(const std::string&)>& there,
                                                      const std::function<void()>& pump, int wait_ms) {
  const uint64_t limit = static_cast<uint64_t>(wait_ms) * 1000;
  auto pause = [&] {
    if (pump) {
      pump();
    } else {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
  };
  if (i >= files_.count || waited_us_ >= limit) return std::nullopt;
  std::string path;
  {
    std::unique_lock lock(hub_->mu);
    if (files_.paths.empty()) {
      // Only their number is known so far: the peer is asked now that somebody pastes.
      const uint64_t asked = SteadyUs();
      while (hub_->announce == announce_ && hub_->sync && hub_->list != Hub::List::kHere) {
        if (hub_->list == Hub::List::kFailed || SteadyUs() - asked > 30'000'000) return std::nullopt;
        if (hub_->list == Hub::List::kNotAsked) {
          hub_->list = Hub::List::kAsked;
          hub_->sync->PostLocalFetch(announce_, {});
        }
        lock.unlock();
        pause();
        lock.lock();
      }
      if (hub_->announce != announce_ || !hub_->sync || hub_->paths.size() != files_.count) return std::nullopt;
      files_.paths = hub_->paths;
    }
    path = files_.paths[i];
  }
  const uint64_t begin = SteadyUs(), before = waited_us_;
  while (!there(path)) {
    if (!files_.target->Offered(files_.key)) return std::nullopt;
    if (before + (SteadyUs() - begin) >= limit) {
      waited_us_ = limit;
      return std::nullopt;
    }
    pause();
  }
  waited_us_ = 0;
  // (Looked at last: a copy that cannot be pasted any more has its files on disk for a while.)
  if (!files_.target->Offered(files_.key)) return std::nullopt;
  return path;
}

void Clipboard::Leave(const std::string& peer, const Left& left) {
  std::lock_guard lock(left_mu_);
  left_[peer] = left;
}

std::optional<Clipboard::Left> Clipboard::LeftBy(const std::string& peer) const {
  std::lock_guard lock(left_mu_);
  auto it = left_.find(peer);
  return it == left_.end() ? std::nullopt : std::optional(it->second);
}

std::optional<std::string> ClipboardPromise::FetchFormat(const std::string& mime, const std::function<void()>& pump,
                                                         int stall_ms) {
  std::unique_lock lock(hub_->mu);
  if (hub_->announce != announce_ || !hub_->sync) return std::nullopt;
  if (!hub_->results[mime].requested) {
    Hub::Result& r = hub_->results[mime];
    r.requested = true;
    r.progress_us = SteadyUs();
    // Under the hub's lock, so the sync cannot go away meanwhile (it clears
    // hub->sync under this lock before it stops).
    hub_->sync->PostLocalFetch(announce_, mime);
  }
  while (true) {
    if (hub_->announce != announce_ || !hub_->sync) return std::nullopt;  // replaced, or the session ended
    Hub::Result& r = hub_->results[mime];
    if (r.done) {
      if (!r.ok) return std::nullopt;
      return r.data;
    }
    if (SteadyUs() - r.progress_us > static_cast<uint64_t>(stall_ms) * 1000) {
      r.done = true;  // later calls give up at once too
      r.ok = false;
      return std::nullopt;
    }
    hub_->cv.wait_for(lock, std::chrono::milliseconds(20));
    if (pump) {
      lock.unlock();
      pump();
      lock.lock();
    }
  }
}

// ---- transfers -----------------------------------------------------------

struct ClipboardSync::Outgoing {
  uint64_t id = 0;
  std::string data;
  uint64_t sent = 0, acked = 0;  // all sent: only the last acknowledgement is missing
};

struct ClipboardSync::Incoming {
  uint64_t id = 0;
  std::string mime;
  uint64_t size = 0;
  std::string data;
};

ClipboardSync::ClipboardSync(std::shared_ptr<Clipboard> clipboard, SendFn send, Options options)
    : clipboard_(std::move(clipboard)),
      send_(std::move(send)),
      options_(std::move(options)),
      hub_(std::make_shared<ClipboardPromise::Hub>()) {
  hub_->sync = this;
  FileTransfer::Options fo;
  fo.target = options_.file_target;
  fo.staging_dir = options_.file_staging_dir;
  fo.clock = options_.clock;
  fo.log = options_.log;
  fo.send_bulk = options_.send_bulk;
  fo.bulk_queued = options_.bulk_queued;
  fo.send_list = [this](uint32_t type, std::string_view payload) {
    if (!PeerSpeaks(kClipboardCurrentVersion) || payload.size() < kPackFrom) return SendBulk(type, payload);
    const std::string packed = PackClipboardMessage(type, payload);
    return !packed.empty() && SendBulk(kClipboardPackedMessageType, packed);
  };
  fo.wake = [this] {
    {
      std::lock_guard lock(mu_);
      if (stop_) return;
      files_wake_ = true;
    }
    wake_.notify_all();
  };
  fo.listed = [this](uint64_t key, std::optional<std::vector<std::string>> paths) {
    {
      std::lock_guard lock(hub_->mu);
      if (hub_->announce != key) return;
      hub_->list = paths ? ClipboardPromise::Hub::List::kHere : ClipboardPromise::Hub::List::kFailed;
      if (paths) hub_->paths = std::move(*paths);
    }
    hub_->cv.notify_all();
  };
  files_ = std::make_unique<FileTransfer>(send_, std::move(fo));
}

ClipboardSync::~ClipboardSync() { Stop(); }

bool ClipboardSync::IsClipboardMessage(uint32_t type) {
  return type == kClipboardTextMessageType || type == kClipboardHelloMessageType ||
         type == kClipboardOfferMessageType || type == kClipboardDataMessageType ||
         type == kClipboardAckMessageType || type == kClipboardCancelMessageType ||
         type == kClipboardAnnounceMessageType || type == kClipboardRequestMessageType ||
         type == kClipboardPackedMessageType || IsFileMessage(type);
}

uint64_t ClipboardSync::Now() const { return options_.clock ? options_.clock() : SteadyUs(); }

void ClipboardSync::Log(const std::string& line) {
  if (options_.log) options_.log("clipboard: " + line);
}

void ClipboardSync::Start() {
  if (options_.mode == ClipboardMode::kOff || !clipboard_ || thread_.joinable()) return;
  Begin();  // here, so a copy made right after Start() counts as a change
  thread_ = std::thread([this] { Run(); });
}

void ClipboardSync::Stop() {
  {
    // Promises on the clipboard give up from now on.
    std::lock_guard lock(hub_->mu);
    hub_->sync = nullptr;
    hub_->announce = 0;
    hub_->results.clear();
  }
  hub_->cv.notify_all();
  {
    std::lock_guard lock(mu_);
    stop_ = true;
    events_.clear();
    events_bytes_ = 0;
  }
  wake_.notify_all();
  files_->Ending();  // the thread may be waiting for the system
  if (thread_.joinable()) thread_.join();
  incoming_.reset();
  outgoing_.reset();
  files_->Stop();
  // (Without a hello there was no connection: the one before left off where it did.)
  if (begun_ && hello_sent_) clipboard_->Leave(Peer(), {settled_count_, announced_id_, announced_count_, heard_, Now()});
  begun_ = false;
}

void ClipboardSync::OnMessage(uint32_t type, const uint8_t* payload, size_t n) {
  if (!IsClipboardMessage(type)) return;
  {
    std::lock_guard lock(mu_);
    if (stop_) return;
    if (events_bytes_ + n > kMaxQueuedBytes) {
      overflow_ = true;
      return;
    }
    events_.emplace_back(type, std::string(reinterpret_cast<const char*>(payload), n));
    events_bytes_ += n;
  }
  wake_.notify_all();
}

void ClipboardSync::PostLocalFetch(uint64_t announce, const std::string& mime) {
  {
    std::lock_guard lock(mu_);
    if (stop_) return;
    events_.emplace_back(kLocalFetchEvent, std::to_string(announce) + "\n" + mime);
  }
  wake_.notify_all();
}

void ClipboardSync::Begin() {
  begun_ = true;
  seen_count_ = settled_count_ = clipboard_->ChangeCount();
  if (const auto left = clipboard_->LeftBy(Peer())) {
    announced_id_ = left->announced;
    announced_count_ = left->announced_count;
    unread_ = true;
    heard_ = left->heard;
    if (Now() - left->at_us < static_cast<uint64_t>(kSessionComesBackSeconds * 1e6)) settled_count_ = left->settled;
  }
  send_pending_ = settled_count_ != seen_count_ && CanSend(options_.mode);
  // What was put there in an earlier session may have been copied over since.
  const auto p = clipboard_->CurrentPromise();
  files_->OnClipboard(p ? p->files().key : 0);
}

void ClipboardSync::PollOnce() { Step(/*check_clipboard=*/true); }

void ClipboardSync::Run() {
  std::unique_lock lock(mu_);
  while (!stop_) {
    lock.unlock();
    const uint64_t now = Now();
    const bool check = now >= next_clipboard_check_us_;
    if (check) next_clipboard_check_us_ = now + static_cast<uint64_t>(options_.poll_ms) * 1000;
    const uint64_t wake = std::min(Step(check), next_clipboard_check_us_);
    lock.lock();
    const uint64_t after = Now();
    if (wake > after) {
      wake_.wait_for(lock, std::chrono::microseconds(wake - after),
                     [this] { return stop_ || (hello_sent_ && (files_wake_ || !events_.empty())); });
    }
  }
}

uint64_t ClipboardSync::Step(bool check_clipboard) {
  uint64_t now = Now();
  // The hello goes first: it tells the peer how to talk to this side. Until it
  // has gone out the connection is not up, and nothing else is done: what is
  // asked of this side waits, and what waits for a connection is not asked.
  bool hello_now = false;
  if (!hello_sent_) {
    ClipboardHello h;
    if (CanSend(options_.mode)) {
      (clipboard_->ChangeCount() == announced_count_ ? h.current : h.gone) = announced_id_;
    }
    if (!send_(kClipboardHelloMessageType, EncodeClipboardHello(h))) return now + 1'000'000;
    hello_sent_ = hello_now = true;
    hello_sent_us_ = now;
    files_->Connected();
  }

  std::deque<std::pair<uint32_t, std::string>> events;
  bool overflow;
  {
    std::lock_guard lock(mu_);
    events.swap(events_);
    events_bytes_ = 0;
    overflow = overflow_;
    overflow_ = false;
  }

  if (overflow && incoming_) DropIncoming("error", true, "the peer sent too much at once");
  auto work = [this] {
    {
      std::lock_guard lock(mu_);
      if (!files_wake_) return;
      files_wake_ = false;
    }
    files_->DoWork();
  };
  for (auto& [type, payload] : events) {
    Handle(type, payload);
    work();  // (a cancel does not wait until a full queue has been written to disk)
  }
  work();

  if (check_clipboard) {
    const int64_t count = clipboard_->ChangeCount();
    if (count != seen_count_) {
      seen_count_ = count;
      if (CanSend(options_.mode)) {
        send_pending_ = true;
      } else {
        settled_count_ = count;
      }
      // Copied here: the peer's copy is no longer what a paste here gets.
      DropPromise();
      const auto p = clipboard_->CurrentPromise();
      files_->OnClipboard(p ? p->files().key : 0);
    }
  }

  // Once connected (the hello went out), and once the peer has said whether
  // it speaks this version (or has had time to).
  const bool peer_new = PeerSpeaks(kClipboardPromiseVersion);
  if (send_pending_ && hello_sent_ &&
      (peer_new || (!hello_now && now - hello_sent_us_ >= static_cast<uint64_t>(options_.hello_wait_ms) * 1000))) {
    std::optional<ClipboardContent> content = clipboard_->Read();
    // (Copied again is a new copy also when it looks the same: the file at that
    // path may have changed. Only an older peer, which is sent the text itself,
    // is spared a repetition.)
    if (!content || content->empty() || (!peer_new && content == last_synced_)) {
      send_pending_ = false;  // nothing (shareable) to announce
    } else if (Announce(*content)) {
      send_pending_ = false;
    }
    // Otherwise not connected after all: try again on the next round.
  }

  ServeNextRequest();
  // One look at the channel for both; what somebody waits for in an application
  // goes before files.
  const uint64_t t = Now();
  gate_.Look(t, options_.bulk_queued ? options_.bulk_queued() : -1,
             files_->unacked() + (outgoing_ ? outgoing_->sent - outgoing_->acked : 0));
  return std::min(Pump(t), files_->Pump(t, gate_));
}

void ClipboardSync::Handle(uint32_t type, const std::string& payload) {
  switch (type) {
    case kLocalFetchEvent: {
      const size_t nl = payload.find('\n');
      if (nl == std::string::npos) return;
      const uint64_t announce = std::stoull(payload.substr(0, nl));
      if (nl + 1 < payload.size()) {
        LocalFetch(announce, payload.substr(nl + 1));
      } else if (peer_announce_ && peer_announce_->id == announce) {
        files_->ListCopy(announce);
      }
      return;
    }
    case kClipboardPackedMessageType: {
      // Only what is worth packing: an announcement or a list.
      auto m = UnpackClipboardMessage(payload);
      if (m && (m->type == kClipboardAnnounceMessageType || m->type == kFileListMessageType)) Handle(m->type, m->payload);
      return;
    }
    case kClipboardHelloMessageType:
      if (auto h = DecodeClipboardHello(payload)) {
        if (!peer_hello_) Log("peer speaks clipboard version " + std::to_string(h->version));
        HandleHello(*h);
      }
      return;
    case kClipboardTextMessageType: {
      // An older peer's plain text.
      if (!CanReceive(options_.mode)) return;  // dropped by policy, quietly
      if (payload.empty()) return;
      if (payload.size() > options_.max_text_bytes) {
        Log("ignored " + std::to_string(payload.size()) + " bytes from the peer (limit " +
            std::to_string(options_.max_text_bytes) + ")");
        return;
      }
      if (!IsValidUtf8(payload)) {
        Log("ignored text from the peer that is not valid UTF-8");
        return;
      }
      DropPromise();
      WriteToClipboard(ClipboardContent::Text(payload));
      return;
    }
    case kClipboardAnnounceMessageType:
      HandleAnnounce(payload);
      return;
    case kClipboardRequestMessageType:
      HandleRequest(payload);
      return;
    case kClipboardOfferMessageType:
      HandleOffer(payload);
      return;
    case kClipboardDataMessageType:
      HandleData(payload);
      return;
    case kClipboardAckMessageType:
      HandleAck(payload);
      return;
    case kClipboardCancelMessageType:
      HandleCancel(payload);
      return;
  }
  if (IsFileMessage(type)) files_->Handle(type, payload);
}

void ClipboardSync::WriteToClipboard(const ClipboardContent& content) {
  // (No reading first to compare: the clipboard may hold this side's own
  // promise, and reading that would wait for this very thread.)
  if (std::optional<int64_t> written = clipboard_->Write(content)) {
    // Changes before ours are overwritten; changes after it show up as a
    // different count.
    seen_count_ = settled_count_ = *written;
    send_pending_ = false;
    files_->OnClipboard(0);
  } else {
    Log("could not write the peer's copy to the clipboard");
  }
  last_synced_ = content;
}

// ---- copying side ---------------------------------------------------------

bool ClipboardSync::Announce(const ClipboardContent& content) {
  if (!PeerSpeaks(kClipboardPromiseVersion)) {
    // An older peer cannot ask at paste time: it gets plain text now, or
    // nothing.
    last_synced_ = content;
    if (!options_.push_text_to_older_peers) return true;
    const std::string* text = content.Find(kMimeText);
    if (!text || text->empty() || !IsValidUtf8(*text)) return true;  // nothing it can take
    if (text->size() > options_.max_text_bytes) {
      Log("not sending " + std::to_string(text->size()) + " bytes (limit " + std::to_string(options_.max_text_bytes) + ")");
      return true;
    }
    if (!send_(kClipboardTextMessageType, *text)) {
      last_synced_.reset();
      return false;
    }
    settled_count_ = seen_count_;
    return true;
  }

  ClipboardContent offered;
  for (const auto& f : content.formats) {
    if (f.data.empty() || !KnownMime(f.mime) || offered.Find(f.mime)) continue;
    if (TextMime(f.mime) && !IsValidUtf8(f.data)) continue;
    offered.formats.push_back(f);
  }
  ClipboardAnnounce a;
  // Unique, not counted: the other side may still be fetching an earlier
  // copy's files, also after a reconnect (file_transfer.h). Said again, because
  // the connection dropped before the peer confirmed it, it is the same copy.
  a.id = seen_count_ == announced_count_ && announced_id_ != 0 ? announced_id_ : NewCopyId();
  for (const auto& f : offered.formats) a.formats.push_back(f.mime);
  // Files and folders, to a peer that can take them: all of them or none.
  const bool current = PeerSpeaks(kClipboardCurrentVersion);
  std::vector<std::string> file_paths;
  std::string list;
  if (!content.files.empty() && PeerSpeaks(kClipboardFilesVersion)) {
    const size_t limit = current ? kMaxCopiedFiles : kMaxFilesBefore6;
    if (content.files.size() <= limit) {
      a.files = FileTransfer::Describe(content.files, &file_paths);
      if (file_paths.size() < content.files.size()) {
        Log(std::to_string(content.files.size() - file_paths.size()) + " of the copied files cannot be read");
      }
    } else {
      if (current) a.file_count = content.files.size();
      Log(std::to_string(content.files.size()) + " files copied, more than the " + std::to_string(limit) +
          " that can be pasted on the other side: only their names go");
    }
  }
  if (offered.empty() && a.files.empty() && !a.file_count) {
    last_synced_ = content;
    settled_count_ = seen_count_;
    return true;
  }
  std::string message = EncodeClipboardAnnounce(a);
  uint32_t type = kClipboardAnnounceMessageType;
  if (current && message.size() >= kPackFrom) {
    std::string packed = PackClipboardMessage(type, message);
    if (packed.size() > kMaxAnnouncement) {
      // Nobody may ever paste it: their number is enough until somebody does.
      list = EncodeFileEntries(a.files);
      a.file_count = a.files.size();
      a.files.clear();
      message = EncodeClipboardAnnounce(a);
    } else {
      message = std::move(packed);
      type = kClipboardPackedMessageType;
    }
  }
  if (!send_(type, message)) return false;
  files_->SetOffered(a.id, std::move(file_paths), std::move(list));
  // Whatever was being sent for the previous copy is no use any more.
  if (outgoing_) DropOutgoing("superseded", true);
  requests_.clear();
  announced_id_ = a.id;
  announced_count_ = seen_count_;
  announced_ = std::move(offered);
  unread_ = false;
  last_synced_ = content;
  if (!current) settled_count_ = seen_count_;  // (from version 6 on the peer confirms it)
  return true;
}

bool ClipboardSync::SendBulk(uint32_t type, std::string_view payload) {
  return options_.send_bulk ? options_.send_bulk(type, payload) : send_(type, payload);
}

void ClipboardSync::HandleRequest(const std::string& payload) {
  auto r = DecodeClipboardRequest(payload);
  if (!r) return;
  requests_.push_back(*r);
  ServeNextRequest();
}

// Answers the peer's requests one at a time: each gets an offer, then its data.
void ClipboardSync::ServeNextRequest() {
  while (!outgoing_ && !requests_.empty()) {
    const ClipboardRequest r = requests_.front();
    requests_.pop_front();
    if (r.announce == announced_id_ && std::exchange(unread_, false)) {
      // Announced on an earlier connection: what it was is still on the clipboard, or gone.
      if (clipboard_->ChangeCount() == announced_count_) {
        if (auto c = clipboard_->Read()) announced_ = std::move(*c);
      }
    }
    ClipboardOffer offer;
    offer.id = ++next_id_;
    offer.request = r.id;
    const std::string* data = CanSend(options_.mode) && r.announce == announced_id_ ? announced_.Find(r.format) : nullptr;
    if (!data) {
      offer.skipped = "gone";  // copied over since (or never shared)
    } else if (data->size() > options_.max_format_bytes) {
      Log("not sending " + r.format + " of " + Mib(data->size()) + " (limit " + Mib(options_.max_format_bytes) + ")");
      offer.skipped = "too_large";
    } else {
      offer.format = r.format;
      offer.size = data->size();
    }
    // The answer and its data go the same way, so they arrive in order.
    const bool bulk = offer.size > kShort;
    const std::string answer = EncodeClipboardOffer(offer);
    bool ok = bulk ? SendBulk(kClipboardOfferMessageType, answer) : send_(kClipboardOfferMessageType, answer);
    if (ok && offer.size > 0 && !bulk) ok = send_(kClipboardDataMessageType, EncodeClipboardData({offer.id, 0}, *data));
    if (!ok) {
      requests_.clear();  // not connected: the peer's promise gives up by itself
      return;
    }
    if (offer.size == 0) continue;
    // The next answer waits for this one's last acknowledgement: the other side takes one at a time.
    outgoing_ = std::make_unique<Outgoing>();
    outgoing_->id = offer.id;
    outgoing_->data = *data;
    outgoing_->sent = bulk ? 0 : data->size();
  }
}

uint64_t ClipboardSync::Pump(uint64_t now) {
  const uint64_t idle = now + 1'000'000;
  if (!outgoing_ || outgoing_->sent == outgoing_->data.size()) return idle;  // acknowledgements wake the thread
  Outgoing& o = *outgoing_;
  while (o.sent < o.data.size() && gate_.Open() && o.sent - o.acked < kMaxUnacked) {
    const std::string_view bytes = std::string_view(o.data).substr(o.sent, kChunk);
    if (!SendBulk(kClipboardDataMessageType, EncodeClipboardData({o.id, o.sent}, bytes))) {
      Log("sending stopped: the connection is gone");
      outgoing_.reset();
      return idle;
    }
    o.sent += bytes.size();
    gate_.Sent(bytes.size());
  }
  return o.sent < o.data.size() ? now + BulkGate::kLookUs : idle;
}

void ClipboardSync::HandleAck(const std::string& payload) {
  auto a = DecodeClipboardAck(payload);
  if (a && a->bytes == 0 && a->id == announced_id_) settled_count_ = std::max(settled_count_, announced_count_);
  if (!a || !outgoing_ || a->id != outgoing_->id) return;  // a cancelled offer's, late
  Outgoing& o = *outgoing_;
  if (a->bytes > o.sent || a->bytes < o.acked) return;
  o.acked = a->bytes;
  if (o.acked == o.data.size()) {
    outgoing_.reset();
    ServeNextRequest();
  }
}

void ClipboardSync::DropOutgoing(const std::string& reason, bool tell_peer) {
  if (!outgoing_) return;
  if (tell_peer) SendBulk(kClipboardCancelMessageType, EncodeClipboardCancel({outgoing_->id, true, reason}));
  outgoing_.reset();
}

// ---- pasting side ---------------------------------------------------------

void ClipboardSync::HandleHello(const ClipboardHello& h) {
  peer_hello_ = h;
  // (Its hello may come so late that it was taken for an older peer, which is
  // told of nothing it could not take.)
  if (settled_count_ != seen_count_ && CanSend(options_.mode)) send_pending_ = true;
  if (!PeerSpeaks(kClipboardCurrentVersion) || !CanReceive(options_.mode)) return;
  const auto p = clipboard_->CurrentPromise();
  if (!p || p->announce() != heard_) return;
  // This peer's copy is on the clipboard, from before the connection dropped.
  if (h.current == heard_) {
    // Written anew, not only taken up again: a clipboard that was asked while
    // the connection was down and got nothing does not ask a second time.
    Log("the peer's copy from before can be pasted again");
    Promise(h.current, p->formats(), p->files());
  } else if (h.current || h.gone) {
    // Something else has been copied there since. Off the clipboard with it: what
    // it has been given already it would hand out for ever.
    WriteToClipboard({});
  }
  // (Neither: the peer's program has been started anew and does not know. What
  // was pasted once can be pasted again, as from any clipboard.)
}

void ClipboardSync::HandleAnnounce(const std::string& payload) {
  auto a = DecodeClipboardAnnounce(payload);
  if (!a) return;
  if (!CanReceive(options_.mode)) return;  // nothing of the peer's is pasted here
  // (Said again after a drop, it may be on the clipboard already.)
  if ((!peer_announce_ || peer_announce_->id != a->id) && !TakeAnnouncement(*a)) return;
  heard_ = a->id;
  // Until this gets there the peer says it again on the next connection.
  if (PeerSpeaks(kClipboardCurrentVersion)) send_(kClipboardAckMessageType, EncodeClipboardAck({a->id, 0}));
}

bool ClipboardSync::TakeAnnouncement(const ClipboardAnnounce& a) {
  DropPromise();
  // The peer copied something newer than what this side was sending it. (What
  // this side announced can still be had: two copies may have crossed.)
  if (outgoing_) DropOutgoing("superseded", true);
  requests_.clear();

  std::vector<std::string> formats;
  for (const auto& f : a.formats) {
    if (KnownMime(f) && std::find(formats.begin(), formats.end(), f) == formats.end()) formats.push_back(f);
  }
  // Files: placeholders the clipboard points at (not when everything is
  // fetched at once: files only come when pasted).
  ClipboardPromise::Files files;
  if (!options_.fetch_on_announce) {
    if (!a.files.empty()) {
      if (auto paths = files_->OnPeerAnnounce(a.id, a.files, PeerSpeaks(kClipboardUniqueCopyVersion))) {
        files.count = paths->size();
        files.paths = std::move(*paths);
      }
      std::lock_guard lock(mu_);
      if (stop_) return false;  // not published because of that, perhaps
    } else if (a.file_count > 0 && a.file_count <= kMaxCopiedFiles && files_->target()) {
      files_->OnPeerCount(a.id);
      files.count = static_cast<size_t>(a.file_count);
    }
    if (files.count > 0) files.key = files_->key();
    files.target = files_->target();
    if (files.count == 0 && files.target && (!a.files.empty() || a.file_count > 0)) {
      names_only_ = a.file_count > kMaxCopiedFiles ? static_cast<size_t>(a.file_count) : 0;
    }
  }
  if (!formats.empty() || files.count > 0) Promise(a.id, formats, std::move(files));
  return true;  // (or there was nothing that could be pasted here)
}

// Puts what the peer has copied on the clipboard here.
void ClipboardSync::Promise(uint64_t id, const std::vector<std::string>& formats, ClipboardPromise::Files files) {
  peer_announce_.emplace();
  peer_announce_->id = id;
  peer_announce_->formats = formats;
  {
    std::lock_guard lock(hub_->mu);
    hub_->announce = id;
    hub_->results.clear();
    hub_->list = ClipboardPromise::Hub::List::kNotAsked;
    hub_->paths.clear();
  }
  eager_ = options_.fetch_on_announce;
  if (!eager_) {
    const uint64_t key = files.key;
    auto promise = std::make_shared<ClipboardPromise>(hub_, id, formats, std::move(files));
    if (std::optional<int64_t> written = clipboard_->WritePromise(promise)) {
      seen_count_ = settled_count_ = *written;
      send_pending_ = false;
      last_synced_.reset();
      files_->OnClipboard(key);
      return;
    }
    eager_ = true;  // this clipboard cannot keep promises
  }
  // Everything, now.
  eager_content_ = {};
  for (const auto& f : formats) LocalFetch(id, f);
}

void ClipboardSync::DropPromise() {
  if (!peer_announce_) return;
  // Nothing half-fetched is written.
  eager_ = false;
  eager_content_ = {};
  pending_requests_.clear();
  if (incoming_) DropIncoming("superseded", true, "");
  peer_announce_.reset();
  names_only_.reset();
  {
    std::lock_guard lock(hub_->mu);
    hub_->announce = 0;
    hub_->results.clear();
  }
  hub_->cv.notify_all();
}

void ClipboardSync::LocalFetch(uint64_t announce, const std::string& mime) {
  if (!peer_announce_ || peer_announce_->id != announce) return;  // the promise is void already
  if (names_only_ && !eager_) {
    files_->target()->OnNamesPasted(*names_only_);
    names_only_.reset();  // once per copy
  }
  for (const auto& [id, m] : pending_requests_) {
    if (m == mime) return;  // asked already
  }
  if (incoming_ && incoming_->mime == mime) return;
  ClipboardRequest r{announce, ++next_id_, mime};
  if (!send_(kClipboardRequestMessageType, EncodeClipboardRequest(r))) {
    FinishFetch(mime, false, {}, "not connected");
    return;
  }
  pending_requests_.emplace_back(r.id, mime);
}

void ClipboardSync::FinishFetch(const std::string& mime, bool ok, std::string data, const std::string& why) {
  if (!ok && !why.empty()) Log("cannot paste the peer's " + mime + ": " + why);
  if (eager_) {
    if (ok) eager_content_.formats.push_back({mime, data});
    if (pending_requests_.empty() && !incoming_) {
      eager_ = false;
      // In the order announced, as a promise would offer them.
      ClipboardContent c;
      for (const auto& m : peer_announce_ ? peer_announce_->formats : std::vector<std::string>{}) {
        if (const std::string* d = eager_content_.Find(m)) c.formats.push_back({m, *d});
      }
      eager_content_ = {};
      if (!c.empty()) WriteToClipboard(c);
    }
  }
  {
    std::lock_guard lock(hub_->mu);
    if (peer_announce_ && hub_->announce == peer_announce_->id) {
      auto& r = hub_->results[mime];
      r.done = true;
      r.ok = ok;
      r.data = std::move(data);
    }
  }
  hub_->cv.notify_all();
}

void ClipboardSync::HandleOffer(const std::string& payload) {
  std::optional<ClipboardOffer> offer = DecodeClipboardOffer(payload);
  if (!offer) {
    Log("ignored a malformed offer from the peer");
    return;
  }
  auto refuse = [&](const std::string& reason) {
    send_(kClipboardCancelMessageType, EncodeClipboardCancel({offer->id, false, reason}));
  };
  // Only answers to this side's requests: nothing is taken unasked.
  auto it = std::find_if(pending_requests_.begin(), pending_requests_.end(),
                         [&](const auto& p) { return offer->request != 0 && p.first == offer->request; });
  if (it == pending_requests_.end()) {
    refuse("refused");
    return;
  }
  const std::string mime = it->second;
  pending_requests_.erase(it);
  if (incoming_) DropIncoming("superseded", true, "");
  if (!offer->skipped.empty()) {
    FinishFetch(mime, false, {}, offer->skipped);
    return;
  }
  if (offer->format != mime) {
    refuse("error");
    FinishFetch(mime, false, {}, "the peer sent something else");
    return;
  }
  if (offer->size > options_.max_format_bytes) {
    refuse("too_large");
    FinishFetch(mime, false, {}, Mib(offer->size) + " is over the limit of " + Mib(options_.max_format_bytes));
    return;
  }
  incoming_ = std::make_unique<Incoming>();
  incoming_->id = offer->id;
  incoming_->mime = mime;
  incoming_->size = offer->size;
  incoming_->data.reserve(static_cast<size_t>(offer->size));
  if (offer->size == 0) CompleteIncoming();
}

void ClipboardSync::HandleData(const std::string& payload) {
  std::string_view bytes;
  auto h = DecodeClipboardData(payload, &bytes);
  if (!h || !incoming_ || h->id != incoming_->id) return;  // a cancelled offer's, late
  Incoming& in = *incoming_;
  if (h->offset != in.data.size() || bytes.empty() || bytes.size() > in.size - in.data.size()) {
    DropIncoming("error", true, "the peer sent data out of order");
    return;
  }
  in.data.append(bytes);
  {
    // A paste waiting for this is still getting somewhere.
    std::lock_guard lock(hub_->mu);
    if (auto r = hub_->results.find(in.mime); r != hub_->results.end()) r->second.progress_us = SteadyUs();
  }
  send_(kClipboardAckMessageType, EncodeClipboardAck({in.id, in.data.size()}));
  if (in.data.size() == in.size) CompleteIncoming();
}

void ClipboardSync::CompleteIncoming() {
  std::unique_ptr<Incoming> in = std::move(incoming_);
  if (TextMime(in->mime) && !IsValidUtf8(in->data)) {
    FinishFetch(in->mime, false, {}, "not valid UTF-8");
    return;
  }
  FinishFetch(in->mime, true, std::move(in->data), "");
}

void ClipboardSync::DropIncoming(const std::string& reason, bool tell_peer, const std::string& why) {
  if (!incoming_) return;
  if (tell_peer) send_(kClipboardCancelMessageType, EncodeClipboardCancel({incoming_->id, false, reason}));
  const std::string mime = incoming_->mime;
  incoming_.reset();
  FinishFetch(mime, false, {}, why);
}

void ClipboardSync::HandleCancel(const std::string& payload) {
  auto c = DecodeClipboardCancel(payload);
  if (!c) return;
  if (c->from_sender) {
    // The peer gave up its own offer: ours to receive.
    if (incoming_ && incoming_->id == c->id) DropIncoming(c->reason, false, c->reason == "superseded" ? "" : c->reason);
  } else if (outgoing_ && outgoing_->id == c->id) {
    if (c->reason != "superseded") Log("the peer refused the paste (" + c->reason + ")");
    DropOutgoing(c->reason, false);
  }
}

}  // namespace rdm
