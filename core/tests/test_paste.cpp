// Whole pastes between two Macs, with a stand-in for Finder and one for the path between them.
#include <gtest/gtest.h>
#include <sys/stat.h>

#include <chrono>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <map>
#include <sstream>

#include "fake_clipboard.h"
#include "rdmachine/clipboard_sync.h"
#include "rdmachine/clipboard_wire.h"
#include "rdmachine/paste_book.h"

using namespace rdm;

namespace {

// Bytes that do not compress (splitmix64).
std::string Noise(size_t n, uint64_t x) {
  std::string s(n, '\0');
  for (size_t i = 0; i < n; i += 8) {
    uint64_t z = (x += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    z ^= z >> 31;
    for (size_t k = 0; k < 8 && i + k < n; ++k) s[i + k] = static_cast<char>(z >> (8 * k));
  }
  return s;
}

struct TempDir {
  TempDir() {
    char tmpl[] = "/tmp/rdm-paste-XXXXXX";
    path = mkdtemp(tmpl);
  }
  ~TempDir() { std::system(("rm -rf '" + path + "'").c_str()); }
  std::string path;
};

bool There(const std::string&) { return true; }

// Every round moves the clock on 10 ms.
uint64_t g_now_us = 1'000'000;
double Now() { return static_cast<double>(g_now_us) / 1e6; }

// The pasting Mac, as file_target_mac.mm: a book, and what the system was given.
struct Pasting : FileTarget, PasteBook::Outlet {
  void SetRequester(FileRequester* r) override { book.Connected(r, "", Now()); }
  void DropRequester(FileRequester* r) override { book.Gone(r, Now()); }
  std::vector<PasteWork> TakeWork(FileRequester* r) override { return book.TakeWork(r); }
  std::optional<std::vector<std::string>> Publish(uint64_t a, const std::vector<FileEntry>& entries,
                                                  const std::atomic<bool>&) override {
    if (!book.IdOf(a)) {
      announce = a;
      copy = "c" + std::to_string(++copies);
      items = entries;
      book.Add(copy, a, "", entries, Now());
    }
    std::vector<std::string> paths;
    for (const auto& e : entries) paths.push_back("/RDMachine/" + *book.IdOf(a) + "/" + e.path);
    return paths;
  }
  void OnClipboard(uint64_t a) override { book.OnClipboard(a, Now()); }
  bool Offered(uint64_t a) override {
    const auto until = book.Offered();
    auto it = until.find(a);
    return it != until.end() && Now() < it->second;
  }
  void OnNamesPasted(size_t many) override { too_many = many; }
  void OnList(uint64_t a, uint32_t i, const std::vector<FileEntry>&, const std::string& error) override {
    if (error.empty())
      book.TreeHere(a, i, 0);
    else
      book.TreeError(a, i, error);
  }
  void OnFileStarted(uint64_t a, uint32_t i, const FileEntry& e, const std::string& local) override {
    book.FileStarted(a, i, e.path, local, e.offset);
  }
  void OnProgress(uint64_t a, uint32_t i, const std::string& path, uint64_t bytes) override {
    book.FileProgress(a, i, path, bytes);
  }
  void OnFileReady(uint64_t a, uint32_t i, const FileEntry& e, const std::string& local) override {
    if (e.kind == FileKind::kFile) book.FileReady(a, i, e.path, local, e.size);
  }
  void OnItemDone(uint64_t a, uint32_t i, const std::string& error) override { book.ItemDone(a, i, error, Now()); }

  bool FileHere(const std::string& id, const std::string& path) override {
    here[id] = path;
    return true;
  }
  void FileGrowing(const std::string&, const std::string&, uint64_t) override {}
  void FileProgress(const std::string&, uint64_t) override {}
  void FileFailed(const std::string& id, const std::string& why) override { failed[id] = why; }
  void TreeFailed(const std::string&, const std::string&) override {}
  void CopyGone(const std::string&, uint64_t a) override { RemoveStagedCopy(staging, a); }

  std::string staging;
  PasteBook book{this};
  int copies = 0;
  uint64_t announce = 0;  // the last copy,
  std::string copy;       // what it is called here
  std::vector<FileEntry> items;
  std::map<std::string, std::string> here, failed;
  std::optional<size_t> too_many;
};

// `a` copies, `b` pastes. What outlives a connection stays (clipboards, book); each side's ClipboardSync is made
// anew for every connection. A message takes `far` rounds, and `room` bytes a round leave a's bulk channel.
struct Macs {
  struct Message {
    int at;
    uint32_t type;
    std::string payload;
  };
  Macs() { target->staging = staging.path; }

  void Connect() {
    ClipboardSync::Options oa, ob;
    oa.hello_wait_ms = ob.hello_wait_ms = 0;
    oa.clock = ob.clock = [] { return g_now_us; };
    ob.file_target = target;
    ob.file_staging_dir = staging.path;
    oa.send_bulk = [this](uint32_t type, std::string_view p) {
      if (!a_up) return false;
      bulk.push_back({0, type, std::string(p)});
      bulk_bytes += static_cast<int64_t>(p.size());
      return true;
    };
    oa.bulk_queued = [this] { return bulk_bytes; };
    a = std::make_unique<ClipboardSync>(
        ca, [this](uint32_t type, std::string_view p) { return a_up && Send(to_b, type, p, a_version); }, oa);
    b = std::make_unique<ClipboardSync>(
        cb, [this](uint32_t type, std::string_view p) { return b_up && Send(to_a, type, p, b_version); }, ob);
    a->Begin();
    b->Begin();
  }
  // What is on its way is lost.
  void Drop() {
    b.reset();
    a.reset();
    to_a.clear();
    to_b.clear();
    bulk.clear();
    bulk_bytes = 0;
  }
  void Reconnect(double after_seconds) {
    Drop();
    g_now_us += static_cast<uint64_t>(after_seconds * 1e6);
    if (Now() >= target->book.NextCheck()) target->book.Check(Now());
    Connect();
    Run(10);
  }

  void Round() {
    ++round;
    g_now_us += 10'000;
    for (int64_t left = room; left > 0 && !bulk.empty();) {
      Message m = std::move(bulk.front());
      bulk.pop_front();
      left -= static_cast<int64_t>(m.payload.size());
      bulk_bytes -= static_cast<int64_t>(m.payload.size());
      if (m.type == kFileDataMessageType || m.type == kFileZDataMessageType) file_bytes += m.payload.size();
      m.at = round + far;
      to_b.push_back(std::move(m));
    }
    Deliver(to_b, *b);
    Deliver(to_a, *a);
    a->PollOnce();
    b->PollOnce();
    if (Now() >= target->book.NextCheck()) target->book.Check(Now());
  }
  void Run(int rounds) {
    for (int i = 0; i < rounds; ++i) Round();
  }

  std::string File(const std::string& name, const std::string& data) {
    const std::string path = source.path + "/" + name;
    std::ofstream(path, std::ios::binary) << data;
    return path;
  }
  std::vector<std::string> Files(int n, size_t bytes, const std::string& prefix = "f") {
    std::vector<std::string> paths;
    for (int i = 0; i < n; ++i)
      paths.push_back(File(prefix + std::to_string(i), Noise(bytes, static_cast<uint64_t>(i))));
    return paths;
  }
  void Copy(std::vector<std::string> paths) {
    ClipboardContent c = ClipboardContent::Text("names");
    c.files = std::move(paths);
    ca->CopyContent(c);
    Run(5 + far);
  }
  // Finder asks for a file of the last copy.
  void Ask(const std::string& file) { target->book.Ask(target->copy + "/" + file, Now()); }
  // Finder copies the last copy's files, one after the other: the rounds it took, -1 if it failed.
  int Paste(int limit = 5000) {
    const int from = round;
    for (size_t i = 0; i < target->items.size(); ++i) {
      const std::string id = target->copy + "/" + std::to_string(i);
      target->here.erase(id);
      target->book.Ask(id, Now());
      while (!target->here.count(id)) {
        if (target->failed.count(id) || round - from > limit) return -1;
        Round();
      }
    }
    return round - from;
  }
  std::string Pasted(const std::string& id) {
    if (!target->here.count(id)) return "(not here)";
    std::ifstream f(target->here[id], std::ios::binary);
    std::stringstream s;
    s << f.rdbuf();
    return s.str();
  }
  // How much of a file has been written on the pasting side so far.
  uint64_t Staged(const std::string& file) const {
    struct stat st;
    const std::string path = staging.path + "/" + std::to_string(target->announce) + "/0/" + file;
    return stat(path.c_str(), &st) == 0 ? static_cast<uint64_t>(st.st_size) : 0;
  }
  void RunUntilStaged(const std::string& file, uint64_t bytes) {
    for (int i = 0; i < 5000 && Staged(file) < bytes; ++i) Round();
    ASSERT_GE(Staged(file), bytes);
  }
  std::optional<std::string> PasteText(const std::shared_ptr<FakeClipboard>& at) {
    auto p = at->promise();
    return p ? p->FetchFormat(std::string(kMimeText), [&] { Round(); }, 2000) : std::nullopt;
  }

  std::shared_ptr<FakeClipboard> ca = std::make_shared<FakeClipboard>(), cb = std::make_shared<FakeClipboard>();
  std::shared_ptr<Pasting> target = std::make_shared<Pasting>();
  TempDir staging, source;
  std::unique_ptr<ClipboardSync> a, b;
  bool a_up = true, b_up = true;     // whether that side's messages are taken
  int a_version = 0, b_version = 0;  // what it says it speaks, if not the newest
  int far = 0;
  int64_t room = 1 << 20;
  std::deque<Message> to_a, to_b, bulk;
  std::vector<Message> sent;  // by both, but for the bulk channel
  int64_t bulk_bytes = 0;
  uint64_t file_bytes = 0;  // that crossed
  int round = 0;

 private:
  bool Send(std::deque<Message>& to, uint32_t type, std::string_view p, int version) {
    std::string payload(p);
    if (type == kClipboardHelloMessageType && version) payload = "{\"version\":" + std::to_string(version) + "}";
    to.push_back({round + far, type, payload});
    sent.push_back(to.back());
    return true;
  }
  void Deliver(std::deque<Message>& q, ClipboardSync& to) {
    while (!q.empty() && q.front().at <= round) {
      to.OnMessage(q.front().type, reinterpret_cast<const uint8_t*>(q.front().payload.data()),
                   q.front().payload.size());
      q.pop_front();
    }
  }
};

}  // namespace

TEST(Paste, AFileCopiedAgainAfterItChangedIsTheNewOne) {
  Macs m;
  m.Connect();
  const std::string path = m.File("x.txt", "old");
  m.Copy({path});
  ASSERT_GE(m.Paste(), 0);
  EXPECT_EQ(m.Pasted("c1/0"), "old");
  m.File("x.txt", "the new version");
  m.Copy({path});
  ASSERT_GE(m.Paste(), 0);
  EXPECT_EQ(m.Pasted("c2/0"), "the new version");
}

// ---- many files ---------------------------------------------------------------------

TEST(Paste, FifteenHundredFilesAreAllOffered) {
  Macs m;
  m.Connect();
  m.Copy(m.Files(1500, 1));
  EXPECT_EQ(m.target->items.size(), 1500u);
  EXPECT_EQ(m.cb->promise()->files().count, 1500u);
  for (const auto& x : m.sent) EXPECT_LT(x.payload.size(), 64u * 1024);
}

TEST(Paste, TenThousandFilesAreListedOnlyWhenPasted) {
  Macs m;
  m.Connect();
  m.Run(5);
  m.sent.clear();
  m.Copy(m.Files(10'000, 1, "a name that is long and says little " + std::string(40, 'x')));
  size_t announced = 0;
  for (const auto& x : m.sent) announced += x.payload.size();
  const auto p = m.cb->promise();
  // (Names as alike as these pack well; the list is asked for all the same if it would not.)
  EXPECT_LT(announced, 65u * 1024);
  ASSERT_EQ(p->files().count, 10'000u);
  EXPECT_TRUE(p->FilePath(9999, There, [&] { m.Round(); }));
  ASSERT_EQ(m.target->items.size(), 10'000u);
}

TEST(Paste, MoreThanTenThousandAreNotOfferedAndTheUserIsTold) {
  Macs m;
  m.Connect();
  m.Copy(std::vector<std::string>(10'001, m.File("x", "x")));
  const auto p = m.cb->promise();
  ASSERT_TRUE(p);
  EXPECT_EQ(p->files().count, 0u);
  EXPECT_FALSE(m.target->too_many);  // not before somebody pastes
  EXPECT_EQ(m.PasteText(m.cb), "names");
  EXPECT_EQ(m.target->too_many, 10'001u);
}

TEST(Paste, AnOlderPeerIsOfferedAsManyAsItTakesOrNone) {
  Macs m;
  m.b_version = 5;
  m.Connect();
  auto files = m.Files(1001, 1);
  m.Copy(files);
  EXPECT_TRUE(m.target->items.empty());
  EXPECT_EQ(m.cb->promise()->formats(), std::vector<std::string>{std::string(kMimeText)});
  files.pop_back();
  m.Copy(files);
  EXPECT_EQ(m.target->items.size(), 1000u);
  for (const auto& x : m.sent) EXPECT_NE(x.type, kClipboardPackedMessageType);
}

TEST(Paste, AHundredSmallFilesDoNotTakeARoundTripEach) {
  Macs m;
  m.far = 10;  // 200 ms there and back
  m.Connect();
  m.Run(30);
  m.Copy(m.Files(100, 10'000));
  const int rounds = m.Paste();
  EXPECT_GT(rounds, 0);
  EXPECT_LE(rounds, 5 * 2 * m.far);
  for (int i = 0; i < 100; ++i) {
    ASSERT_EQ(m.Pasted("c1/" + std::to_string(i)), Noise(10'000, static_cast<uint64_t>(i)));
  }
}

// ---- cancelled ------------------------------------------------------------------------

TEST(Paste, AfterACancelNothingMoreLeavesAndTheNextPasteStartsAtOnce) {
  Macs m;
  m.room = 200'000;
  m.Connect();
  const std::string big = Noise(20'000'000, 1);
  m.Copy({m.File("big.bin", big), m.File("small.txt", "small")});
  m.Ask("0");
  m.RunUntilStaged("big.bin", 3'000'000);
  m.target->book.Cancel("c1/0", Now());
  m.Run(5);
  const uint64_t then = m.file_bytes;
  m.Run(300);
  EXPECT_EQ(m.file_bytes, then);
  EXPECT_LT(then, 6'000'000u);
  m.Ask("1");
  m.Run(10);
  EXPECT_EQ(m.Pasted("c1/1"), "small");
  // Pasted after all: it goes on where it was stopped.
  m.Ask("0");
  m.Run(300);
  EXPECT_TRUE(m.Pasted("c1/0") == big);
  EXPECT_LT(m.file_bytes, big.size() + 1'500'000);
}

TEST(Paste, WhatIsCancelledDuringADropIsNotAskedForAfterIt) {
  Macs m;
  m.room = 200'000;
  m.Connect();
  m.Copy({m.File("big.bin", Noise(9'000'000, 1))});
  m.Ask("0");
  m.RunUntilStaged("big.bin", 2'000'000);
  m.Drop();
  m.target->book.Cancel("c1/0", Now());
  m.file_bytes = 0;
  m.Connect();
  m.Run(200);
  EXPECT_EQ(m.file_bytes, 0u);
}

// ---- the connection drops ----------------------------------------------------------------

TEST(Paste, APasteCutShortGoesOnWhicheverSideIsUpFirst) {
  for (int late = 0; late < 3; ++late) {
    SCOPED_TRACE(late == 0 ? "both at once" : late == 1 ? "the copying side is late" : "the pasting side is late");
    Macs m;
    m.room = 200'000;
    m.Connect();
    const std::string big = Noise(9'000'000, 1);
    m.Copy({m.File("big.bin", big)});
    m.Ask("0");
    m.RunUntilStaged("big.bin", 4'000'000);
    m.file_bytes = 0;
    m.a_up = late != 1;
    m.b_up = late != 2;
    m.Reconnect(119);
    m.Run(30);
    m.a_up = m.b_up = true;
    m.Run(300);
    EXPECT_TRUE(m.target->failed.empty());
    EXPECT_TRUE(m.Pasted("c1/0") == big);
    EXPECT_LT(m.file_bytes, 5'600'000u);
  }
}

TEST(Paste, ASecondDropBeforeAnythingCameLosesNothing) {
  Macs m;
  m.room = 200'000;
  m.Connect();
  const std::string big = Noise(9'000'000, 1);
  m.Copy({m.File("big.bin", big)});
  m.Ask("0");
  m.RunUntilStaged("big.bin", 6'000'000);
  m.Drop();
  m.Connect();
  m.b->PollOnce();  // asks, and hears nothing
  m.Drop();
  m.file_bytes = 0;
  m.Connect();
  m.Run(200);
  EXPECT_TRUE(m.Pasted("c1/0") == big);
  EXPECT_LT(m.file_bytes, 4'000'000u);
}

TEST(Paste, AFileThatChangedDuringTheOutageIsOneVersionOrTheOther) {
  Macs m;
  m.room = 200'000;
  mkdir((m.source.path + "/f").c_str(), 0755);
  const std::string before = Noise(1'000'000, 1), after = Noise(300'000, 2);
  m.File("f/a.bin", before);
  m.File("f/b.bin", Noise(9'000'000, 3));
  m.Connect();
  m.Copy({m.source.path + "/f"});
  m.Ask("0/b.bin");
  m.RunUntilStaged("f/b.bin", 2'000'000);
  m.Drop();
  m.File("f/a.bin", after);
  m.Connect();
  m.Run(400);
  m.Ask("0/a.bin");
  EXPECT_TRUE(m.Pasted("c1/0/a.bin") == before || m.Pasted("c1/0/a.bin") == after);
  EXPECT_EQ(m.target->here.count("c1/0/b.bin"), 1u);
}

TEST(Paste, WhatWasCopiedBeforeADropCanBePastedAfterIt) {
  Macs m;
  m.Connect();
  m.Copy({m.File("x.txt", "hello")});
  const auto before = m.cb->promise();
  ASSERT_TRUE(before);
  m.Drop();
  // While the connection is down text gives nothing, at once. Files may still come (the copy window waits then, not
  // Finder), and after the time a session has to come back they give nothing either, at once.
  const auto t0 = std::chrono::steady_clock::now();
  EXPECT_FALSE(before->FetchFormat(std::string(kMimeText), nullptr));
  EXPECT_TRUE(before->FilePath(0, There, nullptr));
  m.Reconnect(600);
  EXPECT_LT(std::chrono::steady_clock::now() - t0, std::chrono::seconds(2));
  EXPECT_EQ(m.PasteText(m.cb), "names");
  EXPECT_TRUE(m.cb->promise()->FilePath(0, There, nullptr));
  ASSERT_GE(m.Paste(), 0);
  EXPECT_EQ(m.Pasted("c1/0"), "hello");
}

TEST(Paste, AVoidPromiseKeepsNobodyWaiting) {
  Macs m;
  m.Connect();
  m.Copy(m.Files(20, 1));
  const auto p = m.cb->promise();
  m.Drop();
  g_now_us += 151'000'000;
  const auto t0 = std::chrono::steady_clock::now();
  EXPECT_FALSE(p->FetchFormat(std::string(kMimeText), nullptr));
  for (size_t i = 0; i < 20; ++i) EXPECT_FALSE(p->FilePath(i, [](const std::string&) { return false; }, nullptr));
  EXPECT_LT(std::chrono::steady_clock::now() - t0, std::chrono::seconds(1));
}

TEST(Paste, FilesThatDoNotAppearAreWaitedForOnceNotEach) {
  Macs m;
  m.Connect();
  m.Copy(m.Files(20, 1));
  const auto p = m.cb->promise();
  const auto t0 = std::chrono::steady_clock::now();
  for (size_t i = 0; i < 20; ++i) EXPECT_FALSE(p->FilePath(i, [](const std::string&) { return false; }, nullptr, 200));
  EXPECT_LT(std::chrono::steady_clock::now() - t0, std::chrono::seconds(1));
}

TEST(Paste, ACopyTheDropSwallowedIsAnnouncedAfterIt) {
  Macs m;
  m.far = 5;
  m.Connect();
  m.Run(30);
  m.ca->Copy("first");
  m.Run(30);
  m.ca->Copy("copied as the connection dropped");
  m.Run(3);  // announced, and not there yet
  m.Reconnect(60);
  m.Run(30);
  EXPECT_EQ(m.PasteText(m.cb), "copied as the connection dropped");
}

TEST(Paste, WhatIsCopiedDuringAnOutageIsAnnouncedAfterIt) {
  Macs m;
  m.Connect();
  m.ca->Copy("before");
  m.Run(5);
  m.Drop();
  m.ca->Copy("during");
  m.Reconnect(100);
  EXPECT_EQ(m.PasteText(m.cb), "during");
  // From the pasting side as well: its own copy is not overwritten by the older one.
  m.Drop();
  m.cb->Copy("mine");
  m.Reconnect(100);
  EXPECT_EQ(m.cb->text(), "mine");
  EXPECT_EQ(m.PasteText(m.ca), "mine");
}

TEST(Paste, LongAfterADropOnlyWhatWasAnnouncedBeforeIsKept) {
  Macs m;
  m.Connect();
  m.ca->Copy("before");
  m.Run(5);
  ASSERT_TRUE(m.cb->promise());
  m.Drop();
  m.ca->Copy("copied when nobody was connected");
  m.Reconnect(600);
  EXPECT_FALSE(m.cb->promise());  // what it held is not what is on the other clipboard now
  EXPECT_TRUE(m.cb->content().empty());
}

TEST(Paste, AfterTheOtherProgramWasStartedAnewTheClipboardKeepsWhatItHas) {
  Macs m;
  m.Connect();
  m.ca->Copy("pasted once");
  m.Run(5);
  EXPECT_EQ(m.PasteText(m.cb), "pasted once");
  const auto p = m.cb->promise();
  m.Drop();
  m.ca = std::make_shared<FakeClipboard>();  // it remembers nothing of what it said
  m.Connect();
  m.Run(10);
  EXPECT_EQ(m.cb->promise(), p);
}

TEST(Paste, CopiesThatCrossedCanBothBePasted) {
  Macs m;
  m.Connect();
  m.Run(5);
  m.ca->Copy("from a");
  m.cb->Copy("from b");
  m.Run(5);
  EXPECT_EQ(m.PasteText(m.cb), "from a");
  EXPECT_EQ(m.PasteText(m.ca), "from b");
}

// ---- the bulk channel ----------------------------------------------------------------------

TEST(Paste, APictureOvertakesAFileAndShortTextOvertakesBoth) {
  Macs m;
  m.room = 100'000;
  m.Connect();
  m.Copy({m.File("big.bin", Noise(30'000'000, 1))});
  m.Ask("0");
  m.Run(20);
  ClipboardContent c;
  c.formats = {{std::string(kMimePng), Noise(3'000'000, 5)}, {std::string(kMimeText), "short"}};
  m.ca->CopyContent(c);
  m.Run(5);
  int from = m.round;
  EXPECT_EQ(m.PasteText(m.cb), "short");
  EXPECT_LE(m.round - from, 5);
  from = m.round;
  const auto png = m.cb->promise()->FetchFormat(std::string(kMimePng), [&] { m.Round(); }, 5000);
  EXPECT_TRUE(png == c.formats[0].data);
  EXPECT_LE(m.round - from, 55);  // the path alone needs 30
}
