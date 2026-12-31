// The client's half of typing with its own input method (client/ime_typist.h):
// one test for each fault that was found, and random typing with the class
// joined to the server's own judge and tracker over two delayed queues.
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <queue>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "ime_typist.h"
#include "rdmachine/session/ime_key_judge.h"
#include "rdmachine/session/ime_state_tracker.h"

using rdmclient::ImeTypist;

namespace {

constexpr uint32_t kDown = ImeTypist::kKeyDown, kUp = ImeTypist::kKeyUp;
constexpr uint32_t kShift = 0xE1, kCommand = 0xE3;  // HID usages

// ---- one fault at a time ---------------------------------------------------

// A client typing with an input method that composes letters, puts them in
// with a space, and does nothing about a composition it is told to drop: the
// tests answer for it. What goes over is kept as text.
struct Desk : ImeTypist::Wire, ImeTypist::Local {
  int64_t now = 1000;
  ImeTypist ime{*this, *this, [this] { return now; }};
  ImeTypist::Facts facts{.local = true, .composes = true, .observing = false};
  rdm::ImeState there;  // the server's last word
  std::string letters;  // what the input method composes
  std::vector<std::string> out;

  Desk() {
    ime.Attach(facts);
    ime.Reset();
    there.available = there.client = there.keys = true;
    there.field = 1;
    Hear();
    out.clear();
  }
  void Hear() { ime.OnState(there, facts); }
  std::vector<std::string> Out() { return std::exchange(out, {}); }

  static std::string Name(const rdm::ImeKeyEvent& e) {
    return (e.kind == kDown ? "down " : "up ") + std::to_string(e.code);
  }
  static std::string Name(const rdm::ImeInput& m) {
    using K = rdm::ImeInput::Kind;
    switch (m.kind) {
      case K::kMark: return "mark " + m.text;
      case K::kCommit: return "commit " + m.text;
      case K::kCancel: return "cancel";
      case K::kMode: return m.mode_on ? "on" : "off";
      case K::kSource: return "source";
      case K::kKey: break;
    }
    std::string s = "key";
    for (const auto& t : m.then) s += " [" + Name(t) + "]";
    if (!m.im) {
      for (const auto& e : m.events) s += " " + Name(e);
    }
    return s;
  }
  void Send(const rdm::ImeInput& m) override { out.push_back(Name(m)); }
  void SendKey(const rdm::ImeKeyEvent& e) override { out.push_back(Name(e)); }
  bool Handle(const ImeTypist::Key& k) override {
    if (k.code == ' ') {
      if (letters.empty()) return false;
      ime.OnInsert(std::exchange(letters, {}));
    } else if (k.code == '<') {  // Delete
      if (letters.empty()) return false;
      letters.pop_back();
      if (letters.empty()) ime.OnInsert("");  // (some do it so, others with an empty mark)
      else Mark();
    } else {
      letters += static_cast<char>(k.code);
      Mark();
    }
    return true;
  }
  void Mark() { ime.OnMark(letters, static_cast<uint32_t>(letters.size()), std::nullopt); }
  void Drop(int) override { letters.clear(); }
  void Moved(int) override {}
  void OffersChanged() override {}
  void ModeChanged(bool) override {}
  void KeyGoes(int, const rdm::ImeKeyEvent&) override {}
  double Width(const std::string& t) override { return 50.0 * static_cast<double>(t.size()); }
  std::string Source(std::string*) override { return {}; }
  bool Icon(const std::string&, std::string*, std::vector<uint8_t>*) override { return false; }

  void Key(uint32_t code, bool down = true, int window = 0) {
    ImeTypist::Key k;
    k.kind = down ? ImeTypist::Key::Kind::kDown : ImeTypist::Key::Kind::kUp;
    k.key = static_cast<uint16_t>(code);
    k.code = code;
    k.window = window;
    ime.OnKey(k);
  }
  void Shift(bool on, int window = 0) {
    ImeTypist::Key k;
    k.kind = ImeTypist::Key::Kind::kModifier;
    k.key = 56;
    k.code = kShift;
    k.on = on;
    k.window = window;
    ime.OnKey(k);
  }
};

using Lines = std::vector<std::string>;

}  // namespace

// Until 7.5.0 whatever was put in after a dropped composition was not sent,
// however much later, until the next key.
TEST(ImeTypist, AnEmojiAfterADroppedCompositionIsSent) {
  Desk d;
  d.Key('n');
  EXPECT_EQ(d.Out(), Lines{"key [mark n]"});
  d.ime.OnClick({});
  EXPECT_EQ(d.Out(), Lines{"cancel"});
  d.now += 20;
  d.ime.OnInsert("n");  // the input method's answer: it puts in what it was told to drop
  EXPECT_EQ(d.Out(), Lines{});
  d.now += 1000;
  d.ime.OnInsert("😀");
  EXPECT_EQ(d.Out(), Lines{"commit 😀"});
}

