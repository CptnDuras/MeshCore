#include <gtest/gtest.h>
#include <deque>
#include <vector>
#include "Dispatcher.h"
#include "helpers/CodingRate.h"

using namespace mesh;

// ---------------------------------------------------------------------------------------------------------------------
// The pure parts
// ---------------------------------------------------------------------------------------------------------------------

TEST(CodingRate, HeaderBitsAreTheXOf4OverX) {
  EXPECT_EQ(5, codingRateFromHeader(1));
  EXPECT_EQ(6, codingRateFromHeader(2));
  EXPECT_EQ(7, codingRateFromHeader(3));
  EXPECT_EQ(8, codingRateFromHeader(4));
}

TEST(CodingRate, AnythingElseIsUnknown) {
  EXPECT_EQ(0, codingRateFromHeader(0));
  EXPECT_EQ(0, codingRateFromHeader(5));
  EXPECT_EQ(0, codingRateFromHeader(255));
}

TEST(CodingRate, OnlyFiveToEightIsValid) {
  EXPECT_FALSE(isValidCodingRate(0));
  EXPECT_FALSE(isValidCodingRate(4));
  EXPECT_TRUE(isValidCodingRate(5));
  EXPECT_TRUE(isValidCodingRate(8));
  EXPECT_FALSE(isValidCodingRate(9));
}

TEST(CodingRate, AirtimeGrowsWithTheRateAndNeverShrinks) {
  EXPECT_EQ(100u, scaleAirtimeForCodingRate(100, 5, 5));    // same rate: unchanged
  EXPECT_EQ(160u, scaleAirtimeForCodingRate(100, 5, 8));    // 4/8 is 8/5 of 4/5 (an over-estimate: the header does not grow)
  EXPECT_EQ(120u, scaleAirtimeForCodingRate(100, 5, 6));
  EXPECT_GE(scaleAirtimeForCodingRate(101, 5, 6), 121u);    // rounds up, never down
  EXPECT_LT(scaleAirtimeForCodingRate(160, 8, 5), 160u);    // a lower rate than configured is shorter
}

TEST(CodingRate, UnknownRatesLeaveTheAirtimeAlone) {
  EXPECT_EQ(100u, scaleAirtimeForCodingRate(100, 0, 8));    // the radio does not report its own rate
  EXPECT_EQ(100u, scaleAirtimeForCodingRate(100, 5, 0));    // nothing asked for
  EXPECT_EQ(100u, scaleAirtimeForCodingRate(100, 5, 9));
}

TEST(CodingRate, TheModemIsOnlyEverToldToChangeWhenARateIsAskedFor) {
  EXPECT_EQ(5, codingRateToSend(5, 0));     // nothing asked for: the configured rate
  EXPECT_EQ(8, codingRateToSend(5, 8));     // asked: that
  EXPECT_EQ(5, codingRateToSend(5, 9));     // junk: ignored
  EXPECT_EQ(0, codingRateToSend(0, 8));     // radio that cannot change rate (or not set up): never touched
  EXPECT_EQ(0, codingRateToSend(0, 0));
}

// ---------------------------------------------------------------------------------------------------------------------
// The real Dispatcher, a fake radio, a fake packet pool
// ---------------------------------------------------------------------------------------------------------------------

namespace {

struct FakeRadio : public Radio {
  std::deque<std::vector<uint8_t>> inbox;
  uint8_t rx_cr_on_air = 0;       // the rate the next received packet "arrives" at
  uint8_t last_rx_cr = 0;
  bool tracking = false;
  int track_calls = 0;
  std::vector<uint8_t> tx_cr_calls;       // every setTxCodingRate() argument, in order
  std::vector<uint8_t> tx_cr_at_send;     // the last setTxCodingRate() argument before each transmission
  int sent = 0;
  bool sending = false;

