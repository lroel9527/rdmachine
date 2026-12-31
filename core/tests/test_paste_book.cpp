#include <gtest/gtest.h>

#include <algorithm>
#include <limits>
#include <map>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "rdmachine/paste_book.h"

using namespace rdm;
using S = PasteState;

namespace {

constexpr uint64_t kBig = 100'000'000;

struct Session : FileRequester {
  void Wake() override { ++wakes; }
  int wakes = 0;
};

// The system's side: what it was told.
struct Told : PasteBook::Outlet {
  bool FileHere(const std::string& id, const std::string& path) override {
    if (readable) here[id] = path;
    return readable;
  }
  void FileGrowing(const std::string&, const std::string&, uint64_t) override {}
  void FileProgress(const std::string&, uint64_t) override {}
  void FileFailed(const std::string& id, const std::string& why) override { failed[id] = why; }
  void TreeFailed(const std::string& id, const std::string& why) override { failed["tree " + id] = why; }
  void CopyGone(const std::string& copy, uint64_t) override { gone.push_back(copy); }
  bool readable = true;
  std::map<std::string, std::string> here, failed;
  std::vector<std::string> gone;
};

FileEntry File(const std::string& name, uint64_t size) {
  FileEntry e;
  e.path = name;
  e.size = size;
  return e;
}

FileEntry Dir(const std::string& name) {
  FileEntry e;
  e.path = name;
  e.kind = FileKind::kDir;
  return e;
}

// "fetch0 stop3": the work given out.
std::string Work(PasteBook& b, Session* s) {
  std::string out;
  for (const PasteWork& w : b.TakeWork(s)) {
    if (!out.empty()) out += " ";
    out += w.kind == PasteWork::Kind::kTree ? "tree" : w.kind == PasteWork::Kind::kFetch ? "fetch" : "stop";
    out += std::to_string(w.item);
  }
  return out;
}

bool Offered(const PasteBook& b, uint64_t announce, double now) {
  const auto until = b.Offered();
  auto it = until.find(announce);
  return it != until.end() && now < it->second;
}

// A session with "p" and one copy of its on the clipboard: "c1" (announced as 7).
struct Book : ::testing::Test {
  void Copy(std::vector<FileEntry> items) {
    b.Connected(&s, "p", 0);
    b.Add("c1", 7, "p", items, 0);
    b.OnClipboard(7, 0);
  }
  void Arrives(uint32_t item, const std::string& path, double now, bool last = true) {
    b.FileReady(7, item, path, "/staged", kBig);
    if (last) b.ItemDone(7, item, "", now);
  }
  Told told;
  PasteBook b{&told};
  Session s;
};

}  // namespace

TEST_F(Book, AnItemGoesFromOfferedToHere) {
  Copy({File("a", kBig)});
  EXPECT_EQ(b.StateOf(7, 0), S::kOffered);
  EXPECT_EQ(Work(b, &s), "");
  b.Ask("c1/0", 1);
  EXPECT_EQ(b.StateOf(7, 0), S::kWanted);
  EXPECT_GT(s.wakes, 0);
  EXPECT_EQ(Work(b, &s), "fetch0");
  EXPECT_EQ(b.StateOf(7, 0), S::kFetching);
  EXPECT_EQ(Work(b, &s), "");  // given out once
  b.Ask("c1/0", 1);
  EXPECT_EQ(Work(b, &s), "");  // a second one who waits asks for nothing new
  Arrives(0, "", 2);
  EXPECT_EQ(b.StateOf(7, 0), S::kHere);
  EXPECT_EQ(told.here.count("c1/0"), 1u);
  // Pasted again: from what is here.
  told.here.clear();
  b.Ask("c1/0", 3);
  EXPECT_EQ(told.here.count("c1/0"), 1u);
  EXPECT_EQ(Work(b, &s), "");
}

TEST_F(Book, ACancelledPasteIsStoppedAndCanBePastedAgain) {
  Copy({File("a", kBig)});
  b.Ask("c1/0", 1);
  Work(b, &s);
  b.Cancel("c1/0", 2);
  EXPECT_EQ(b.StateOf(7, 0), S::kStopping);
  EXPECT_EQ(Work(b, &s), "stop0");
  EXPECT_EQ(b.StateOf(7, 0), S::kOffered);
  b.Ask("c1/0", 3);
  EXPECT_EQ(Work(b, &s), "fetch0");
  // Asked for again before the session took the stop: the peer has not heard of it, the fetch just goes on.
  b.Cancel("c1/0", 4);
  b.Ask("c1/0", 4);
  EXPECT_EQ(b.StateOf(7, 0), S::kFetching);
  EXPECT_EQ(Work(b, &s), "");
  // Cancelled before the peer was asked: it never is.
  b.Cancel("c1/0", 5);
  Work(b, &s);
  b.Ask("c1/0", 6);
  b.Cancel("c1/0", 6);
  EXPECT_EQ(Work(b, &s), "");
  EXPECT_EQ(b.StateOf(7, 0), S::kOffered);
}