// Its answer may come after the next key: that was text twice.
TEST(ImeTypist, ALateAnswerToADropIsNotText) {
  Desk d;
  d.Key('n');
  d.Key('i');
  d.ime.OnClick({});
  d.Key('h');
  d.Out();
  d.ime.OnInsert("n i");  // (as it showed it)
  EXPECT_EQ(d.Out(), Lines{});
  EXPECT_TRUE(d.ime.composing());
  d.Key(' ');
  EXPECT_EQ(d.Out(), Lines{"key [commit h]"});
  // The same letters typed again are text.
  d.Key('h');
  d.ime.OnClick({});
  d.Key('h');
  d.Out();
  d.Key(' ');
  EXPECT_EQ(d.Out(), Lines{"key [commit h]"});
}

// An input method that ends its composition by putting in nothing: the
// letters stayed in the field over there, and the next key went into them.
TEST(ImeTypist, AnEmptyTextEndsTheCompositionThereToo) {
  Desk d;
  d.Key('n');
  d.Out();
  d.Key('<');
  EXPECT_EQ(d.Out(), Lines{"key [cancel]"});
  EXPECT_FALSE(d.ime.composing());
}

// The first letters after a field got the focus: the server's word from
// before they came ("no text field") says nothing about them.
TEST(ImeTypist, ACompositionOnItsWayIsNotCancelledByAnEarlierWord) {
  Desk d;
  d.Key('n');
  d.Out();
  d.there.client = false;  // said before the key came there
  d.Hear();
  EXPECT_TRUE(d.ime.composing());
  EXPECT_TRUE(d.ime.OffersText());
  d.Key('i');
  EXPECT_EQ(d.Out(), Lines{"key [mark ni]"});
  // Said with both keys judged: nothing takes text there.
  d.there.judged = 2;
  d.Hear();
  EXPECT_FALSE(d.ime.composing());
  EXPECT_EQ(d.Out(), Lines{"cancel"});
}

// What the input method still says about the last session's composition went
// into the next one as text.
TEST(ImeTypist, NothingOfTheLastSessionGoesIntoTheNext) {
  Desk d;
  d.Key('n');
  d.ime.Reset();
  d.ime.Detach();
  d.ime.Attach(d.facts);
  d.ime.Reset();
  d.Hear();
  d.Out();
  d.now += 30;
  d.ime.OnInsert("n");
  EXPECT_EQ(d.Out(), Lines{});
}

// Observing starts: a composition stayed under way on both sides, and keys
// that waited were lost.
TEST(ImeTypist, WhatWasTypedBeforeObservingGoesIn) {
  Desk d;
  d.Key('n');
  d.Key('n', false);
  d.Key('i');
  d.Out();
  d.facts.observing = true;
  d.ime.Update(d.facts);
  EXPECT_EQ(d.Out(), Lines{"commit ni"});
  EXPECT_FALSE(d.ime.composing());

  Desk w;
  w.there.client = false;
  w.Hear();
  w.Key('a');  // as a key: nothing takes text there, as far as is known
  w.there.client = true;
  w.Hear();    // it may still come back: the next one waits
  w.Key('b');
  EXPECT_EQ(w.ime.held(), 1u);
  w.Out();
  w.facts.observing = true;
  w.ime.Update(w.facts);
  EXPECT_EQ(w.ime.held(), 0u);
  EXPECT_EQ(w.Out(), (Lines{"key [mark b]", "commit b", "up 97"}));
}

// A key held while the text field comes or goes: it is pressed once there
// and has to be let go there.
TEST(ImeTypist, AKeyHeldWhileTheFieldChangesIsLetGoThere) {
  Desk d;
  d.Key('n');  // composed
  d.there.client = false;
  d.there.ended = true;
  d.there.judged = 1;
  d.Hear();
  d.there.ended = false;
  d.Out();
  d.Key('n');  // it repeats, as a key now
  d.Key('n', false);
  EXPECT_EQ(d.Out(), (Lines{"key down 110", "key up 110"}));

  d.Key('j');  // a key
  d.there.judged = 4;
  d.there.client = true;
  d.Hear();
  d.Out();
  d.Key('j');  // it repeats, composed now
  d.Key('j', false);
  EXPECT_EQ(d.Out(), (Lines{"key [mark j]", "key up 106"}));
}

