// The client's half of typing with this Mac's own input method (docs/ime.md):
// what it remembers and every decision, without AppKit and without a
// connection. The window (remote_window.mm) hands in what happens - keys, what
// the input method says, what the server says, clicks, the settings - and
// carries out what comes back, over two outlets: Wire, to the server, and
// Local, this Mac's input method and the window itself. Main thread only.
//
// The server judges each key as it arrives (session/ime_key_judge.h) and
// gives back those this Mac handled otherwise than its text field there asks
// for. So what the user types has one order, and every key is in one place:
// waiting (an earlier one may still come back), sent (it may come back
// itself), or settled, and then nothing is kept of it.
#pragma once
#include <algorithm>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "rdmachine/ime_wire.h"

namespace rdmclient {

class ImeTypist {
 public:
  static constexpr uint32_t kKeyDown = 5, kKeyUp = 6;  // RDA_INPUT_KEY_DOWN / _UP

  // A key event of this Mac, as the window's key monitor saw it.
  struct Key {
    enum class Kind { kDown, kUp, kModifier };
    Kind kind = Kind::kDown;
    uint16_t key = 0;        // this Mac's key code
    uint32_t code = 0;       // the same on the wire (a USB HID usage); 0: none there (Fn)
    uint32_t modifiers = 0;  // RDA_MOD_*
    bool shortcut = false;   // Command or Control is held
    bool on = false;         // kModifier: its flag is set after this
    bool caps = false;       // kModifier: Caps Lock
    int window = 0;          // 0: the main window, 1 and up: the extra displays'
    std::shared_ptr<const void> event;  // the window's own, handed back with the key (NSEvent)
  };
  struct ScreenRect {
    double x = 0, y = 0, w = 0, h = 0;
  };
  struct ScreenPoint {
    double x = 0, y = 0;
  };
  // What this Mac is set to now.
  struct Facts {
    bool local = false;      // the user's choice: this Mac's input method
    bool composes = false;   // its input source composes (Pinyin, Kana)
    bool observing = false;  // nothing is typed over there
  };

  // What goes to the server, in order.
  class Wire {
   public:
    virtual ~Wire() = default;
    virtual void Send(const rdm::ImeInput& m) = 0;
    virtual void SendKey(const rdm::ImeKeyEvent& e) = 0;  // a key event by itself
  };
  // What this Mac's input method and the window are told and asked.
  class Local {
   public:
    virtual ~Local() = default;
    // Gives the input method a key (OnMark, OnInsert, OnUnmark, OnCommand
    // come meanwhile); false: it has no use for it.
    virtual bool Handle(const Key& k) = 0;
    virtual void Drop(int window) = 0;      // its composition is over (discardMarkedText)
    virtual void Moved(int window) = 0;     // the caret is elsewhere (invalidateCharacterCoordinates)
    virtual void OffersChanged() = 0;       // OffersText() is another now
    virtual void ModeChanged(bool on) = 0;  // right after the server was told
    virtual void KeyGoes(int window, const rdm::ImeKeyEvent& e) = 0;  // as a key, from this window
    virtual double Width(const std::string& text) = 0;  // in the system font at 100 pt
    virtual std::string Source(std::string* icon) = 0;  // the input source now, its icon's fingerprint
    virtual bool Icon(const std::string& icon, std::string* source, std::vector<uint8_t>* png) = 0;
  };

  ImeTypist(Wire& wire, Local& local, std::function<int64_t()> now_ms)
      : wire_(wire), local_(local), now_ms_(std::move(now_ms)) {}

  // The session. Attach, then Reset: nothing of the last one goes on; Reset
  // alone when it moved to another graphical session over there.
  void Attach(const Facts& f);
  void Reset();
  void Detach() { link_ = Link::kNone; }
  void SetLive(int window) { windows_[window].live = true; }  // an extra display's picture is there
  void Close(int window);                                     // and its window is gone
  void OnSilence();  // 3 s and not a word from the server
  uint64_t session() const { return session_; }

