#include <gtest/gtest.h>

#include "rdmachine/microphone_wire.h"

using rdm::MicrophoneState;

TEST(MicrophoneWire, Offer) {
  for (const rdm::MicrophoneOffer& m : {rdm::MicrophoneOffer{}, {true, ""}, {true, "no_permission"}}) {
    EXPECT_EQ(rdm::DecodeMicrophoneOffer(rdm::EncodeMicrophoneOffer(m)), m);
  }
  EXPECT_EQ(rdm::EncodeMicrophoneOffer({true, ""}), R"({"on":true})");
  EXPECT_EQ(rdm::EncodeMicrophoneOffer({true, "no_device"}), R"({"on":true,"problem":"no_device"})");
  EXPECT_EQ(rdm::kMicrophoneOfferMessageType, 0x10019u);
}

TEST(MicrophoneWire, WhatIsNotUnderstoodOffersNothing) {
  for (const char* p : {"{}", R"({"on":"yes"})", R"({"on":1,"later":true})"}) {
    const auto m = rdm::DecodeMicrophoneOffer(p);
    ASSERT_TRUE(m) << p;
    EXPECT_FALSE(m->on) << p;
  }
  for (const char* p : {"", "[true]", "not json"}) EXPECT_FALSE(rdm::DecodeMicrophoneOffer(p)) << p;
  // It goes into the log: one plain word, whatever came.
  EXPECT_EQ(rdm::DecodeMicrophoneOffer(R"({"on":true,"problem":"a\nb c"})")->problem, "a?b?c");
}

TEST(MicrophoneWire, Line) {
  using S = MicrophoneState;
  EXPECT_EQ(rdm::MicrophoneLine(S::kReady, "", 0), "Mic: ready");
  EXPECT_EQ(rdm::MicrophoneLine(S::kRecording, "", 33.4), "Mic: in use · 33 kbps");
  EXPECT_EQ(rdm::MicrophoneLine(S::kRecording, "", 0), "Mic: in use");
  EXPECT_EQ(rdm::MicrophoneLine(S::kRecording, "no_device", 0), "Mic: off (this Mac has no microphone)");
  EXPECT_EQ(rdm::MicrophoneLine(S::kReady, "no_permission", 0), "Mic: off (this Mac needs the Microphone permission)");
  EXPECT_EQ(rdm::MicrophoneLine(S::kNoDriver, "no_permission", 0), "Mic: off (server's driver is not installed)");
  EXPECT_EQ(rdm::MicrophoneLine(S::kRecording, "not_taken", 0), "Mic: off (the server does not take it)");
  EXPECT_EQ(rdm::MicrophoneLine(std::nullopt, "", 0), "Mic: off (needs a newer server)");
}

TEST(MicrophoneWire, State) {
  for (auto s : {MicrophoneState::kNoDriver, MicrophoneState::kOff, MicrophoneState::kLoginWindow, MicrophoneState::kAvailable,
                 MicrophoneState::kReady, MicrophoneState::kRecording}) {
    EXPECT_EQ(rdm::DecodeMicrophoneState(rdm::EncodeMicrophoneState(s)), s);
  }
  EXPECT_EQ(rdm::EncodeMicrophoneState(MicrophoneState::kRecording), R"({"state":"recording"})");
  EXPECT_EQ(rdm::kMicrophoneStateMessageType, 0x1001Au);
  // A later version's word opens no microphone.
  for (const char* p : {"", "{}", "[]", R"({"state":"listening"})", R"({"state":1})"}) EXPECT_FALSE(rdm::DecodeMicrophoneState(p)) << p;
}