// Keys that come back are handled as things stood before them, in every
// window: Shift, held in the second display's window since, went over as let go.
TEST(ImeTypist, TheKeysOfEveryWindowArePutBack) {
  Desk d;
  d.ime.SetLive(1);
  d.there.client = false;
  d.Hear();
  d.Key('a');
  d.Key('a', false);
  d.Shift(true, 1);
  d.Key('b', true, 1);
  d.Out();
  d.there.client = true;
  d.there.back = 1;
  d.there.judged = 4;
  d.Hear();
  EXPECT_EQ(d.Out(), (Lines{"key [mark a]", "key down 225", "key [commit a] [mark b]"}));
}

// A held key repeats some 30 times a second, and the network may stand still
// for longer than 256 of them.
TEST(ImeTypist, EveryKeyThatMayComeBackIsKept) {
  Desk d;
  d.there.client = false;
  d.Hear();
  for (int i = 0; i < 400; ++i) d.Key('a');
  d.Out();
  d.there.client = true;
  d.there.back = 1;
  d.there.judged = 400;
  d.Hear();
  EXPECT_EQ(d.Out().size(), 400u);
}

// An emoji chosen while a key may still come back overtook the keys that wait.
TEST(ImeTypist, TextFromOutsideTheKeysKeepsItsPlace) {
  Desk d;
  d.there.client = false;
  d.Hear();
  d.Key('a');
  d.there.client = true;
  d.Hear();
  d.Out();
  d.Key('b');
  d.ime.OnInsert("😀");
  EXPECT_EQ(d.Out(), Lines{});
  d.there.back = 1;
  d.there.judged = 1;
  d.Hear();
  EXPECT_EQ(d.Out(), (Lines{"key [mark a]", "key [mark ab]", "commit ab", "commit 😀"}));
}

// The setting is turned off while a key may still come back: what follows has
// to come back with it, so it goes over numbered until that is settled.
TEST(ImeTypist, KeysStayNumberedWhileAnEarlierOneMayComeBack) {
  Desk d;
  d.there.client = false;
  d.Hear();
  d.Key('a');
  d.facts.local = false;
  d.ime.Update(d.facts);
  d.Key('b');
  EXPECT_EQ(d.Out(), (Lines{"key down 97", "off", "key down 98"}));
  d.there.judged = 2;
  d.Hear();
  d.Key('c');
  EXPECT_EQ(d.Out(), Lines{"down 99"});
}

// ---- both halves joined ----------------------------------------------------

namespace {

struct Random {
  std::mt19937_64 g;
  double In(double a, double b) { return a + (b - a) * (static_cast<double>(g() >> 11) * 0x1.0p-53); }
  int Pick(int n) { return static_cast<int>(g() % static_cast<uint64_t>(n)); }
  bool Chance(double p) { return In(0, 1) < p; }
};

// A clock that only the events move (ms).
struct Clock {
  struct Event {
    double t;
    uint64_t n;
    std::function<void()> f;
    bool operator<(const Event& o) const { return t != o.t ? t > o.t : n > o.n; }
  };
  std::priority_queue<Event> q;
  double now = 0;
  uint64_t n = 0;
  void At(double t, std::function<void()> f) { q.push({std::max(now, t), n++, std::move(f)}); }
  void In(double ms, std::function<void()> f) { At(now + ms, std::move(f)); }
  void RunUntil(double t) {
    while (!q.empty() && q.top().t <= t) {
      const Event e = q.top();
      q.pop();
      now = e.t;
      e.f();
    }
    now = std::max(now, t);
  }
};

// Every press of a key has a number of its own. It goes over in the upper
// bits of the modifiers, and what the input method says is the numbers of its
// letters ("12.13."): whatever arrives says which keys it was.
using Presses = std::vector<uint32_t>;
std::string TextOf(const Presses& v) {
  std::string s;
  for (uint32_t n : v) s += std::to_string(n) + ".";
  return s;
}
Presses PressesOf(const std::string& s) {
  Presses v;
  for (size_t i = 0; i < s.size(); i = s.find('.', i) + 1) v.push_back(static_cast<uint32_t>(std::stoul(s.substr(i))));
  return v;
}

// The server: its own judge and tracker, the media host's glue between them
// (media_host.cpp), and RDMachine Input with the applications in their
// simplest form: whatever happens there is done before the next message.
// Field 0 is a view that takes no text (a letter typed there moves the focus
// to 1, as Claude does), 1 and 2 are text fields, 3 is a password field.
struct Server {
  struct Effect {
    enum Kind { kKey, kText, kCancelled, kReplaced } kind;
    Presses presses;
    int session;
  };
  struct Field {
    uint64_t ctl = 0;
    Presses marked;
    uint64_t mark_id = 0;
  };
  Clock& clock;
  Random& random;
  std::function<void(const rdm::ImeState&)> say;
  std::function<void(const std::string&)> note;  // what happens there, for a run that is shown
  rdm::ImeKeyJudge judge;
  rdm::ImeStateTracker tracker;
  rdm::ImeState last;
  Field field[4] = {{1, {}, 0}, {2, {}, 0}, {3, {}, 0}, {4, {}, 0}};
  int focus = 1, session = 0;
  bool running = false, said = false;
  uint64_t last_seq = 0, next_id = 1;
  std::vector<Effect> tape;
  std::set<uint32_t> down;
  std::set<uint32_t> unused;  // texts not from a key that came where nothing took them, or too late
  std::set<int> gave_back;    // sessions in which keys came back
  int into_composition = 0;   // keys that went into one