TEST_F(Book, ACancelledPasteDoesNotHoldUpAnotherOfTheSameCopy) {
  Copy({File("a", kBig), File("b", kBig)});
  b.Ask("c1/0", 1);
  b.Ask("c1/1", 1);
  EXPECT_EQ(Work(b, &s), "fetch0 fetch1");
  b.Cancel("c1/0", 2);
  EXPECT_EQ(Work(b, &s), "stop0");
  EXPECT_EQ(b.StateOf(7, 1), S::kFetching);
}

TEST_F(Book, WhatArrivesAsItIsCancelledIsHere) {
  Copy({File("a", kBig)});
  b.Ask("c1/0", 1);
  Work(b, &s);
  b.Cancel("c1/0", 2);
  Arrives(0, "", 2);
  EXPECT_EQ(b.StateOf(7, 0), S::kHere);
  EXPECT_EQ(Work(b, &s), "");
}

TEST_F(Book, ACutFetchWaitsForTheNextSessionWithThatPeer) {
  Copy({File("a", kBig)});
  Session other, second, third;
  b.Connected(&other, "q", 0);
  b.Ask("c1/0", 1);
  Work(b, &s);
  b.Gone(&s, 10);
  EXPECT_EQ(b.StateOf(7, 0), S::kWanted);
  EXPECT_EQ(Work(b, &other), "");
  b.Check(10 + 149);  // the client tries for 120 s
  EXPECT_EQ(b.StateOf(7, 0), S::kWanted);
  EXPECT_TRUE(told.failed.empty());
  b.Connected(&second, "p", 159);
  EXPECT_GT(second.wakes, 0);
  EXPECT_EQ(Work(b, &second), "fetch0");
  // Nobody comes back: whoever waits is told, and from then on nobody is made to wait.
  b.Gone(&second, 200);
  b.Check(349);
  EXPECT_TRUE(told.failed.empty());
  b.Check(351);
  EXPECT_EQ(told.failed["c1/0"], "not connected");
  EXPECT_EQ(b.StateOf(7, 0), S::kOffered);
  EXPECT_FALSE(Offered(b, 7, 352));
  told.failed.clear();
  b.Ask("c1/0", 352);
  EXPECT_EQ(told.failed.count("c1/0"), 1u);
  // Whenever the peer is back, it can be pasted again.
  b.Connected(&third, "p", 5000);
  EXPECT_TRUE(Offered(b, 7, 5000));
  b.Ask("c1/0", 5001);
  EXPECT_EQ(Work(b, &third), "fetch0");
}

TEST_F(Book, ASessionThatTookOverGoesOnWithIt) {
  Copy({File("a", kBig)});
  Session next;
  b.Ask("c1/0", 1);
  Work(b, &s);
  b.Connected(&next, "p", 2);
  EXPECT_EQ(Work(b, &next), "");
  b.Gone(&s, 3);
  EXPECT_EQ(Work(b, &next), "fetch0");
}