  void OnState(const rdm::ImeState& s, const Facts& f);  // the server's word
  void Update(const Facts& f);                           // a setting or the input source changed

  // Keys.
  void OnKey(const Key& k);
  void Pass(int window, const rdm::ImeKeyEvent& e) { Go(window, e, false); }  // made here, not typed
  void ReleaseKeys(int window);  // lets go of what is down over there from this window
  void OnFocusLost() { taken_.clear(); }

  // What the input method says (NSTextInputClient). length: in UTF-16, as sel.
  void OnMark(const std::string& text, uint32_t length, std::optional<rdm::ImeRange> sel);
  void OnInsert(const std::string& text);
  void OnCommand();  // it gives the key back: it goes on as a key
  void OnUnmark();   // the composition goes in as it stands
  void OnClick(ScreenPoint p);

  bool heard() const { return state_.has_value(); }
  bool mode() const { return link_ == Link::kOn; }
  // Whether the remote view is a text field for macOS now (docs/ime.md, 6.5.4).
  bool OffersText() const { return link_ == Link::kOn && TakesText() && !facts_.observing; }
  bool FollowsLanguage() const;  // the server follows this Mac's input source (keyboard language sync)
  bool composing() const { return open_.has_value(); }
  uint32_t length() const { return open_ ? open_->length : 0; }
  size_t held() const { return waiting_.size(); }

  // Where the candidate window goes: the caret over there; before the server
  // has said where that is, Fallback(). Shown: where it went on this screen.
  const rdm::ImeRect* Caret() const;
  void Shown(ScreenRect r) { last_shown_ = r; }
  ScreenRect Fallback(ScreenPoint pointer) const;

 private:
  // How far this Mac and the server are.
  enum class Link {
    kNone,     // no session: nothing is sent
    kWaiting,  // a session; its server has not said yet whether it takes this Mac's input method
    kSilent,   // ... nor in 3 s: one older than 6.2.0, which follows this Mac's input source instead
    kOff,      // it has spoken, and knows that this Mac's input method is not used
    kOn,       // it knows that this Mac's input method is used, and stays on RDMachine Input
  };
  // What the input method composes, as the server was told.
  struct Open {
    std::string text;
    uint32_t length = 0;     // UTF-16
    uint64_t first_seq = 0;  // the message that started it
    uint64_t last_key = 0;   // the last key that changed it
  };
  // How a composition ends that the input method did not end itself.
  enum class End {
    kPutIn,     // it goes in as it stands
    kCancel,    // the server takes its letters back
    kSilently,  // the server knows, or is another one by now
  };
  // The input method was told to drop a composition. It may answer by putting
  // it in, at once or a moment later: that is not sent (IsAnswer).
  struct Dropped {
    std::string letters;  // of the composition
    int64_t until = 0;    // what it puts in later is the user's (an emoji)
    int keys_since = 0;   // it was given: what it puts in may be theirs
  };
  // The key the input method has in hand, and what it says meanwhile.
  struct InHand {
    bool collects = false;  // that goes over with the key (a server that judges keys)
    bool given_back = false;
    std::vector<rdm::ImeInput> said;
  };
  // What the user did, in order: a key, or a text put in outside one (an
  // emoji chosen with the mouse, dictation).
  struct Input {
    Key key;
    std::string text;       // not empty: this, and no key
    uint64_t releases = 0;  // the key's window's ReleaseKeys count when it was typed
  };
  // One as it went over, for as long as it may come back (6.6.0).
  struct Sent {
    uint64_t id = 0;  // the key's number; a text's: that of the last key before it
    Input input;
    std::map<int, std::set<uint32_t>> down;  // the keys down over there before it, by window
    std::set<uint16_t> taken;                // keys whose key-down the input method took, before it
    enum class As {
      kNothing,     // nothing went over for it
      kKey,         // a key, whatever has the focus there
      kKeyNoField,  // a key, taking it that no text field takes text there
      kComposed,    // the input method took it
    } as = As::kNothing;
    uint64_t ack = 0;  // what this Mac had heard of back and typed then
  };
  struct Window {
    bool live = false;  // an extra display's: its picture is connected
    std::set<uint32_t> down;
    uint64_t releases = 0;
  };
  // Where the caret will be once what was committed is in, until the server
  // says (a round trip: the next composition starts before that). The text's
  // width is guessed from the system font, scaled by what the last commits
  // really took (6.3.6).
  struct Ahead {
    rdm::ImeRect rect;
    uint64_t seq = 0;    // the commit it waits for
    int32_t from_x = 0;  // the caret the server last gave, before those commits
    double units = 0;    // their width at 100 pt
  };