  Server(Clock& c, Random& r) : clock(c), random(r) {}

  static bool Takes(int f) { return f == 1 || f == 2; }

  void Start() {
    ++session;
    running = true;
    said = false;
    last = {};
    last_seq = 0;
    down.clear();
    judge.Reset();
    tracker.Reset(Takes(focus), "app", field[focus].ctl);
    SendState(true);
  }
  // (What becomes of a composition when its session ends is the server's own
  // business: here it goes with it.)
  void End() {
    running = false;
    for (Field& f : field) f.marked.clear();
  }

  void SendState(bool force) {
    if (!running) return;
    rdm::ImeState s = tracker.state();
    s.available = s.keys = true;
    s.secure = focus == 3;
    s.back = judge.back();
    s.typed = judge.typed();
    s.judged = last.judged;
    if (!force && said && s == last) return;
    s.judged = judge.judged();
    last = s;
    said = true;
    say(s);
  }
  void Report() {
    if (!running || !Takes(focus)) return;
    rdm::ImeStateTracker::Report r;
    r.active = true;
    r.ctl = field[focus].ctl;
    r.app = "app";
    r.answers = last_seq;
    r.caret = rdm::ImeRect{0, 100 * focus + static_cast<int32_t>(tape.size() * 7 % 900), 300, 1, 19};
    if (tracker.OnReport(r, last_seq)) SendState(false);
  }

  void EndComposition(int f) {  // the system does: the letters go in as they are
    if (field[f].marked.empty()) return;
    note("the system ends " + TextOf(field[f].marked));
    tape.push_back({Effect::kText, std::exchange(field[f].marked, {}), session});
    if (!tracker.OnEnded(field[f].mark_id)) return;
    tracker.state().ended = true;
    judge.OnEnded();
    SendState(false);
    tracker.state().ended = false;
  }
  void Focus(int to) {
    const int from = focus;
    if (from == to) return;
    note("the focus goes to " + std::to_string(to));
    focus = to;
    auto let_go = [&] {
      EndComposition(from);
      if (Takes(from) && !(Takes(to) && tracker.state().field != 0 && taken)) tracker.OnField(false, "app", field[from].ctl);
      SendState(false);
    };
    auto take = [&] {
      if (Takes(to)) tracker.OnField(true, "app", field[to].ctl);
      SendState(false);
    };
    // macOS does the two in no fixed order.
    taken = random.Chance(0.5);
    if (taken) take();
    let_go();
    if (!taken) take();
    clock.In(30, [this] { Report(); });
  }
  bool taken = false;
  void Flicker() {  // the same field let go and taken again within a millisecond
    if (!Takes(focus)) return;
    EndComposition(focus);
    tracker.OnField(false, "app", field[focus].ctl);
    SendState(false);
    clock.In(random.In(0, 1), [this, f = focus] {
      if (focus != f) return;
      tracker.OnField(true, "app", field[f].ctl);
      SendState(false);
    });
  }
  void Click(int where) {
    if (where == focus) EndComposition(where);
    Focus(where);
    clock.In(60, [this] { Report(); });
  }

