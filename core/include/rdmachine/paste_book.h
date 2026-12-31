#pragma once
// The peer's copied files that can be pasted here, and where each of them stands (docs/file-paste.md).
//
// One book for the process: a copy outlives the session that brought it. Every item (a top-level file or
// folder of a copy) is in exactly one PasteState, changed in one place (Set). A state that is not at rest
// has something planned for it: a session that will take the work (TakeWork) or a time at which it is given
// up (NextCheck). "Cancelled" and "asked for while no connection is up" are states like the others.
//
// Plain state: no thread, no clock, no lock of its own and nothing that waits. The owner (macOS:
// file_target_mac.mm) calls it under one lock; it answers through Outlet (the system's side) and
// FileRequester::Wake (the sessions), neither of which may wait.
#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "rdmachine/file_transfer.h"

namespace rdm {

enum class PasteState : uint8_t {
  kOffered,   // at rest: shown without content, nobody waits for it, nothing is asked of the peer
  kWanted,    // to be asked of the peer, by the next session with it that takes work
  kFetching,  // a session has asked for it; what comes goes into the staging folder
  kStopping,  // nobody wants it any more; its session has still to tell the peer
  kHere,      // at rest: all of it is in the staging folder
};
const char* PasteStateName(PasteState s);

class PasteBook {
 public:
  // The system's side (macOS: the File Provider extension). `id` names a file: "<copy>/<item>/<path in it>".
  struct Outlet {
    virtual ~Outlet() = default;
    virtual bool FileHere(const std::string& id, const std::string& path) = 0;  // false: it cannot be read
    virtual void FileGrowing(const std::string& id, const std::string& path, uint64_t bytes) = 0;
    virtual void FileProgress(const std::string& id, uint64_t bytes) = 0;
    virtual void FileFailed(const std::string& id, const std::string& why) = 0;
    virtual void TreeFailed(const std::string& top, const std::string& why) = 0;
    virtual void CopyGone(const std::string& copy, uint64_t announce) = 0;  // no longer shown; what is staged of it goes
  };

  static constexpr double kWaitForSession = kSessionComesBackSeconds;
  // A copy that is no longer on the clipboard stays this long after it was last used: Finder may want more of it.
  static constexpr double kLinger = 60;
  // Data comes and nobody has asked for any of the copy's files for this long: it is stopped (what is here
  // stays, and the next request goes on from there).
  static constexpr double kUnasked = 20;
  // Asking ahead: when one item is wanted, the next few small ones are asked for with it.
  static constexpr uint64_t kAheadBytes = 1 << 20;
  static constexpr uint32_t kAheadItems = 256;

  explicit PasteBook(Outlet* out) : out_(out) {}

  // Sessions: `s` is connected to `peer` / is gone (its fetches wait for the next session).
  void Connected(FileRequester* s, const std::string& peer, double now);
  void Gone(FileRequester* s, double now);

  // Copies. `id`: what the system's side calls it.
  void Add(const std::string& id, uint64_t announce, const std::string& peer, const std::vector<FileEntry>& items,
           double now);
  const std::string* IdOf(uint64_t announce) const;
  // Which copy the clipboard holds now (0: none of these); at most one does.
  void OnClipboard(uint64_t announce, double now);
  // Until when a paste of each copy can get anywhere: as long as its peer is there (infinity) or may be back
  // soon. A copy that is no longer shown here is not among them.
  std::map<uint64_t, double> Offered() const;

  // The system's side: a file is needed / not needed any more; a folder's tree is needed; the extension's
  // process has gone, and with it everyone who waited.
  void Ask(const std::string& file, double now);
  void Cancel(const std::string& file, double now);
  void AskTree(const std::string& top, double now);
  void NobodyWaits();

  // The sessions' side: what `s` is to do now (each piece of work is given once), and what came of it.
  std::vector<PasteWork> TakeWork(FileRequester* s);
  const std::string* TreeHere(uint64_t announce, uint32_t item, uint64_t bytes);  // the top item's id, if known
  void TreeError(uint64_t announce, uint32_t item, const std::string& why);
  void FileStarted(uint64_t announce, uint32_t item, const std::string& path, const std::string& local, uint64_t bytes);
  void FileProgress(uint64_t announce, uint32_t item, const std::string& path, uint64_t bytes);
  void FileReady(uint64_t announce, uint32_t item, const std::string& path, const std::string& local, uint64_t bytes);
  void ItemDone(uint64_t announce, uint32_t item, const std::string& error, double now);

  // When Check has something to do (infinity: nothing planned), and doing it.
  double NextCheck() const;
  void Check(double now);

  // What is on its way, for the menu bar.
  struct Receiving {
    int items = 0;
    std::string name;    // of the first one somebody waits for
    uint64_t bytes = 0, total = 0;
    bool total_known = true;
  };
  Receiving InProgress() const;

  PasteState StateOf(uint64_t announce, uint32_t item) const;  // tests, log lines
  void set_log(std::function<void(const std::string&)> log) { log_ = std::move(log); }

 private:
  struct File {
    std::string local;
    uint64_t bytes = 0;
    bool whole = false;
  };
  struct Item {
    FileEntry entry;
    PasteState state = PasteState::kOffered;  // its content
    PasteState tree = PasteState::kOffered;   // a folder's tree (never kStopping)
    FileRequester* by = nullptr;              // kFetching, kStopping: whose fetch it is
    FileRequester* tree_by = nullptr;         // tree == kFetching
    std::set<std::string> waiting;            // files of it that the system waits for
    std::map<std::string, File> files;        // what is staged of it
    uint64_t bytes = 0;                       // in all of `files`
    uint64_t total = 0;                       // a folder's size, once its tree is known
  };
  struct Copy {
    std::string id;
    uint64_t announce = 0;
    std::string peer;
    std::vector<Item> items;
    std::set<uint32_t> busy;  // items whose content or tree is not at rest (Set keeps it)
    double used = 0;          // when it was last asked for, or left the clipboard
  };

  void Set(Copy& c, uint32_t item, PasteState to);
  void SetTree(Copy& c, uint32_t item, PasteState to);
  void AskAhead(Copy& c, uint32_t after);
  bool Stop(Copy& c, uint32_t item);  // true: its session has to tell the peer
  void StopAll(Copy& c);
  void FailWaiting(Copy& c, uint32_t item, const std::string& why);
  void Wake(const std::string& peer);
  bool HasSession(const std::string& peer) const;
  double ReachableUntil(const std::string& peer) const;
  bool Reachable(const std::string& peer, double now) const { return now < ReachableUntil(peer); }
  bool SomebodyWaits(const Copy& c) const;
  Copy* Find(uint64_t announce);
  const Copy* Find(uint64_t announce) const { return const_cast<PasteBook*>(this)->Find(announce); }
  // The item a session reports on; null when the copy is gone meanwhile.
  Item* At(uint64_t announce, uint32_t item, Copy** copy);
  void Note(Item& it, const std::string& path, File f);
  double DueOf(const Copy& c) const;

  Outlet* const out_;
  std::function<void(const std::string&)> log_;
  std::map<std::string, Copy> copies_;            // by id
  std::map<uint64_t, std::string> by_announce_;
  uint64_t on_clipboard_ = 0;
  std::map<FileRequester*, std::string> sessions_;  // connected ones, and their peers
  std::map<std::string, double> gone_;              // peers without a session: since when
};

// "c3/0/sub/a.txt" -> "c3", 0, "sub/a.txt"; false if malformed.
bool ParsePasteId(const std::string& id, std::string* copy, uint32_t* item, std::string* path);

}  // namespace rdm