  int recvRaw(uint8_t* bytes, int sz) override {
    if (inbox.empty()) return 0;
    auto p = inbox.front(); inbox.pop_front();
    memcpy(bytes, p.data(), p.size());
    last_rx_cr = tracking ? rx_cr_on_air : 0;     // like the real radio: only read while tracking is on
    return (int)p.size();
  }
  uint32_t getEstAirtimeFor(int) override { return 100; }
  float packetScore(float, int) override { return 1.0f; }     // a strong packet: no receive delay
  bool startSendRaw(const uint8_t*, int) override {
    tx_cr_at_send.push_back(tx_cr_calls.empty() ? 0 : tx_cr_calls.back());
    sent++; sending = true; return true;
  }
  bool isSendComplete() override { return sending; }
  void onSendFinished() override { sending = false; }
  bool isInRecvMode() const override { return true; }
  uint8_t getLastRxCodingRate() const override { return last_rx_cr; }
  void trackRxCodingRate(bool on) override { tracking = on; track_calls++; }
  void setTxCodingRate(uint8_t cr) override { tx_cr_calls.push_back(cr); }
};

struct FakeClock : public MillisecondClock {
  unsigned long ms = 1000;
  unsigned long getMillis() override { return ms; }
};

struct FakePool : public PacketManager {
  struct Q { Packet* p; uint8_t pri; uint32_t at; };
  std::vector<Q> out;
  int allocated = 0;
  Packet* allocNew() override { allocated++; return new Packet(); }     // like the real pool, a recycled packet is not cleared
  void free(Packet* p) override { allocated--; delete p; }
  void queueOutbound(Packet* p, uint8_t pri, uint32_t at) override { out.push_back({p, pri, at}); }
  Packet* getNextOutbound(uint32_t now) override {
    for (size_t i = 0; i < out.size(); i++) if ((int32_t)(now - out[i].at) >= 0) { Packet* p = out[i].p; out.erase(out.begin() + i); return p; }
    return NULL;
  }
  int getOutboundCount(uint32_t now) const override { int n = 0; for (auto& q : out) if ((int32_t)(now - q.at) >= 0) n++; return n; }
  int getOutboundTotal() const override { return (int)out.size(); }
  int getFreeCount() const override { return 8; }
  Packet* getOutboundByIdx(int i) override { return out[i].p; }
  Packet* removeOutboundByIdx(int i) override { Packet* p = out[i].p; out.erase(out.begin() + i); return p; }
  void queueInbound(Packet*, uint32_t) override { }
  Packet* getNextInbound(uint32_t) override { return NULL; }
};

// A repeater in miniature: it passes every packet on, as a flood relay does.
class MiniRepeater : public Dispatcher {
public:
  int received = 0;
  MiniRepeater(Radio& r, MillisecondClock& c, PacketManager& m) : Dispatcher(r, c, m) { }
  DispatcherAction onRecvPacket(Packet* pkt) override { received++; return ACTION_RETRANSMIT(0); }
};

std::vector<uint8_t> floodTextPacket() {
  Packet p;
  p.header = ROUTE_TYPE_FLOOD | (PAYLOAD_TYPE_TXT_MSG << PH_TYPE_SHIFT);
  p.path_len = 0;
  p.payload_len = 6;
  memcpy(p.payload, "hello!", 6);
  uint8_t raw[MAX_TRANS_UNIT];
  uint8_t n = p.writeTo(raw);
  return std::vector<uint8_t>(raw, raw + n);
}

struct Rig {
  FakeRadio radio;
  FakeClock clock;
  FakePool pool;
  MiniRepeater rep;
  Rig() : rep(radio, clock, pool) { rep.begin(); }
  void run(int steps = 80) { for (int i = 0; i < steps; i++) { clock.ms += 250; rep.loop(); } }
  void receiveAt(uint8_t cr) { radio.rx_cr_on_air = cr; radio.inbox.push_back(floodTextPacket()); }
};

}  // namespace

TEST(CodingRateForward, OffByDefaultAndTheRadioIsNeverAskedForAnotherRate) {
  Rig r;
  r.run(2);
  r.receiveAt(8);
  r.run();
  EXPECT_EQ(1, r.rep.received);
  EXPECT_EQ(1, r.radio.sent);
  EXPECT_FALSE(r.radio.tracking);                      // no extra work in the receive path
  for (uint8_t c : r.radio.tx_cr_calls) EXPECT_EQ(0, c);   // every transmission goes at the radio's own rate
}