TEST_F(Book, SmallFilesAreAskedForAheadAndStoppedWithThePaste) {
  std::vector<FileEntry> files;
  for (int i = 0; i < 1000; ++i) files.push_back(File("f" + std::to_string(i), 10'000));
  Copy(files);
  const size_t ahead = PasteBook::kAheadBytes / 10'000;
  b.Ask("c1/0", 1);
  auto w = b.TakeWork(&s);
  EXPECT_EQ(w.size(), 1 + ahead);
  EXPECT_EQ(w[0].item, 0u);  // the one somebody waits for goes first
  Arrives(0, "", 1);
  b.Ask("c1/1", 1);
  EXPECT_EQ(b.TakeWork(&s).size(), 1u);  // the window moves on by one
  b.Cancel("c1/1", 2);
  w = b.TakeWork(&s);
  EXPECT_EQ(w.size(), 1 + ahead);
  EXPECT_TRUE(std::all_of(w.begin(), w.end(), [](const PasteWork& x) { return x.kind == PasteWork::Kind::kStop; }));
}

TEST_F(Book, ABigFileIsNotAskedForAhead) {
  Copy({File("a", 10), File("b", kBig), File("c", 10)});
  b.Ask("c1/0", 1);
  EXPECT_EQ(Work(b, &s), "fetch0");
}

TEST_F(Book, AFolderNobodyAsksForAnyMoreIsStopped) {
  Copy({Dir("d")});
  b.Ask("c1/0/x", 1);
  Work(b, &s);
  Arrives(0, "x", 1, false);  // Finder has x, and the rest of the folder comes
  b.Ask("c1/0/y", 15);
  Arrives(0, "y", 15, false);
  b.Check(34);
  EXPECT_EQ(b.StateOf(7, 0), S::kFetching);
  b.Check(36);
  EXPECT_EQ(Work(b, &s), "stop0");
  // What is here stays; the next file it asks for is fetched.
  told.here.clear();
  b.Ask("c1/0/x", 40);
  EXPECT_EQ(told.here.count("c1/0/x"), 1u);
  b.Ask("c1/0/z", 41);
  EXPECT_EQ(Work(b, &s), "fetch0");
}

TEST_F(Book, AStagedFileThatIsGoneIsNotCalledHere) {
  Copy({File("a", kBig)});
  b.Ask("c1/0", 1);
  Work(b, &s);
  Arrives(0, "", 1);
  told.readable = false;  // the system emptied the caches
  b.Ask("c1/0", 2);
  EXPECT_EQ(b.StateOf(7, 0), S::kWanted);
  EXPECT_EQ(Work(b, &s), "fetch0");
}

TEST_F(Book, ACopyOffTheClipboardGoesAMinuteAfterItWasLastUsed) {
  Copy({File("a", kBig)});
  b.Ask("c1/0", 1);
  Work(b, &s);
  b.Add("c2", 8, "p", {File("b", 1)}, 5);
  b.OnClipboard(8, 5);
  b.Check(500);
  EXPECT_TRUE(told.gone.empty());  // Finder is still copying from it
  Arrives(0, "", 600);
  EXPECT_EQ(b.NextCheck(), 660);
  b.Check(661);
  EXPECT_EQ(told.gone, std::vector<std::string>{"c1"});
  b.Check(1e6);
  EXPECT_EQ(told.gone.size(), 1u);  // c2 is on the clipboard
  b.OnClipboard(0, 1e6);
  b.Check(1e6 + 61);
  EXPECT_EQ(told.gone.size(), 2u);
}

// Whatever happens, in any order: what is not at rest is somebody's work or has a time at which it is looked at,
// nothing is asked of the peer twice, and whoever waits is answered in the end.
TEST(PasteBook, EveryStateHasAPlan) {
  struct Run {
    int session;
    uint64_t copy;
    uint32_t item;
  };
  for (uint32_t seed = 1; seed <= 100; ++seed) {
    SCOPED_TRACE("seed " + std::to_string(seed));
    std::mt19937 rng(seed);
    auto dice = [&](size_t n) { return static_cast<size_t>(rng() % n); };
    Told told;
    PasteBook b(&told);
    b.set_log([](const std::string& line) { EXPECT_EQ(line.find("unexpected"), std::string::npos) << line; });
    Session sessions[3];
    const char* const peers[3] = {"p", "p", "q"};
    bool up[3] = {};
    double now = 0;
    std::map<uint64_t, std::vector<FileEntry>> copies;
    std::set<std::string> waiting;  // in Finder
    std::vector<Run> runs;          // what the sessions are fetching

    auto id_of = [&](uint64_t copy, uint32_t item) { return "c" + std::to_string(copy) + "/" + std::to_string(item); };
    auto is_dir = [&](uint64_t copy, uint32_t item) { return copies[copy][item].kind == FileKind::kDir; };
    auto settle = [&] {
      for (const auto& [id, x] : told.here) waiting.erase(id);
      for (const auto& [id, x] : told.failed) waiting.erase(id);
      told.here.clear();
      told.failed.clear();
    };
    auto work = [&](int s) {
      if (!up[s]) return;
      for (const PasteWork& w : b.TakeWork(&sessions[s])) {
        auto same = [&](const Run& r) { return r.copy == w.announce && r.item == w.item; };
        if (w.kind == PasteWork::Kind::kTree) b.TreeHere(w.announce, w.item, 5);
        if (w.kind == PasteWork::Kind::kStop) std::erase_if(runs, same);
        if (w.kind != PasteWork::Kind::kFetch) continue;
        ASSERT_TRUE(std::none_of(runs.begin(), runs.end(), same)) << "asked for twice";
        runs.push_back({s, w.announce, w.item});
      }
    };
    auto finish = [&](const Run& r) {
      if (is_dir(r.copy, r.item)) {
        for (const char* f : {"x0", "x1", "x2"}) b.FileReady(r.copy, r.item, f, "/staged", 9);
      } else {
        b.FileReady(r.copy, r.item, "", "/staged", 9);
      }
      b.ItemDone(r.copy, r.item, "", now);
    };

    for (int step = 0; step < 400; ++step) {
      now += static_cast<double>(dice(4) ? dice(3) : dice(80));
      const int s = static_cast<int>(dice(3));
      const size_t what = dice(11);
      if (what == 0 && !up[s]) {
        up[s] = true;
        b.Connected(&sessions[s], peers[s], now);
      } else if (what == 1 && up[s]) {
        std::erase_if(runs, [&](const Run& r) { return r.session == s; });
        up[s] = false;
        b.Gone(&sessions[s], now);
      } else if (what == 2 && up[s]) {
        std::vector<FileEntry> items;
        for (size_t k = 0; k <= dice(6); ++k) items.push_back(dice(3) ? File("f", dice(2) ? 10 : kBig) : Dir("d"));
        const uint64_t copy = copies.size() + 1;
        copies[copy] = items;
        b.Add("c" + std::to_string(copy), copy, peers[s], items, now);
        b.OnClipboard(copy, now);
      } else if (what == 3) {
        b.OnClipboard(dice(copies.size() + 1), now);
      } else if (what >= 4 && what <= 6 && !copies.empty()) {
        const uint64_t copy = 1 + dice(copies.size());
        const auto item = static_cast<uint32_t>(dice(copies[copy].size()));
        const std::string id = id_of(copy, item) + (is_dir(copy, item) ? "/x" + std::to_string(dice(3)) : "");
        waiting.insert(id);
        b.Ask(id, now);
        if (is_dir(copy, item) && !dice(3)) b.AskTree(id_of(copy, item), now);
      } else if (what == 7 && !waiting.empty()) {
        const std::string id = *std::next(waiting.begin(), static_cast<long>(dice(waiting.size())));
        waiting.erase(id);
        b.Cancel(id, now);
      } else if (what >= 8 && what <= 9 && !runs.empty()) {
        const size_t k = dice(runs.size());
        const Run r = runs[k];
        const size_t outcome = dice(4);
        if (outcome == 0) {  // a file of it, and the fetch goes on
          const std::string path = is_dir(r.copy, r.item) ? "x" + std::to_string(dice(3)) : "";
          b.FileStarted(r.copy, r.item, path, "/staged", 0);
          b.FileProgress(r.copy, r.item, path, 3);
          if (dice(2)) b.FileReady(r.copy, r.item, path, "/staged", 9);
        } else {
          runs.erase(runs.begin() + static_cast<long>(k));
          if (outcome == 1)
            b.ItemDone(r.copy, r.item, "error", now);
          else
            finish(r);
        }
      } else if (what == 10 && !dice(8)) {
        b.NobodyWaits();  // the extension's process has gone
        waiting.clear();
      }
      settle();
      if (dice(3)) work(s);
      if (now >= b.NextCheck()) b.Check(now);
      settle();
      for (const auto& [copy, items] : copies) {
        for (uint32_t i = 0; i < items.size(); ++i) {
          const S state = b.StateOf(copy, i);
          const bool run =
              std::any_of(runs.begin(), runs.end(), [&](const Run& r) { return r.copy == copy && r.item == i; });
          ASSERT_EQ(state == S::kFetching || state == S::kStopping, run) << PasteStateName(state) << ", step " << step;
        }
      }
      ASSERT_LE(now, b.NextCheck()) << "a time that has passed, step " << step;
    }

    // The sessions come back, all work is done, time passes: nobody waits and nothing is left.
    for (int s = 0; s < 3; ++s) {
      if (!up[s]) b.Connected(&sessions[s], peers[s], now);
      up[s] = true;
    }
    for (int k = 0; k < 50; ++k) {
      for (int s = 0; s < 3; ++s) work(s);
      for (const Run& r : std::exchange(runs, {})) finish(r);
      settle();
    }
    EXPECT_TRUE(waiting.empty()) << *waiting.begin() << " still waits";
    b.OnClipboard(0, now);
    for (int k = 0; k < 5; ++k) b.Check(now += 1000);
    EXPECT_EQ(b.NextCheck(), std::numeric_limits<double>::infinity());
    EXPECT_EQ(told.gone.size(), copies.size());
  }
}