  void KeyEvent(const rdm::ImeKeyEvent& e) {
    if (e.kind == kUp) {
      down.erase(e.code);
      clock.In(60, [this] { Report(); });
      return;
    }
    down.insert(e.code);
    Presses& marked = field[focus].marked;
    note("key " + std::to_string(e.modifiers >> 8) + (marked.empty() || e.code >= 0xE0 ? "" : " into " + TextOf(marked)));
    if (!marked.empty() && e.code < 0xE0) {
      ++into_composition;
      tape.push_back({Effect::kReplaced, std::exchange(marked, {}), session});
    }
    tape.push_back({Effect::kKey, {e.modifiers >> 8}, session});
    if (focus == 0 && e.code >= 4 && e.code < 30 && !(e.modifiers & 0x0A)) {
      clock.In(random.In(0, 2), [this] {
        if (focus == 0) Focus(1);
      });
    }
  }
  void Message(const rdm::ImeInput& in) {
    using K = rdm::ImeInput::Kind;
    if (in.kind == K::kKey) return Key(in);
    const bool takes = in.kind == K::kMode || judge.TakesMessage(in.ack);
    if (in.kind == K::kCommit && (!takes || !tracker.state().client)) {
      for (uint32_t n : PressesOf(in.text)) unused.insert(n);
    }
    Take(in, takes);
  }
  void Key(const rdm::ImeInput& in) {
    using Keys = rdm::ImeKeyJudge::Verdict::Keys;
    const bool waited_for = last.client && !last.secure &&
                            ((!in.im && in.field && !*in.field) || (in.im && in.ack < judge.typed()));
    const auto v = judge.OnKey({in.key, in.ack, in.im, in.field}, tracker.state().client && focus != 3);
    if (judge.back()) gave_back.insert(session);
    if (v.told) SendState(false);
    else if (waited_for) SendState(true);
    for (const auto& t : in.then) Take(t, v.messages);
    for (const auto& e : in.events) {
      if (v.keys == Keys::kNone || (v.keys == Keys::kTyped && e.kind != kDown)) continue;
      KeyEvent(e);
      if (v.keys == Keys::kTyped) KeyEvent({kUp, e.code, e.modifiers});
    }
  }
  void Take(const rdm::ImeInput& in, bool takes) {
    using K = rdm::ImeInput::Kind;
    last_seq = in.seq;
    note((takes ? "takes " : "does not use ") + rdm::EncodeImeInput(in));
    if (!takes) return;
    Field& f = field[focus];
    if (in.kind == K::kMode) {
      SendState(false);
    } else if (in.kind == K::kMark) {
      tracker.OnMark(next_id);
      if (Takes(focus)) {
        f.marked = PressesOf(in.text);
        f.mark_id = next_id;
      }
      ++next_id;
    } else if (in.kind == K::kCommit) {
      tracker.OnCompositionDone();
      const Presses text = PressesOf(in.text);
      Presses gone;
      for (uint32_t n : f.marked) {
        if (std::find(text.begin(), text.end(), n) == text.end()) gone.push_back(n);
      }
      if (!gone.empty()) tape.push_back({Effect::kReplaced, gone, session});
      f.marked.clear();
      tape.push_back({Effect::kText, text, session});
    } else if (in.kind == K::kCancel) {
      if (!f.marked.empty()) tape.push_back({Effect::kCancelled, std::exchange(f.marked, {}), session});
      tracker.OnCompositionDone();
    }
    Report();
  }
};

struct Network {
  double delay, jitter;  // one way, ms
  double stall;          // the chance with each message that the network stands still for a while
};

// This Mac: the class, a pretended input method, and somebody who types,
// clicks, chooses emoji, switches settings; the focus over there moves,
// sessions end and move.
struct Round : ImeTypist::Wire, ImeTypist::Local {
  enum class What { kLetter, kSpace, kReturn, kDelete, kEscape, kArrow, kPoint, kShortcut, kModifier };
  struct Press {
    What what = What::kLetter;
    uint32_t n = 0, code = 0, modifiers = 0;
    int session = 0;
  };
  // The same letters put in this soon after they were dropped count as the
  // input method's answer (kAnswerMs): nobody chooses an emoji or a candidate
  // that fast.
  static constexpr double kAnswerWindow = 501;

  Network net;
  bool trace;
  Random random;
  Clock clock;
  Server server{clock, random};
  ImeTypist ime{*this, *this, [this] { return static_cast<int64_t>(clock.now); }};
  ImeTypist::Facts facts{.local = true, .composes = true, .observing = false};
  bool attached = false, in_front = true;
  int connection = 0;
  double arrives[2] = {0, 0}, still_until[2] = {0, 0};
  std::vector<Press> presses{{}};
  std::map<uint32_t, Press> fingers;  // keys held here, by code
  uint32_t modifiers = 0;
  Presses letters;  // what the input method composes
  const int answers;                // how it answers a drop
  const bool ends_with_nothing;     // Delete of the last letter: an empty text, not an empty mark
  double told = -1e9;               // when it was last told to drop
  std::set<uint32_t> excused;       // may be missing: dropped on purpose, or their session was cut
  std::set<uint32_t> outside;       // texts from outside the keys
  std::set<uint32_t> once;          // put in by an act that is not repeated (a candidate chosen with the mouse)
  std::map<std::string, std::string> wrong;

  Round(uint64_t seed, const Network& n, bool show)
      : net(n), trace(show), random{std::mt19937_64(seed)}, answers(random.Pick(6)), ends_with_nothing(random.Chance(0.3)) {
    server.note = [this](const std::string& s) { Note("    there: " + s); };
    server.say = [this](const rdm::ImeState& s) {
      Travel(1, [this, s, to = connection] {
        if (to != connection || !attached) return;
        Note("hears " + rdm::EncodeImeState(s));
        ime.OnState(s, facts);
      });
    };
  }

