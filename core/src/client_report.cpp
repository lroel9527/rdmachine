#include "rdmachine/client_report.h"

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>

#include <nlohmann/json.hpp>

namespace rdm {
namespace {

using nlohmann::json;

// A number as sent: a tenth is as fine as any of them needs, and a report of
// a minute stays a few hundred bytes.
double Tenth(double v) { return std::round(v * 10) / 10; }

void Read(const json& j, const char* key, double* out) {
  // (NaN and infinity are no JSON; a time is not negative)
  if (auto it = j.find(key); it != j.end() && it->is_number()) *out = std::max(0.0, it->get<double>());
}
void ReadSigned(const json& j, const char* key, double* out) {
  if (auto it = j.find(key); it != j.end() && it->is_number()) *out = std::clamp(it->get<double>(), -1e6, 1e6);
}
void Read(const json& j, const char* key, uint64_t* out) {
  if (auto it = j.find(key); it != j.end() && it->is_number_unsigned()) *out = it->get<uint64_t>();
}
void Read(const json& j, const char* key, int64_t* out) {
  if (auto it = j.find(key); it != j.end() && it->is_number_integer()) *out = std::max<int64_t>(0, it->get<int64_t>());
}
void Read(const json& j, const char* key, int32_t* out) {
  int64_t v = 0;
  Read(j, key, &v);
  *out = static_cast<int32_t>(std::min<int64_t>(v, 1'000'000));
}
void Read(const json& j, const char* key, std::string* out) {
  if (auto it = j.find(key); it != j.end() && it->is_string()) *out = PlainWord(it->get<std::string>());
}
void Read(const json& j, const char* key, bool* out) {
  if (auto it = j.find(key); it != j.end() && it->is_boolean()) *out = it->get<bool>();
}

[[gnu::format(printf, 2, 3)]] void Add(std::string& line, const char* format, ...) {
  char buf[200];
  va_list args;
  va_start(args, format);
  std::vsnprintf(buf, sizeof buf, format, args);
  va_end(args);
  line += buf;
}

unsigned long long N(uint64_t v) { return v; }

}  // namespace

std::string PlainWord(const std::string& s) {
  std::string out = s.substr(0, 32);
  for (char& c : out) {
    const bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
    if (!plain) c = '?';
  }
  return out;
}

std::string EncodeClientReport(const ClientReport& r) {
  json j = json::object();
  if (r.who) {
    json& w = j["who"] = {{"version", r.who->version}, {"build", r.who->build},   {"system", r.who->system},
                          {"width", r.who->width},     {"height", r.who->height}, {"scale", Tenth(r.who->scale)},
                          {"full_screen", r.who->full_screen}};
    if (!r.who->lost.empty()) {
      w["lost"] = r.who->lost;
      w["away_s"] = Tenth(r.who->away_s);
    }
  }
  if (r.seen) {
    const ClientReport::Seen& s = *r.seen;
    j["seen"] = {{"seconds", Tenth(s.seconds)},
                 {"came", s.came},
                 {"shown", s.shown},
                 {"late", Tenth(s.late)},
                 {"latest", Tenth(s.latest)},
                 {"enlarging", Tenth(s.enlarging)},
                 {"answers", s.answers},
                 {"answer", Tenth(s.answer)},
                 {"slowest", Tenth(s.slowest)},
                 {"silences", s.silences},
                 {"silent_s", Tenth(s.silent_s)},
                 {"decode_errors", s.decode_errors},
                 {"keyframes", s.keyframes}};
  }
  if (r.microphone) {
    const ClientReport::Microphone& m = *r.microphone;
    json& o = j["microphone"] = {{"seconds", Tenth(m.seconds)},   {"packets", m.packets},          {"start_ms", Tenth(m.start_ms)},
                                 {"cancel_ms", Tenth(m.cancel_ms)}, {"first_db", Tenth(m.first_db)}, {"after_db", Tenth(m.after_db)}};
    if (!m.problem.empty()) o["problem"] = m.problem;
  }
  return j.dump();
}

std::optional<ClientReport> DecodeClientReport(const std::string& payload) {
  const json j = json::parse(payload, nullptr, /*allow_exceptions=*/false);
  if (!j.is_object()) return std::nullopt;
  ClientReport r;
  if (auto it = j.find("who"); it != j.end() && it->is_object()) {
    ClientReport::Who& w = r.who.emplace();
    Read(*it, "version", &w.version);
    Read(*it, "build", &w.build);
    Read(*it, "system", &w.system);
    Read(*it, "width", &w.width);
    Read(*it, "height", &w.height);
    Read(*it, "scale", &w.scale);
    Read(*it, "full_screen", &w.full_screen);
    Read(*it, "lost", &w.lost);
    Read(*it, "away_s", &w.away_s);
  }
  if (auto it = j.find("seen"); it != j.end() && it->is_object()) {
    ClientReport::Seen& s = r.seen.emplace();
    Read(*it, "seconds", &s.seconds);
    Read(*it, "came", &s.came);
    Read(*it, "shown", &s.shown);
    Read(*it, "late", &s.late);
    Read(*it, "latest", &s.latest);
    Read(*it, "enlarging", &s.enlarging);
    Read(*it, "answers", &s.answers);
    Read(*it, "answer", &s.answer);
    Read(*it, "slowest", &s.slowest);
    Read(*it, "silences", &s.silences);
    Read(*it, "silent_s", &s.silent_s);
    Read(*it, "decode_errors", &s.decode_errors);
    Read(*it, "keyframes", &s.keyframes);
  }
  if (auto it = j.find("microphone"); it != j.end() && it->is_object()) {
    ClientReport::Microphone& m = r.microphone.emplace();
    Read(*it, "seconds", &m.seconds);
    Read(*it, "packets", &m.packets);
    ReadSigned(*it, "start_ms", &m.start_ms);
    ReadSigned(*it, "cancel_ms", &m.cancel_ms);
    ReadSigned(*it, "first_db", &m.first_db);
    ReadSigned(*it, "after_db", &m.after_db);
    Read(*it, "problem", &m.problem);
  }
  if (!r.who && !r.seen && !r.microphone) return std::nullopt;
  return r;
}

std::string DescribeClientReport(const ClientReport& r) {
  std::string line;
  if (r.who) {
    const ClientReport::Who& w = *r.who;
    Add(line, "RDMachine %s", w.version.c_str());
    if (w.build > 0) Add(line, " (%lld)", static_cast<long long>(w.build));
    if (!w.system.empty()) Add(line, ", macOS %s", w.system.c_str());
    Add(line, ", window %dx%d at %.3gx%s", w.width, w.height, w.scale, w.full_screen ? ", full screen" : "");
    if (!w.lost.empty()) Add(line, "; back %.0f s after %s", w.away_s, w.lost.c_str());
  }
  if (r.seen) {
    const ClientReport::Seen& s = *r.seen;
    if (!line.empty()) line += "; ";
    Add(line, "%.0f s: %llu pictures came, %llu shown", s.seconds, N(s.came), N(s.shown));
    if (s.shown > 0) Add(line, " %.0f ms after coming (at most %.0f)", s.late, s.latest);
    if (s.enlarging > 0) Add(line, ", enlarged in at most %.1f ms", s.enlarging);
    if (s.answers > 0) Add(line, "; %llu inputs answered after %.0f ms (at most %.0f)", N(s.answers), s.answer, s.slowest);
    if (s.silences > 0) Add(line, "; server not heard %llu times, %.0f s at most", N(s.silences), s.silent_s);
    if (s.decode_errors > 0) Add(line, "; %llu pictures not decoded", N(s.decode_errors));
    if (s.keyframes > 0) Add(line, "; %llu keyframes asked for", N(s.keyframes));
  }
  if (r.microphone) {
    const ClientReport::Microphone& m = *r.microphone;
    if (!line.empty()) line += "; ";
    Add(line, "its microphone was open for %.0f s", m.seconds);
    if (!m.problem.empty()) Add(line, " (%s)", m.problem.c_str());
    if (m.start_ms < 0) line += " and gave no sound";
    else {
      Add(line, ": first sound after %.0f ms, %.0f dBFS in the first 5 s", m.start_ms, m.first_db);
      if (m.after_db > -120) Add(line, ", %.0f after", m.after_db);  // (it was open for longer than that)
      Add(line, ", %llu packets", N(m.packets));
    }
    if (m.cancel_ms >= 0) Add(line, ", echo cancelled since %.0f ms", m.cancel_ms);
    else if (m.start_ms >= 0) line += ", echo not cancelled";
  }
  return line;
}

}  // namespace rdm