  // The server judges each key as it arrives: in the mode, and after it while
  // a key sent in it may still come back (what follows comes back with it).
  bool Judges() const { return state_ && state_->keys && (link_ == Link::kOn || !sent_.empty()); }
  bool FieldThere() const { return state_ && state_->client && !state_->secure; }
  // The composition is on its way: the server had not judged its last key
  // when it last spoke, so "no text field" says nothing about it yet.
  bool OnItsWay() const { return open_ && Judges() && open_->last_key > judged_; }
  bool TakesText() const { return FieldThere() || OnItsWay(); }
  uint64_t Ack() const { return std::max(back_, typed_); }
  void Send(rdm::ImeInput m);
  void Go(int window, const rdm::ImeKeyEvent& e, bool releasing);
  std::vector<rdm::ImeKeyEvent> AsKeys(const Key& k);
  bool InputMethodTakes(const Key& k);
  void Take(Input in);
  void Handle(const Input& in);
  void HandleKey(const Input& in);
  bool MustWait() const;
  void HandleAll(const std::vector<Input>& inputs);
  void LetWaitingGo();
  void HandleAgain(uint64_t from);
  void LetAllGo();
  void EndComposition(End how);
  void Cleared();
  bool IsAnswer(const std::string& text);
  void Commit(const std::string& text);
  void OfferChanged();
  void SaySource();
  void SendIcon(const std::string& icon);

  Wire& wire_;
  Local& local_;
  std::function<int64_t()> now_ms_;

  // This Mac's.
  Facts facts_;
  std::map<int, Window> windows_;
  std::set<uint16_t> taken_;  // keys whose key-down the input method took (their key-up goes nowhere)
  std::optional<int> where_;  // the window it works in
  std::optional<InHand> in_hand_;
  std::vector<Dropped> dropped_;  // not answered yet, oldest first (also of a session that is over)
  bool told_offers_ = false;  // what macOS was last told of OffersText()
  uint64_t seq_ = 0;          // the last message; goes on from session to session
  uint64_t session_ = 0;      // counts them, for timers that outlive one

  // The session's.
  Link link_ = Link::kNone;
  std::optional<rdm::ImeState> state_;  // the server's last word; there in kOff and kOn
  uint64_t last_key_ = 0;               // the last key's number
  uint64_t back_ = 0, typed_ = 0, judged_ = 0;  // the server's, as last heard
  std::optional<Open> open_;
  std::deque<Sent> sent_;  // oldest first
  std::vector<Input> waiting_;  // typed after one that may still come back: they go in after that
  std::optional<Ahead> ahead_;
  double pixels_per_unit_ = 0;  // learned from commits; 0 = not yet
  std::optional<ScreenRect> last_shown_;
  std::optional<ScreenPoint> click_;  // the last one in the picture
  uint32_t field_ = 0;        // the server's field number last_shown_ belongs to (0 = not said)
  std::string last_app_;      // ... or, from a server that does not say, the last app named
  std::string source_said_;   // the input source and icon this session's server last heard
  std::set<std::string> icons_sent_;  // the images it was sent
};

}  // namespace rdmclient
