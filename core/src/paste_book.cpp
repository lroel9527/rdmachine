#include "rdmachine/paste_book.h"

#include <algorithm>
#include <limits>

namespace rdm {
namespace {

std::string FileId(const std::string& copy, uint32_t item, const std::string& path) {
  std::string id = copy + "/" + std::to_string(item);
  return path.empty() ? id : id + "/" + path;
}

bool AtRest(PasteState s) { return s == PasteState::kOffered || s == PasteState::kHere; }

// What may follow what (docs/file-paste.md has the table with the reasons).
bool Follows(PasteState from, PasteState to) {
  using S = PasteState;
  switch (from) {
    case S::kOffered: return to == S::kWanted;
    case S::kWanted: return to == S::kFetching || to == S::kOffered;
    case S::kFetching: return true;
    case S::kStopping: return to != S::kWanted;
    case S::kHere: return to == S::kOffered;
  }
  return false;
}

}  // namespace

const char* PasteStateName(PasteState s) {
  switch (s) {
    case PasteState::kOffered: return "offered";
    case PasteState::kWanted: return "wanted";
    case PasteState::kFetching: return "fetching";
    case PasteState::kStopping: return "stopping";
    case PasteState::kHere: return "here";
  }
  return "?";
}

bool ParsePasteId(const std::string& id, std::string* copy, uint32_t* item, std::string* path) {
  const size_t a = id.find('/');
  if (a == std::string::npos) return false;
  const size_t b = id.find('/', a + 1);
  const std::string n = id.substr(a + 1, b == std::string::npos ? std::string::npos : b - a - 1);
  if (n.empty() || n.size() > 9 || n.find_first_not_of("0123456789") != std::string::npos) return false;
  *copy = id.substr(0, a);
  *item = static_cast<uint32_t>(std::stoul(n));
  *path = b == std::string::npos ? std::string() : id.substr(b + 1);
  return true;
}

// ---- one place changes a state ------------------------------------------------

void PasteBook::Set(Copy& c, uint32_t item, PasteState to) {
  Item& it = c.items[item];
  if (it.state == to) return;
  if (log_) {
    log_(FileId(c.id, item, "") + ": " + PasteStateName(it.state) + " -> " + PasteStateName(to) +
         (Follows(it.state, to) ? "" : " (unexpected)"));
  }
  it.state = to;
  if (to != PasteState::kFetching && to != PasteState::kStopping) it.by = nullptr;
  if (AtRest(it.state) && AtRest(it.tree)) c.busy.erase(item); else c.busy.insert(item);
}

void PasteBook::SetTree(Copy& c, uint32_t item, PasteState to) {
  Item& it = c.items[item];
  it.tree = to;
  if (to != PasteState::kFetching) it.tree_by = nullptr;
  if (AtRest(it.state) && AtRest(it.tree)) c.busy.erase(item); else c.busy.insert(item);
}

// ---- sessions -------------------------------------------------------------------

bool PasteBook::HasSession(const std::string& peer) const {
  return std::any_of(sessions_.begin(), sessions_.end(), [&](const auto& s) { return s.second == peer; });
}

double PasteBook::ReachableUntil(const std::string& peer) const {
  if (HasSession(peer)) return std::numeric_limits<double>::infinity();
  auto it = gone_.find(peer);
  return it == gone_.end() ? -std::numeric_limits<double>::infinity() : it->second + kWaitForSession;
}

void PasteBook::Wake(const std::string& peer) {
  for (const auto& [s, p] : sessions_) {
    if (p == peer) s->Wake();
  }
}

void PasteBook::Connected(FileRequester* s, const std::string& peer, double now) {
  (void)now;
  sessions_[s] = peer;
  gone_.erase(peer);
  Wake(peer);  // what was asked for while no connection was up, and what a drop cut short
}

void PasteBook::Gone(FileRequester* s, double now) {
  auto it = sessions_.find(s);
  if (it == sessions_.end()) return;
  const std::string peer = it->second;
  sessions_.erase(it);
  if (!HasSession(peer)) gone_[peer] = now;
  for (auto& [id, c] : copies_) {
    const std::set<uint32_t> busy = c.busy;
    for (uint32_t i : busy) {
      Item& x = c.items[i];
      if (x.tree_by == s) SetTree(c, i, PasteState::kWanted);
      if (x.by == s) Set(c, i, x.state == PasteState::kStopping || x.waiting.empty() ? PasteState::kOffered : PasteState::kWanted);
    }
  }
  Wake(peer);  // another session with the same peer (one that took over) goes on with it
}

// ---- copies ---------------------------------------------------------------------

PasteBook::Copy* PasteBook::Find(uint64_t announce) {
  auto a = by_announce_.find(announce);
  if (a == by_announce_.end()) return nullptr;
  auto c = copies_.find(a->second);
  return c == copies_.end() ? nullptr : &c->second;
}

void PasteBook::Add(const std::string& id, uint64_t announce, const std::string& peer,
                    const std::vector<FileEntry>& items, double now) {
  Copy& c = copies_[id];
  c.id = id;
  c.announce = announce;
  c.peer = peer;
  c.used = now;
  c.items.resize(items.size());
  for (size_t i = 0; i < items.size(); ++i) c.items[i].entry = items[i];
  by_announce_[announce] = id;
}

const std::string* PasteBook::IdOf(uint64_t announce) const {
  const Copy* c = Find(announce);
  return c ? &c->id : nullptr;
}

void PasteBook::OnClipboard(uint64_t announce, double now) {
  if (announce == on_clipboard_) return;
  if (Copy* old = Find(on_clipboard_)) old->used = now;
  on_clipboard_ = announce;
}

std::map<uint64_t, double> PasteBook::Offered() const {
  std::map<uint64_t, double> until;
  for (const auto& [id, c] : copies_) until[c.announce] = ReachableUntil(c.peer);
  return until;
}

// ---- the system's side ----------------------------------------------------------

bool PasteBook::SomebodyWaits(const Copy& c) const {
  return std::any_of(c.busy.begin(), c.busy.end(), [&](uint32_t i) { return !c.items[i].waiting.empty(); });
}

void PasteBook::Ask(const std::string& id, double now) {
  std::string copy, path;
  uint32_t item = 0;
  auto it = ParsePasteId(id, &copy, &item, &path) ? copies_.find(copy) : copies_.end();
  if (it == copies_.end() || item >= it->second.items.size()) {
    out_->FileFailed(id, "no longer on offer");
    return;
  }
  Copy& c = it->second;
  Item& x = c.items[item];
  c.used = now;
  auto f = x.files.find(path);
  if (f != x.files.end() && f->second.whole) {
    if (out_->FileHere(id, f->second.local)) {
      if (Reachable(c.peer, now)) AskAhead(c, item);
      return;
    }
    // The staged file is gone (the system empties caches when the disk is full): the item is not here after all.
    x.files.clear();
    x.bytes = 0;
    if (x.state == PasteState::kHere) Set(c, item, PasteState::kOffered);
    f = x.files.end();
  }
  if (!Reachable(c.peer, now)) {
    out_->FileFailed(id, "not connected");
    return;
  }
  switch (x.state) {
    case PasteState::kHere:
      out_->FileFailed(id, "not in what the peer sent");
      return;
    case PasteState::kOffered: Set(c, item, PasteState::kWanted); break;
    case PasteState::kStopping: Set(c, item, PasteState::kFetching); break;  // the peer has not heard yet: it just goes on
    case PasteState::kWanted:
    case PasteState::kFetching: break;
  }
  if (f != x.files.end()) out_->FileGrowing(id, f->second.local, f->second.bytes);
  x.waiting.insert(path);
  AskAhead(c, item);
  Wake(c.peer);
}

// Finder asks for one file, waits until it has it, then asks for the next: over a far path that is a round
// trip each. The next small ones are asked for along with this one.
void PasteBook::AskAhead(Copy& c, uint32_t after) {
  uint64_t bytes = 0;
  bool asked = false;
  const size_t end = std::min<size_t>(c.items.size(), static_cast<size_t>(after) + 1 + kAheadItems);
  for (uint32_t i = after + 1; i < end; ++i) {
    Item& x = c.items[i];
    if (x.entry.kind != FileKind::kFile || x.state == PasteState::kHere) continue;
    bytes += x.entry.size;
    if (bytes > kAheadBytes) break;
    if (x.state == PasteState::kOffered) {
      Set(c, i, PasteState::kWanted);
      asked = true;
    } else if (x.state == PasteState::kStopping) {
      Set(c, i, PasteState::kFetching);
    }
  }
  if (asked) Wake(c.peer);
}

void PasteBook::Cancel(const std::string& id, double now) {
  std::string copy, path;
  uint32_t item = 0;
  auto it = ParsePasteId(id, &copy, &item, &path) ? copies_.find(copy) : copies_.end();
  if (it == copies_.end() || item >= it->second.items.size()) return;
  Copy& c = it->second;
  if (!c.items[item].waiting.erase(path)) return;
  c.used = now;
  if (!SomebodyWaits(c)) {
    StopAll(c);  // the paste is over, with what was asked for ahead of it
  } else if (c.items[item].waiting.empty() && Stop(c, item)) {
    Wake(c.peer);  // another paste of the copy goes on, and no longer behind this one
  }
}

bool PasteBook::Stop(Copy& c, uint32_t item) {
  if (c.items[item].state == PasteState::kWanted) Set(c, item, PasteState::kOffered);
  if (c.items[item].state != PasteState::kFetching) return false;
  Set(c, item, PasteState::kStopping);
  return true;
}

void PasteBook::StopAll(Copy& c) {
  bool tell = false;
  const std::set<uint32_t> busy = c.busy;
  for (uint32_t i : busy) tell = Stop(c, i) || tell;
  if (tell) Wake(c.peer);
}

void PasteBook::AskTree(const std::string& top, double now) {
  std::string copy, path;
  uint32_t item = 0;
  auto it = ParsePasteId(top, &copy, &item, &path) ? copies_.find(copy) : copies_.end();
  if (it == copies_.end() || item >= it->second.items.size()) {
    out_->TreeFailed(top, "gone");
    return;
  }
  Copy& c = it->second;
  c.used = now;
  if (!Reachable(c.peer, now)) {
    out_->TreeFailed(top, "not connected");
    return;
  }
  if (c.items[item].tree == PasteState::kFetching) return;
  SetTree(c, item, PasteState::kWanted);  // (also when it was known: the extension has forgotten it)
  Wake(c.peer);
}

void PasteBook::NobodyWaits() {
  for (auto& [id, c] : copies_) {
    const std::set<uint32_t> busy = c.busy;
    for (uint32_t i : busy) {
      c.items[i].waiting.clear();
      if (c.items[i].tree == PasteState::kWanted) SetTree(c, i, PasteState::kOffered);
      if (c.items[i].state == PasteState::kWanted) Set(c, i, PasteState::kOffered);
    }
  }
}

void PasteBook::FailWaiting(Copy& c, uint32_t item, const std::string& why) {
  std::set<std::string> waiting;
  waiting.swap(c.items[item].waiting);
  for (const std::string& path : waiting) out_->FileFailed(FileId(c.id, item, path), why);
}

// ---- the sessions' side -----------------------------------------------------------

std::vector<PasteWork> PasteBook::TakeWork(FileRequester* s) {
  std::vector<PasteWork> stop, wanted, ahead;
  auto me = sessions_.find(s);
  if (me == sessions_.end()) return stop;
  for (auto& [id, c] : copies_) {
    if (c.peer != me->second) continue;
    const std::set<uint32_t> busy = c.busy;
    for (uint32_t i : busy) {
      Item& x = c.items[i];
      if (x.tree == PasteState::kWanted) {
        SetTree(c, i, PasteState::kFetching);
        x.tree_by = s;
        wanted.push_back({PasteWork::Kind::kTree, c.announce, i, x.entry.path});
      }
      if (x.state == PasteState::kStopping && x.by == s) {
        Set(c, i, PasteState::kOffered);
        stop.push_back({PasteWork::Kind::kStop, c.announce, i, x.entry.path});
      } else if (x.state == PasteState::kWanted) {
        Set(c, i, PasteState::kFetching);
        x.by = s;
        (x.waiting.empty() ? ahead : wanted).push_back({PasteWork::Kind::kFetch, c.announce, i, x.entry.path});
      }
    }
  }
  // First what frees the path, then what somebody waits for, then what is asked for ahead.
  stop.insert(stop.end(), wanted.begin(), wanted.end());
  stop.insert(stop.end(), ahead.begin(), ahead.end());
  return stop;
}

PasteBook::Item* PasteBook::At(uint64_t announce, uint32_t item, Copy** copy) {
  *copy = Find(announce);
  return *copy && item < (*copy)->items.size() ? &(*copy)->items[item] : nullptr;
}

const std::string* PasteBook::TreeHere(uint64_t announce, uint32_t item, uint64_t bytes) {
  Copy* c = nullptr;
  Item* x = At(announce, item, &c);
  if (!x) return nullptr;
  x->total = bytes;
  SetTree(*c, item, PasteState::kHere);
  return &c->id;
}

void PasteBook::TreeError(uint64_t announce, uint32_t item, const std::string& why) {
  Copy* c = nullptr;
  if (!At(announce, item, &c)) return;
  SetTree(*c, item, PasteState::kOffered);
  out_->TreeFailed(FileId(c->id, item, ""), why);
}

void PasteBook::Note(Item& it, const std::string& path, File f) {
  File& at = it.files[path];
  it.bytes += f.bytes - at.bytes;
  if (f.local.empty()) f.local = at.local;
  at = std::move(f);
}

void PasteBook::FileStarted(uint64_t announce, uint32_t item, const std::string& path, const std::string& local,
                            uint64_t bytes) {
  Copy* c = nullptr;
  Item* x = At(announce, item, &c);
  if (!x) return;
  Note(*x, path, {local, bytes, false});
  if (x->waiting.count(path)) out_->FileGrowing(FileId(c->id, item, path), local, bytes);
}

void PasteBook::FileProgress(uint64_t announce, uint32_t item, const std::string& path, uint64_t bytes) {
  Copy* c = nullptr;
  Item* x = At(announce, item, &c);
  if (!x) return;
  Note(*x, path, {{}, bytes, false});
  if (x->waiting.count(path)) out_->FileProgress(FileId(c->id, item, path), bytes);
}

void PasteBook::FileReady(uint64_t announce, uint32_t item, const std::string& path, const std::string& local,
                          uint64_t bytes) {
  Copy* c = nullptr;
  Item* x = At(announce, item, &c);
  if (!x) return;
  Note(*x, path, {local, bytes, true});
  if (!x->waiting.erase(path)) return;
  const std::string id = FileId(c->id, item, path);
  if (!out_->FileHere(id, local)) out_->FileFailed(id, "the fetched file cannot be read");
}

void PasteBook::ItemDone(uint64_t announce, uint32_t item, const std::string& error, double now) {
  Copy* c = nullptr;
  Item* x = At(announce, item, &c);
  if (!x) return;
  c->used = now;
  if (error.empty()) {
    Set(*c, item, PasteState::kHere);
    FailWaiting(*c, item, "not in what the peer sent");
    return;
  }
  // Nothing of it is kept (the session removed what was staged): the next request starts afresh.
  x->files.clear();
  x->bytes = 0;
  Set(*c, item, PasteState::kOffered);
  FailWaiting(*c, item, error);
}

// ---- time ---------------------------------------------------------------------------

double PasteBook::DueOf(const Copy& c) const {
  double due = std::numeric_limits<double>::infinity();
  if (c.busy.empty()) {
    if (c.announce != on_clipboard_) due = c.used + kLinger;
    return due;
  }
  if (!SomebodyWaits(c)) due = c.used + kUnasked;
  if (!HasSession(c.peer)) {
    due = std::min(due, std::max(c.used, ReachableUntil(c.peer)));
  }
  return due;
}

double PasteBook::NextCheck() const {
  double due = std::numeric_limits<double>::infinity();
  for (const auto& [id, c] : copies_) due = std::min(due, DueOf(c));
  return due;
}

void PasteBook::Check(double now) {
  for (auto it = copies_.begin(); it != copies_.end();) {
    Copy& c = it->second;
    if (DueOf(c) > now) {
      ++it;
      continue;
    }
    if (c.busy.empty()) {
      const std::string id = c.id;
      const uint64_t announce = c.announce;
      by_announce_.erase(announce);
      it = copies_.erase(it);
      out_->CopyGone(id, announce);
      continue;
    }
    if (!Reachable(c.peer, now)) {
      // Nobody came back for it. What is here stays: a later paste goes on from there.
      const std::set<uint32_t> busy = c.busy;
      for (uint32_t i : busy) {
        if (!AtRest(c.items[i].tree)) {
          SetTree(c, i, PasteState::kOffered);
          out_->TreeFailed(FileId(c.id, i, ""), "not connected");
        }
        if (!AtRest(c.items[i].state)) Set(c, i, PasteState::kOffered);
        FailWaiting(c, i, "not connected");
      }
    } else {
      StopAll(c);
    }
    c.used = now;
    ++it;
  }
}

// ---- looking --------------------------------------------------------------------------

PasteBook::Receiving PasteBook::InProgress() const {
  Receiving r;
  bool waited = false;
  for (const auto& [id, c] : copies_) {
    for (uint32_t i : c.busy) {
      const Item& x = c.items[i];
      if (x.state != PasteState::kWanted && x.state != PasteState::kFetching) continue;
      if (r.items++ == 0 || (!waited && !x.waiting.empty())) r.name = x.entry.path;
      waited = waited || !x.waiting.empty();
      r.bytes += x.bytes;
      const uint64_t total = x.entry.kind == FileKind::kFile ? x.entry.size : x.total;
      r.total += total;
      if (x.entry.kind == FileKind::kDir && x.tree != PasteState::kHere) r.total_known = false;
    }
  }
  return r;
}

PasteState PasteBook::StateOf(uint64_t announce, uint32_t item) const {
  const Copy* c = Find(announce);
  return c && item < c->items.size() ? c->items[item].state : PasteState::kOffered;
}

}  // namespace rdm