  void Note(const std::string& s) const {
    if (trace) std::printf("%9.1f  %s\n", clock.now, s.c_str());
  }
  void Travel(int way, std::function<void()> f) {
    if (random.Chance(net.stall)) still_until[way] = clock.now + random.In(200, 2500);
    arrives[way] = std::max(arrives[way], std::max(clock.now, still_until[way]) + net.delay + random.In(0, net.jitter));
    clock.At(arrives[way], std::move(f));
  }
  void ToServer(std::function<void()> f) {
    if (!attached) return;
    Travel(0, [this, f = std::move(f), to = connection] {
      if (to == connection && server.running) f();
    });
  }

  // Outlets.
  void Send(const rdm::ImeInput& m) override {
    const std::string p = rdm::EncodeImeInput(m);
    Note("sends " + p);
    ToServer([this, p] { server.Message(*rdm::DecodeImeInput(p)); });
  }
  void SendKey(const rdm::ImeKeyEvent& e) override {
    Note("sends " + Desk::Name(e));
    ToServer([this, e] { server.KeyEvent(e); });
  }
  bool Handle(const ImeTypist::Key& k) override {
    const Press& p = *static_cast<const Press*>(k.event.get());
    auto put_in = [&](bool with_key) {
      Presses text = std::exchange(letters, {});
      if (with_key) text.push_back(p.n);
      ime.OnInsert(TextOf(text));
      return true;
    };
    if (p.what == What::kLetter) {
      if (letters.empty() && random.Chance(0.03)) return put_in(true);
      letters.push_back(p.n);
      Mark();
      return true;
    }
    if (letters.empty()) {
      if (p.what == What::kPoint) return put_in(true);
      if (random.Chance(0.5)) return false;
      ime.OnCommand();
      return true;
    }
    excused.insert(p.n);  // it does something to the composition, and is no text
    switch (p.what) {
      case What::kSpace:
      case What::kPoint:
      case What::kReturn: excused.erase(p.n); return put_in(true);
      case What::kDelete:
        excused.insert(letters.back());
        letters.pop_back();
        if (letters.empty() && ends_with_nothing) ime.OnInsert("");
        else Mark();
        return true;
      case What::kEscape:
        excused.insert(letters.begin(), letters.end());
        letters.clear();
        Mark();
        return true;
      default: return true;  // an arrow moves inside the composition
    }
  }
  void Mark() {
    const std::string t = TextOf(letters);
    ime.OnMark(t, static_cast<uint32_t>(t.size()), std::nullopt);
  }
  void Drop(int) override {
    if (letters.empty()) return;
    const std::string had = TextOf(std::exchange(letters, {}));
    told = clock.now;
    if (answers == 1) ime.OnInsert(had);
    if (answers == 2) ime.OnMark("", 0, std::nullopt);
    if (answers == 3) ime.OnUnmark();
    if (answers >= 4) clock.In(random.In(0.5, answers == 4 ? 8 : 60), [this, had] { ime.OnInsert(had); });
  }
  void Moved(int) override {}
  void OffersChanged() override {}
  void ModeChanged(bool) override {}
  void KeyGoes(int, const rdm::ImeKeyEvent&) override {}
  double Width(const std::string& t) override { return 50.0 * static_cast<double>(t.size()); }
  std::string Source(std::string*) override { return "x"; }
  bool Icon(const std::string&, std::string*, std::vector<uint8_t>*) override { return false; }

  // The session, as the window handles it.
  void Connect() {
    ++connection;
    attached = true;
    Note("attached");
    ime.Attach(facts);
    ime.Reset();
    server.Start();
  }
  void CutAndReconnect() {
    Note("the connection is lost");
    ExcuseAll();
    ime.Reset();
    ime.ReleaseKeys(0);
    ime.Detach();
    attached = false;
    ++connection;
    server.End();
    clock.In(random.In(50, 400), [this] { Connect(); });
  }
  void Move() {
    Note("the session moved");
    ExcuseAll();
    ++connection;
    server.End();
    ime.ReleaseKeys(0);
    ime.Reset();
    server.Start();
  }
  void ExcuseAll() {
    for (uint32_t n = 1; n < presses.size(); ++n) excused.insert(n);
  }

