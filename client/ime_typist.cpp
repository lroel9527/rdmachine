#include "ime_typist.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <utility>

namespace rdmclient {

using rdm::ImeInput;
using rdm::ImeKeyEvent;
using rdm::ImeRect;
using rdm::ImeState;

namespace {
// Keys kept for the server to give back. It says how far it has judged them,
// so this is only for one that stands still: a connection silent for 12 s is
// given up, and a held key repeats some 30 times a second.
constexpr size_t kKeysKept = 1024;
// How long an input method may take to put in what it was told to drop. (It
// is another process, asked over a port: some milliseconds. Nobody chooses an
// emoji this soon after a click.)
constexpr int64_t kAnswerMs = 500;

ImeInput Message(ImeInput::Kind kind, uint64_t seq) {
  ImeInput m;
  m.kind = kind;
  m.seq = seq;
  return m;
}

// Without what an input method puts between the syllables: it shows "ni hao"
// and puts in "nihao".
std::string Letters(const std::string& text) {
  std::string out;
  for (char c : text) {
    if (c != ' ' && c != '\'') out += c;
  }
  return out;
}
}  // namespace

// ---- the session -----------------------------------------------------------

void ImeTypist::Attach(const Facts& f) {
  if (link_ == Link::kNone) link_ = Link::kWaiting;
  facts_.local = f.local;
  facts_.observing = f.observing;
  // Not whether the input source composes: that is learnt at the next Update.
}

void ImeTypist::Reset() {
  EndComposition(End::kSilently);
  if (link_ != Link::kNone) link_ = Link::kWaiting;
  ++session_;
  state_.reset();
  last_key_ = back_ = typed_ = judged_ = 0;  // the server numbers them from 1 again too
  sent_.clear();
  waiting_.clear();
  taken_.clear();
  ahead_.reset();
  pixels_per_unit_ = 0;
  last_shown_.reset();
  click_.reset();
  field_ = 0;
  last_app_.clear();
  source_said_.clear();
  icons_sent_.clear();
  OfferChanged();  // no session's field any more: not a text field for macOS
}

void ImeTypist::Close(int window) {
  windows_.erase(window);
  if (where_ == window) where_.reset();
}

void ImeTypist::OnSilence() {
  if (link_ == Link::kWaiting) link_ = Link::kSilent;
}

bool ImeTypist::FollowsLanguage() const {
  // Typing with this Mac's input method: the server stays on RDMachine Input,
  // and its input source changes only when the mode does (6.5.0; switching it
  // at every connection is what lost the text field over there). Only a
  // server that cannot take this Mac's input method follows the keyboard
  // language instead, as does one that says nothing about it.
  switch (link_) {
    case Link::kNone:
    case Link::kWaiting: return !facts_.local;
    case Link::kSilent: return true;
    case Link::kOff: return !facts_.local || !state_->available;
    case Link::kOn: return false;
  }
  return false;
}

// Whether keys should go to this Mac's input method now, and telling the
// server when that changes.
void ImeTypist::Update(const Facts& f) {
  if (f.observing && !facts_.observing) LetAllGo();
  const bool leaves = facts_.composes && !f.composes;
  facts_ = f;
  if (leaves) EndComposition(End::kPutIn);  // switched away in the middle of it
  // The server stays on RDMachine Input whatever this Mac is on: with ABC
  // here the keys go as keys and pass through it as ABC there. Only the
  // setting and what the server can do decide it: a password field or
  // observing does not, as each change of the mode switches the server's
  // input source (6.5.0).
  const bool want = facts_.local && state_ && state_->available;
  if (!want || !TakesText()) EndComposition(End::kCancel);
  // Said once per session even when it is off: a server an earlier session
  // left on RDMachine Input puts the input source from before back.
  if (const Link to = want ? Link::kOn : Link::kOff; state_ && link_ != to) {
    link_ = to;
    taken_.clear();
    source_said_.clear();  // the server let go of it with the mode: said again once it is on
    ImeInput m = Message(ImeInput::Kind::kMode, ++seq_);
    m.mode_on = want;
    Send(m);
    local_.ModeChanged(want);
  }
  OfferChanged();
  if (!Judges()) LetWaitingGo();  // nothing comes back any more
  SaySource();  // after the mode: the server shows it only in the mode
}

void ImeTypist::OnState(const ImeState& s, const Facts& f) {
  std::optional<ImeRect> before = state_ ? state_->caret : std::nullopt;
  if (ahead_) {
    // The server's answer to the commits: a caret that already reflects them
    // (seq is what the server's input method had put in when it found that
    // caret, 6.4.0). Their real width teaches the guess.
    const bool answered = s.caret && s.seq >= ahead_->seq;
    if (answered || !s.client) {
      if (answered && s.caret->display == ahead_->rect.display && s.caret->y == ahead_->rect.y && ahead_->units > 0) {
        const double per_unit = (s.caret->x - ahead_->from_x) / ahead_->units;
        const double guess = s.caret->height * 0.8 / 100.0;
        if (per_unit > 0 && per_unit > guess / 3 && per_unit < guess * 3) pixels_per_unit_ = per_unit;
      }
      before = ahead_->rect;  // what the input method was given
      ahead_.reset();
    }
  }
  // Another text field over there: where the last one's caret was means
  // nothing for it. The same field let go and taken again (macOS does that
  // within a millisecond) keeps it; a server before 6.4.0 does not number
  // fields, then only another app named counts.
  if (s.field != 0) {
    if (s.field != field_) last_shown_.reset();
    field_ = s.field;
  } else if (!s.app.empty()) {
    if (s.app != last_app_) last_shown_.reset();
    last_app_ = s.app;
  }
  state_ = s;
  // What it says about this Mac's keys (6.6.0): it judged some otherwise than
  // they were sent, or how far it has judged them.
  const bool typed = s.typed > typed_, back = s.back > back_;
  judged_ = std::max(judged_, s.judged);
  typed_ = std::max(typed_, s.typed);
  back_ = std::max(back_, s.back);
  if (typed || back) ahead_.reset();
  // It ended over there (a click, another app), went nowhere there (its keys
  // were typed as keys), or is made again below.
  if (s.ended || typed || back) EndComposition(End::kSilently);
  Update(f);
  if (back) HandleAgain(s.back);
  while (!sent_.empty() && sent_.front().id <= judged_) sent_.pop_front();
  if (!MustWait()) LetWaitingGo();
  if (facts_.observing) LetAllGo();  // (typed before that, and come back since)
  OfferChanged();
  if (!s.need_icon.empty()) SendIcon(s.need_icon);
  // A new position for the composition under way: the candidate window moves.
  // A caret that reflects everything before the composition's first mark (the
  // commit just before it, say) is where it starts.
  if (open_ && where_ && s.caret != before && s.seq + 1 >= open_->first_seq) local_.Moved(*where_);
}

// ---- keys ------------------------------------------------------------------

void ImeTypist::OnKey(const Key& k) {
  if (facts_.observing) return;  // nothing is typed over there
  Take({k, {}, windows_[k.window].releases});
}

void ImeTypist::Take(Input in) {
  if (MustWait()) {
    waiting_.push_back(std::move(in));
  } else {
    Handle(in);
    OfferChanged();
  }
}

// While a key sent before this Mac heard of the text field over there may
// still come back, the keys typed meanwhile wait: composed now, they would go
// to the input method before it. It may if it was sent as a key, taking it
// that no field took text, or for a composition that went nowhere, and the
// server has not said yet that it judged it.
bool ImeTypist::MustWait() const {
  if (!Judges() || !FieldThere()) return false;
  for (auto s = sent_.rbegin(); s != sent_.rend() && s->id > judged_; ++s) {  // (a text is neither)
    if (s->as == Sent::As::kKeyNoField || (s->as == Sent::As::kComposed && s->ack < typed_)) return true;
  }
  return false;
}

// Whether the input method takes the key (or took the key-down of this
// key-up): then it is no key over there.
bool ImeTypist::InputMethodTakes(const Key& k) {
  if (k.kind == Key::Kind::kUp) {
    // One held while the field came went over as a key first: it is down there.
    return taken_.erase(k.key) != 0 && !windows_[k.window].down.count(k.code);
  }
  if (link_ != Link::kOn || k.kind == Key::Kind::kModifier) return false;
  // Keys go as keys where nothing over there takes text, or in a password
  // field (secure input), as with a keyboard on that Mac: no input method
  // composes there (6.5.3). And with ABC here a key is a key.
  if (!TakesText() || !facts_.composes) return false;
  // Shortcuts go as keys, as they do past an input method on this Mac; a
  // composition under way goes in first.
  if (k.shortcut) {
    EndComposition(End::kPutIn);
    return false;
  }
  if (where_ && where_ != k.window) EndComposition(End::kPutIn);
  where_ = k.window;
  for (Dropped& d : dropped_) ++d.keys_since;
  if (!local_.Handle(k) || in_hand_->given_back) return false;  // (arrows, Return, Delete when not composing)
  taken_.insert(k.key);
  return true;
}

void ImeTypist::Handle(const Input& in) {
  if (in.text.empty()) return HandleKey(in);
  EndComposition(End::kPutIn);  // (keys that came back may have started one before it)
  if (Judges()) {
    Sent s;
    s.id = last_key_;
    s.input = in;
    for (const auto& [n, w] : windows_) s.down[n] = w.down;
    s.taken = taken_;
    sent_.push_back(std::move(s));
  }
  Commit(in.text);
}

// One key, by what the server last said. To a server that judges keys it goes
// over numbered, in one message with what the input method said meanwhile, and
// is kept a while (docs/ime.md, 6.6.0).
void ImeTypist::HandleKey(const Input& in) {
  const Key& k = in.key;
  const bool numbered = Judges(), down = k.kind == Key::Kind::kDown;
  if (numbered) {
    Sent s;
    s.id = ++last_key_;
    s.input = in;
    for (const auto& [n, w] : windows_) s.down[n] = w.down;
    s.taken = taken_;
    sent_.push_back(std::move(s));
    if (sent_.size() > kKeysKept) sent_.pop_front();
  }
  // A key-down whose way goes by whether a text field over there takes text:
  // what this Mac takes that to be.
  std::optional<bool> field;
  if (down && facts_.composes && !k.shortcut) field = TakesText();
  in_hand_ = InHand{.collects = numbered};
  const bool took = InputMethodTakes(k);
  std::vector<ImeInput> said = std::move(in_hand_->said);
  in_hand_.reset();
  std::vector<ImeKeyEvent> events;
  if (!took) {
    if (down) taken_.erase(k.key);  // from now on it is down over there
    events = AsKeys(k);
  } else if (down && k.code != 0) {
    events.push_back({kKeyDown, k.code, k.modifiers});  // for the server to type, should nothing there take text
  }
  if (!numbered) {
    if (took) return;
    for (const ImeKeyEvent& e : events) wire_.SendKey(e);
    return;
  }
  // Nothing goes for the key-up of one the input method took, nor for Fn.
  if (took ? !down : events.empty() && said.empty()) return;
  Sent& s = sent_.back();
  s.as = took ? Sent::As::kComposed : field == false ? Sent::As::kKeyNoField : Sent::As::kKey;
  s.ack = Ack();
  ImeInput m = Message(ImeInput::Kind::kKey, seq_);  // not a message of its own: what it holds has its numbers
  m.key = s.id;
  m.im = took;
  m.field = took ? std::optional<bool>(true) : field;
  m.events = std::move(events);
  m.then = std::move(said);
  Send(std::move(m));
}

// A key as a key: the server's keyboard layout (and input method, without the
// client's) makes it a character.
std::vector<ImeKeyEvent> ImeTypist::AsKeys(const Key& k) {
  std::vector<ImeKeyEvent> out;
  if (k.code == 0) return out;
  auto go = [&](uint32_t kind) {
    const ImeKeyEvent e{kind, k.code, k.modifiers};
    // From an extra display's window it goes through the main one's
    // connection (to the focused app, not to a display): both know it is down.
    for (int n : {k.window, 0}) {
      local_.KeyGoes(n, e);
      Window& w = windows_[n];
      if (n != 0 ? !w.live : link_ == Link::kNone) return;
      kind == kKeyDown ? (void)w.down.insert(e.code) : (void)w.down.erase(e.code);
      if (n == 0) break;
    }
    out.push_back(e);
  };
  if (k.kind != Key::Kind::kModifier) {
    go(k.kind == Key::Kind::kDown ? kKeyDown : kKeyUp);  // auto-repeat arrives as further key-downs
  } else if (k.caps) {
    go(kKeyDown);  // one event for each press: the host toggles on a full one
    go(kKeyUp);
  } else if (windows_[k.window].down.count(k.code)) {
    go(kKeyUp);
  } else if (k.on) {
    go(kKeyDown);
  }
  return out;
}

void ImeTypist::Go(int window, const ImeKeyEvent& e, bool releasing) {
  auto track = [&](Window& w) { e.kind == kKeyDown ? (void)w.down.insert(e.code) : (void)w.down.erase(e.code); };
  if (facts_.observing && !releasing) return;
  if (window != 0) {
    if (!releasing) local_.KeyGoes(window, e);
    Window& w = windows_[window];
    if (!w.live) return;
    track(w);
  }
  if (!releasing || window != 0) local_.KeyGoes(0, e);
  if (link_ == Link::kNone) return;
  track(windows_[0]);
  wire_.SendKey(e);
}

void ImeTypist::ReleaseKeys(int window) {
  Window& w = windows_[window];
  ++w.releases;
  const std::set<uint32_t> keys = w.down;
  for (uint32_t k : keys) Go(window, {kKeyUp, k, 0}, true);
}

void ImeTypist::HandleAll(const std::vector<Input>& inputs) {
  std::set<int> late;
  for (const Input& in : inputs) {
    if (link_ == Link::kNone) break;
    Handle(in);
    if (in.text.empty() && in.releases != windows_[in.key.window].releases) late.insert(in.key.window);
  }
  // Windows that lost the focus (ReleaseKeys) after keys that went in only
  // now: nothing stays down over there, as when they lost it.
  for (int w : late) ReleaseKeys(w);
  if (!late.empty()) taken_.clear();
}

void ImeTypist::LetWaitingGo() { HandleAll(std::exchange(waiting_, {})); }

// Nothing is typed over there from here on (observing): what was typed goes
// in, a composition as it stands, and nothing stays down.
void ImeTypist::LetAllGo() {
  LetWaitingGo();
  EndComposition(End::kPutIn);
  // The extra displays' first: what is down from them the main window has too.
  for (auto w = windows_.rbegin(); w != windows_.rend(); ++w) ReleaseKeys(w->first);
  taken_.clear();
}

// The keys from `from` on, all sent before this was heard, were not used:
// handled again first, in order, as things stood before the first of them; the
// keys that waited go after them.
void ImeTypist::HandleAgain(uint64_t from) {
  const auto first = std::find_if(sent_.begin(), sent_.end(), [&](const Sent& s) { return s.id >= from; });
  if (first == sent_.end()) return;
  for (auto& [n, down] : first->down) {
    if (const auto w = windows_.find(n); w != windows_.end()) w->second.down = std::move(down);
  }
  taken_ = std::move(first->taken);
  std::vector<Input> again;
  for (auto it = first; it != sent_.end(); ++it) again.push_back(std::move(it->input));
  sent_.erase(first, sent_.end());
  HandleAll(again);  // numbered again (or as before, should the mode have ended)
}

// ---- the composition -------------------------------------------------------

void ImeTypist::Send(ImeInput m) {
  if (link_ == Link::kNone) return;
  using K = ImeInput::Kind;
  m.ack = Ack();
  if (in_hand_ && in_hand_->collects && (m.kind == K::kMark || m.kind == K::kCommit || m.kind == K::kCancel)) {
    in_hand_->said.push_back(std::move(m));  // goes over with the key
    return;
  }
  wire_.Send(m);
}

// The composition ends otherwise than by the input method. It is over on this
// side before the input method hears that: whatever it says to it finds none.
void ImeTypist::EndComposition(End how) {
  if (!open_) return;
  const Open was = *std::exchange(open_, std::nullopt);
  dropped_.push_back({Letters(was.text), now_ms_() + kAnswerMs, 0});
  if (how == End::kPutIn) Commit(was.text);
  if (how == End::kCancel) Send(Message(ImeInput::Kind::kCancel, ++seq_));
  if (where_) local_.Drop(*where_);
}

// The input method took it back itself (Escape, the last letter deleted).
void ImeTypist::Cleared() {
  if (!open_) return;
  open_.reset();
  Send(Message(ImeInput::Kind::kCancel, ++seq_));
}

// Whether the input method puts in what it was told to drop. That is done
// already, or not wanted. Before it was given another key, whatever it puts
// in is that. After that it may be a new text: only the very letters it was
// told to drop, and in a key's handling only in the first one's, before it
// can have composed them again.
bool ImeTypist::IsAnswer(const std::string& text) {
  std::erase_if(dropped_, [now = now_ms_()](const Dropped& d) { return now >= d.until; });
  const auto answered = std::find_if(dropped_.begin(), dropped_.end(), [&](const Dropped& d) {
    return d.keys_since == 0 || (d.letters == Letters(text) && !(in_hand_ && d.keys_since > 1));
  });
  if (answered == dropped_.end()) return false;
  dropped_.erase(answered);  // it answers once
  return true;
}

void ImeTypist::OnUnmark() { EndComposition(End::kPutIn); }

void ImeTypist::OnMark(const std::string& text, uint32_t length, std::optional<rdm::ImeRange> sel) {
  if (length == 0) return Cleared();
  std::erase_if(dropped_, [](const Dropped& d) { return d.keys_since == 0; });  // it composes again by itself
  if (!open_) open_ = Open{.text = {}, .length = 0, .first_seq = seq_ + 1};
  open_->text = text;
  open_->length = length;
  open_->last_key = last_key_;
  ImeInput m = Message(ImeInput::Kind::kMark, ++seq_);
  m.text = text;
  const bool within = sel && uint64_t{sel->location} + sel->length <= length;
  m.sel_location = within ? sel->location : length;
  m.sel_length = within ? sel->length : 0;
  Send(std::move(m));
}

void ImeTypist::OnInsert(const std::string& text) {
  if (IsAnswer(text)) return;
  if (text.empty()) return Cleared();
  if (!open_ && !in_hand_) return Take({{}, text});  // in its place among the keys
  open_.reset();
  Commit(text);
}

void ImeTypist::OnCommand() {
  if (in_hand_) in_hand_->given_back = true;
}

void ImeTypist::Commit(const std::string& text) {
  ImeInput m = Message(ImeInput::Kind::kCommit, ++seq_);
  m.text = text;
  Send(std::move(m));
  // The caret after it, for the composition that may start before the server's
  // answer (Ahead).
  if (!state_ || !state_->client) return;
  if (!ahead_) {
    if (!state_->caret) return;
    ahead_ = Ahead{*state_->caret, 0, state_->caret->x, 0};
  }
  const double units = local_.Width(text);
  // Before any commit was measured: text about 0.8 of the line height.
  const double per_unit = pixels_per_unit_ > 0 ? pixels_per_unit_ : ahead_->rect.height * 0.8 / 100.0;
  ahead_->rect.x += static_cast<int32_t>(std::lround(units * per_unit));
  ahead_->seq = seq_;
  ahead_->units += units;
}

// The composition is dropped on both sides first (the click may move the
// caret or the focus over there).
void ImeTypist::OnClick(ScreenPoint p) {
  ahead_.reset();  // the caret goes where the click is
  click_ = p;
  EndComposition(End::kCancel);
  OfferChanged();
}

// ---- macOS and the menu bar ------------------------------------------------

void ImeTypist::OfferChanged() {
  if (OffersText() == told_offers_) return;
  told_offers_ = !told_offers_;
  local_.OffersChanged();
}

const ImeRect* ImeTypist::Caret() const {
  if (ahead_) return &ahead_->rect;
  return state_ && state_->caret ? &*state_->caret : nullptr;
}

// Where the candidate window last was in this field; else about where the
// click was that focused it (Chromium, just focused, has not said yet where
// its caret is), or at the pointer.
ImeTypist::ScreenRect ImeTypist::Fallback(ScreenPoint pointer) const {
  if (last_shown_) return *last_shown_;
  const ScreenPoint p = click_.value_or(pointer);
  return {p.x, p.y - 20, 1, 20};
}

// 7.1.0 (docs/ime.md): which input source this Mac types with, for the
// server's menu bar icon. Said by its icon's fingerprint when it changes; the
// image goes once the server asks for it (SendIcon).
void ImeTypist::SaySource() {
  if (link_ != Link::kOn || !state_->badge || facts_.observing) return;
  std::string icon;
  const std::string source = local_.Source(&icon);
  if (source.empty()) return;
  const std::string said = source + "\n" + icon;
  if (said == source_said_) return;
  source_said_ = said;
  ImeInput m = Message(ImeInput::Kind::kSource, seq_);  // not one of the numbered messages
  m.source_id = source;
  m.icon = icon;
  Send(std::move(m));
}

// The server does not have this icon (ImeState need_icon): its image, once in
// the session (one it refused is not sent again).
void ImeTypist::SendIcon(const std::string& icon) {
  if (link_ == Link::kNone || icons_sent_.count(icon)) return;
  ImeInput m = Message(ImeInput::Kind::kSource, seq_);
  if (!local_.Icon(icon, &m.source_id, &m.png)) return;
  icons_sent_.insert(icon);
  m.icon = icon;
  Send(std::move(m));
}

}  // namespace rdmclient