TEST(CodingRateForward, OnItForwardsAtTheRateThePacketArrivedAt) {
  Rig r;
  r.rep.setForwardRxCodingRate(true);
  r.run(2);                                            // the periodic check turns the tracking on
  EXPECT_TRUE(r.radio.tracking);
  r.receiveAt(8);
  r.run();
  ASSERT_EQ(1, r.radio.sent);
  EXPECT_EQ(8, r.radio.tx_cr_at_send.back());
}

TEST(CodingRateForward, AnyRateIsForwardedAsItCame) {
  for (uint8_t cr = 5; cr <= 8; cr++) {
    Rig r;
    r.rep.setForwardRxCodingRate(true);
    r.run(2);
    r.receiveAt(cr);
    r.run();
    ASSERT_EQ(1, r.radio.sent) << "cr " << (int)cr;
    EXPECT_EQ(cr, r.radio.tx_cr_at_send.back()) << "cr " << (int)cr;
  }
}

TEST(CodingRateForward, ARadioThatCannotSayTheRateGetsNoOverride) {
  Rig r;
  r.rep.setForwardRxCodingRate(true);
  r.run(2);
  r.receiveAt(0);                                      // unknown
  r.run();
  ASSERT_EQ(1, r.radio.sent);
  EXPECT_EQ(0, r.radio.tx_cr_at_send.back());          // the radio's own rate, as before
}

TEST(CodingRateForward, ARateIsNotKeptForTheNextPacket) {
  Rig r;
  r.rep.setForwardRxCodingRate(true);
  r.run(2);
  r.receiveAt(8);
  r.run();
  r.receiveAt(5);
  r.run();
  r.receiveAt(0);
  r.run();
  ASSERT_EQ(3, r.radio.sent);
  EXPECT_EQ(8, r.radio.tx_cr_at_send[0]);
  EXPECT_EQ(5, r.radio.tx_cr_at_send[1]);
  EXPECT_EQ(0, r.radio.tx_cr_at_send[2]);
}

TEST(CodingRateForward, PacketsThisNodeOriginatesAreNeverAffected) {
  Rig r;
  r.rep.setForwardRxCodingRate(true);
  r.run(2);
  r.receiveAt(8);
  r.run();                                             // a forward at 8 first, so a stale rate would show
  Packet* mine = r.rep.obtainNewPacket();
  mine->header = ROUTE_TYPE_FLOOD | (PAYLOAD_TYPE_TXT_MSG << PH_TYPE_SHIFT);
  mine->payload_len = 3; memcpy(mine->payload, "own", 3);
  r.rep.sendPacket(mine, 0, 0);
  r.run();
  ASSERT_EQ(2, r.radio.sent);
  EXPECT_EQ(8, r.radio.tx_cr_at_send[0]);
  EXPECT_EQ(0, r.radio.tx_cr_at_send[1]);
}

TEST(CodingRateForward, SwitchingItOffStopsTheTracking) {
  Rig r;
  r.rep.setForwardRxCodingRate(true);
  r.run(2);
  EXPECT_TRUE(r.radio.tracking);
  r.rep.setForwardRxCodingRate(false);
  r.run(40);                                           // past the next periodic check
  EXPECT_FALSE(r.radio.tracking);
  r.receiveAt(8);
  r.run();
  ASSERT_EQ(1, r.radio.sent);
  EXPECT_EQ(0, r.radio.tx_cr_at_send.back());
}


TEST(CodingRateForward, ARecycledPacketDoesNotCarryAnOldRate) {
  Rig r;
  r.rep.setForwardRxCodingRate(true);
  r.run(2);
  Packet* p = r.rep.obtainNewPacket();                 // the real pool does not clear a packet it hands out again
  p->tx_cr = 8; p->rx_cr = 7;
  r.rep.releasePacket(p);
  Packet* q = r.rep.obtainNewPacket();
  EXPECT_EQ(0, q->tx_cr);
  EXPECT_EQ(0, q->rx_cr);
  r.rep.releasePacket(q);
}

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