  // The keyboard.
  Press& NewPress(What what, uint32_t code, uint32_t mods) {
    const uint32_t n = static_cast<uint32_t>(presses.size());
    presses.push_back({what, n, code, mods, server.session});
    return presses.back();
  }
  void Give(const Press& p, ImeTypist::Key::Kind kind, bool on = false) {
    if (!attached || facts.observing) return;  // (the window's key monitor)
    ImeTypist::Key k;
    k.kind = kind;
    k.key = static_cast<uint16_t>(p.code);
    k.code = p.code;
    k.modifiers = p.modifiers | p.n << 8;
    k.shortcut = (p.modifiers & 0x0A) != 0;
    k.on = on;
    k.event = std::make_shared<Press>(p);
    ime.OnKey(k);
  }
  void Tap(What what, uint32_t code) {
    if (!in_front || fingers.count(code)) return;
    const Press p = NewPress(what, code, modifiers);
    if (!attached || facts.observing) excused.insert(p.n);
    Note("key " + std::to_string(p.n) + " goes down (code " + std::to_string(code) + ")");
    fingers[code] = p;
    Give(p, ImeTypist::Key::Kind::kDown);
    clock.In(random.In(25, 110), [this, code] { Up(code); });
  }
  void Up(uint32_t code) {
    const auto it = fingers.find(code);
    if (it == fingers.end()) return;
    const Press p = it->second;
    fingers.erase(it);
    if (in_front) Give(p, ImeTypist::Key::Kind::kUp);
  }
  void Modifier(uint32_t bit, uint32_t code, bool on) {
    if (!in_front) return;
    modifiers = on ? modifiers | bit : modifiers & ~bit;
    const Press p = NewPress(What::kModifier, code, modifiers);
    Give(p, ImeTypist::Key::Kind::kModifier, on);
  }
  void Purposely(const std::function<void()>& f) {  // a composition dropped by this is no loss
    const Presses before = letters;
    f();
    if (letters.empty()) excused.insert(before.begin(), before.end());
  }

  void Step() {
    static constexpr uint32_t kLetters[] = {4, 17, 12, 11, 18, 27, 10, 23};
    const int r = random.Pick(1000);
    if (r < 620) return Tap(What::kLetter, kLetters[random.Pick(8)]);
    if (r < 740) return Tap(What::kSpace, 44);
    if (r < 760) return Tap(What::kReturn, 40);
    if (r < 790) return Tap(What::kDelete, 42);
    if (r < 800) return Tap(What::kEscape, 41);
    if (r < 820) return Tap(What::kArrow, 80);
    if (r < 845) return Tap(What::kPoint, 54);
    if (r < 865) {  // ⌘S
      Modifier(0x08, kCommand, true);
      Tap(What::kShortcut, 22);
      clock.In(random.In(30, 120), [this] { Modifier(0x08, kCommand, false); });
    } else if (r < 880) {
      Modifier(0x01, kShift, !(modifiers & 1));
    } else if (r < 905) {
      if (!in_front || !attached || facts.observing) return;
      const int where = random.Pick(3);
      Note("a click");
      Purposely([&] { ime.OnClick({}); });
      ToServer([this, where] { server.Click(where); });
    } else if (r < 942) {
      const int to = random.Pick(4);
      if (server.running) server.Focus(to);
    } else if (r < 950) {
      if (server.running) server.Flicker();
    } else if (r < 962) {  // an emoji, a moment after anything else
      clock.RunUntil(clock.now + 600);
      const uint32_t n = NewPress(What::kPoint, 0, 0).n;
      if (!attached || !ime.OffersText() || !letters.empty() || clock.now < told + kAnswerWindow) {
        excused.insert(n);
        return;
      }
      Note("an emoji: " + std::to_string(n));
      outside.insert(n);
      ime.OnInsert(TextOf({n}));
    } else if (r < 970) {
      if (letters.empty() || clock.now < told + kAnswerWindow) return;
      Note("a candidate chosen with the mouse");
      once.insert(letters.begin(), letters.end());
      ime.OnInsert(TextOf(std::exchange(letters, {})));
    } else if (r < 978) {
      once.insert(letters.begin(), letters.end());
      facts.composes = !facts.composes;
      Note(facts.composes ? "on Pinyin" : "on ABC");
      ime.Update(facts);
    } else if (r < 984) {
      if (!in_front || clock.now < told + kAnswerWindow) return;
      Note("another application is in front");
      in_front = false;
      ime.ReleaseKeys(0);
      ime.OnFocusLost();
      if (!letters.empty()) ime.OnInsert(TextOf(std::exchange(letters, {})));
      fingers.clear();
      modifiers = 0;
      clock.In(random.In(30, 500), [this] { in_front = true; });
    } else if (r < 988) {
      facts.observing = !facts.observing;
      Note(facts.observing ? "observing" : "controlling again");
      once.insert(letters.begin(), letters.end());
      ime.Update(facts);
      if (facts.observing) {
        ime.ReleaseKeys(0);
        fingers.clear();
        modifiers = 0;
      }
    } else if (r < 991) {  // in the menu: that takes a moment
      clock.RunUntil(clock.now + 700);
      facts.local = !facts.local;
      Note(facts.local ? "this Mac's input method" : "not this Mac's input method");
      Purposely([&] { ime.Update(facts); });
    } else if (r < 995) {
      if (attached) CutAndReconnect();
    } else if (r < 999) {
      if (attached) Move();
    }
  }

