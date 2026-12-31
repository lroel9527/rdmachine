#include <gtest/gtest.h>

#include "rdmachine/client_report.h"

using rdm::ClientReport;

namespace {

ClientReport Start() {
  ClientReport r;
  r.who = ClientReport::Who{.version = "7.6.2", .build = 218, .system = "27.3", .width = 1408, .height = 880, .scale = 2};
  return r;
}
ClientReport Minute() {
  ClientReport r;
  r.seen = ClientReport::Seen{.seconds = 60, .came = 512, .shown = 498, .late = 4.2, .latest = 31};
  return r;
}

}  // namespace

TEST(ClientReport, RoundTrip) {
  ClientReport r = Start();
  r.who->full_screen = true;
  r.who->lost = "connection_lost";
  r.who->away_s = 14.2;
  r.seen = ClientReport::Seen{.seconds = 60.1, .came = 512, .shown = 498, .late = 4.2, .latest = 31, .enlarging = 1.2,
                              .answers = 37, .answer = 230.5, .slowest = 410, .silences = 2, .silent_s = 6.5,
                              .decode_errors = 1, .keyframes = 3};
  EXPECT_EQ(rdm::DecodeClientReport(rdm::EncodeClientReport(r)), r);
  EXPECT_EQ(rdm::DecodeClientReport(rdm::EncodeClientReport(Start())), Start());
  EXPECT_EQ(rdm::DecodeClientReport(rdm::EncodeClientReport(Minute())), Minute());
  EXPECT_EQ(rdm::kClientReportMessageType, 0x10018u);
  EXPECT_LT(rdm::EncodeClientReport(Minute()).size(), 300u);  // it costs next to nothing
}

TEST(ClientReport, TheLinesOfTheLog) {
  ClientReport r = Start();
  EXPECT_EQ(rdm::DescribeClientReport(r), "RDMachine 7.6.2 (218), macOS 27.3, window 1408x880 at 2x");
  r.who->full_screen = true;
  r.who->lost = "connection_lost";
  r.who->away_s = 14.2;
  EXPECT_EQ(rdm::DescribeClientReport(r),
            "RDMachine 7.6.2 (218), macOS 27.3, window 1408x880 at 2x, full screen; back 14 s after connection_lost");
  r = Minute();
  EXPECT_EQ(rdm::DescribeClientReport(r), "60 s: 512 pictures came, 498 shown 4 ms after coming (at most 31)");
  r.seen->enlarging = 1.24;
  r.seen->answers = 37;
  r.seen->answer = 230;
  r.seen->slowest = 410;
  r.seen->silences = 2;
  r.seen->silent_s = 6.4;
  r.seen->decode_errors = 1;
  r.seen->keyframes = 3;
  EXPECT_EQ(rdm::DescribeClientReport(r),
            "60 s: 512 pictures came, 498 shown 4 ms after coming (at most 31), enlarged in at most 1.2 ms; "
            "37 inputs answered after 230 ms (at most 410); server not heard 2 times, 6 s at most; "
            "1 pictures not decoded; 3 keyframes asked for");
}

TEST(ClientReport, TheMicrophone) {
  ClientReport r;
  r.microphone = ClientReport::Microphone{.seconds = 35.2, .packets = 1700, .start_ms = 310, .cancel_ms = 3200, .first_db = -31.5, .after_db = -28, .problem = ""};
  EXPECT_EQ(rdm::DecodeClientReport(rdm::EncodeClientReport(r)), r);
  EXPECT_EQ(rdm::DescribeClientReport(r), "its microphone was open for 35 s: first sound after 310 ms, -32 dBFS in the first 5 s, -28 after, "
                                     "1700 packets, echo cancelled since 3200 ms");
  r.microphone->after_db = -120;
  r.microphone->cancel_ms = -1;
  EXPECT_EQ(rdm::DescribeClientReport(r), "its microphone was open for 35 s: first sound after 310 ms, -32 dBFS in the first 5 s, "
                                          "1700 packets, echo not cancelled");
  r.microphone = ClientReport::Microphone{.seconds = 2, .problem = "no_device"};
  EXPECT_EQ(rdm::DecodeClientReport(rdm::EncodeClientReport(r)), r);
  EXPECT_EQ(rdm::DescribeClientReport(r), "its microphone was open for 2 s (no_device) and gave no sound");
}

TEST(ClientReport, WhatIsNotUnderstoodIsNoReport) {
  for (const char* odd : {"", "not json", "[1]", "{}", R"({"who":"me"})", R"({"seen":7,"later":1})"}) {
    EXPECT_FALSE(rdm::DecodeClientReport(odd)) << odd;
  }
  // Fields of another type, and below zero, are as if they were not there.
  const auto r = rdm::DecodeClientReport(R"({"seen":{"seconds":-3,"came":"many","shown":-1,"late":4,"new":true}})");
  ASSERT_TRUE(r && r->seen);
  EXPECT_EQ(*r->seen, (ClientReport::Seen{.late = 4}));
}

TEST(ClientReport, WhatAClientSendsMakesNoLineOfItsOwn) {
  // The words in it are versions and reasons: short, and of plain letters.
  const auto r = rdm::DecodeClientReport(
      R"({"who":{"version":"7.6.2\n12:00:00 session ended","system":"mein Geheimnis","lost":"\u5bc6\u7801"}})");
  ASSERT_TRUE(r && r->who);
  EXPECT_EQ(rdm::DescribeClientReport(*r).find('\n'), std::string::npos);
  EXPECT_EQ(r->who->version, "7.6.2?12?00?00?session?ended");
  EXPECT_EQ(r->who->system, "mein?Geheimnis");
  EXPECT_EQ(r->who->lost, "??????");  // (two characters of three bytes)
  EXPECT_EQ(rdm::PlainWord(std::string(1000, 'a')).size(), 32u);
}