  void Go() {
    Connect();
    clock.RunUntil(300);
    for (int i = 0; i < 60; ++i) {
      clock.RunUntil(clock.now + (random.Chance(0.12) ? random.In(200, 900) : random.In(4, 120)));  // a hand's pace
      Step();
    }
    Note("nothing more is typed");
    if (facts.observing) {
      facts.observing = false;
      ime.Update(facts);
    }
    clock.RunUntil(clock.now + 600);
    if (!attached) clock.RunUntil(clock.now + 400);
    if (modifiers & 1) Modifier(0x01, kShift, false);
    if (modifiers & 8) Modifier(0x08, kCommand, false);
    // Until nothing is on its way any more, and a while longer.
    for (double end = clock.now + 3000; clock.now < end;) {
      clock.RunUntil(clock.now + 1000);
      end = std::max(end, std::max(arrives[0], arrives[1]) + 2500);
    }
    Check();
  }

  void Wrong(const std::string& what, uint32_t n = 0) {
    wrong.emplace(what, n ? "key " + std::to_string(n) : "");
    Note("WRONG: " + what + (n ? " " + std::to_string(n) : ""));
  }
  void Check() {
    std::vector<int> times(presses.size(), 0);
    uint32_t last = 0;
    // (Put in once by hand, and sent before a key came back: no longer there to come again.)
    auto loose = [&](uint32_t n) { return once.count(n) && server.gave_back.count(presses[n].session); };
    for (const Server::Effect& e : server.tape) {
      if (e.kind != Server::Effect::kKey && e.kind != Server::Effect::kText) continue;
      for (uint32_t n : e.presses) {
        if (n == 0 || presses[n].what == What::kModifier) continue;
        ++times[n];
        if (loose(n)) continue;
        if (e.session != presses[n].session) Wrong("something of an earlier session", n);
        if (n < last && times[n] == 1) Wrong("out of order", n);
        last = std::max(last, n);
      }
    }
    const std::set<uint32_t> composing(letters.begin(), letters.end());
    for (uint32_t n = 1; n < presses.size(); ++n) {
      if (presses[n].what == What::kModifier || loose(n)) continue;
      if (outside.count(n) && server.unused.count(n) && times[n] == 0) continue;  // no field took it
      if (times[n] > 1) Wrong("twice", n);
      if (times[n] == 0 && !excused.count(n) && !composing.count(n)) Wrong("lost", n);
    }
    if (ime.held()) Wrong("keys held for ever");
    const bool there = std::any_of(std::begin(server.field), std::end(server.field),
                                   [](const Server::Field& f) { return !f.marked.empty(); });
    if (there && !ime.composing()) Wrong("a composition left over there");
    if (ime.composing() && !there) Wrong("a composition left here");
    if (!server.down.empty()) Wrong("a key left down over there");
    if (server.into_composition) Wrong("a key went into a composition");
  }
};

}  // namespace

// Whatever happens meanwhile: every key arrives once and in order, as a key
// or as text; no text twice, none lost; a composition ends on both sides; no
// key waits or stays down for ever; nothing of a session that is over goes
// into the next. To see a run: RDM_IME_SEED=number, with its line below.
TEST(ImeTypist, WhateverIsTypedArrivesOnceAndInOrder) {
  const char* one = std::getenv("RDM_IME_SEED");
  int bad = 0;
  for (const Network& net : {Network{20, 10, 0}, Network{100, 60, 0}, Network{100, 60, 0.02}, Network{100, 150, 0.1}}) {
    for (uint64_t seed = one ? std::strtoull(one, nullptr, 10) : 1, end = one ? seed + 1 : 1001; seed != end; ++seed) {
      Round round(seed, net, one != nullptr);
      round.Go();
      if (round.wrong.empty() || ++bad > 5) continue;
      std::string what;
      for (const auto& [w, n] : round.wrong) what += "\n  " + w + (n.empty() ? "" : ": " + n);
      ADD_FAILURE() << "seed " << seed << ", " << net.delay << " to " << net.delay + net.jitter << " ms, stall "
                    << net.stall << what;
    }
  }
  EXPECT_EQ(bad, 0) << "of 4000 runs";
}
