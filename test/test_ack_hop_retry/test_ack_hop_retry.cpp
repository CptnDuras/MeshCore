#include <gtest/gtest.h>
#include <deque>
#include <set>
#include <string>
#include <vector>
#include "Mesh.h"

using namespace mesh;

// The real Mesh and Dispatcher with a fake radio: does a repeater resend a direct ack that the next hop never passes on?

namespace {

struct FakeRadio : public Radio {
  std::deque<std::vector<uint8_t>> inbox;
  std::vector<std::vector<uint8_t>> sent;
  bool sending = false;

  int recvRaw(uint8_t* bytes, int sz) override {
    if (inbox.empty()) return 0;
    auto p = inbox.front(); inbox.pop_front();
    memcpy(bytes, p.data(), p.size());
    return (int)p.size();
  }
  uint32_t getEstAirtimeFor(int) override { return 100; }
  float packetScore(float, int) override { return 1.0f; }
  bool startSendRaw(const uint8_t* bytes, int len) override { sent.emplace_back(bytes, bytes + len); sent_cr.push_back(tx_cr); sending = true; return true; }
  bool isSendComplete() override { return sending; }
  void onSendFinished() override { sending = false; }
  bool isInRecvMode() const override { return true; }
  uint8_t tx_cr = 0;
  std::vector<uint8_t> sent_cr;    // the coding rate asked for, per transmission (0 = the radio's own)
  uint8_t getLastRxCodingRate() const override { return 8; }      // everything here arrives at 4/8
  void setTxCodingRate(uint8_t cr) override { tx_cr = cr; }
};

struct FakeClock : public MillisecondClock {
  unsigned long ms = 1000;
  unsigned long getMillis() override { return ms; }
};

struct FakeRNG : public RNG {
  void random(uint8_t* dest, size_t sz) override { memset(dest, 0, sz); }
};

struct FakeRTC : public RTCClock {
  uint32_t getCurrentTime() override { return 0; }
  void setCurrentTime(uint32_t) override { }
};

struct FakeTables : public MeshTables {
  std::set<std::string> seen;
  static std::string key(const Packet* p) {
    uint8_t h[MAX_HASH_SIZE];
    p->calculatePacketHash(h);
    return std::string((const char*)h, MAX_HASH_SIZE);
  }
  bool wasSeen(const Packet* p) override { return seen.count(key(p)) > 0; }
  void markSeen(const Packet* p) override { seen.insert(key(p)); }
  void clear(const Packet* p) override { seen.erase(key(p)); }
};

struct FakePool : public PacketManager {
  struct Q { Packet* p; uint32_t at; };
  std::vector<Q> out;
  Packet* allocNew() override { return new Packet(); }
  void free(Packet* p) override { delete p; }
  void queueOutbound(Packet* p, uint8_t, uint32_t at) override { out.push_back({p, at}); }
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

class Repeater : public Mesh {
public:
  Repeater(Radio& r, MillisecondClock& c, RNG& rng, RTCClock& rtc, PacketManager& m, MeshTables& t) : Mesh(r, c, rng, rtc, m, t) { }
  bool allowPacketForward(const Packet*) override { return true; }
  using Mesh::getNumHopAcks;
  using Mesh::setHopRetries;
  using Mesh::setForwardRxCodingRate;
  uint8_t extra_acks = 0;
  uint8_t getExtraAckTransmitCount() const override { return extra_acks; }
};

const uint8_t SELF = 0x11, NEXT = 0x22, AFTER = 0x33;

std::vector<uint8_t> directAck(std::vector<uint8_t> hops) {
  Packet p;
  p.header = ROUTE_TYPE_DIRECT | (PAYLOAD_TYPE_ACK << PH_TYPE_SHIFT);
  p.setPathHashSizeAndCount(1, hops.size());
  memcpy(p.path, hops.data(), hops.size());
  p.payload_len = 4;
  memcpy(p.payload, "ack!", 4);
  uint8_t raw[MAX_TRANS_UNIT];
  uint8_t n = p.writeTo(raw);
  return std::vector<uint8_t>(raw, raw + n);
}

struct Rig {
  FakeRadio radio;
  FakeClock clock;
  FakeRNG rng;
  FakeRTC rtc;
  FakePool pool;
  FakeTables tables;
  Repeater rep;
  Rig() : rep(radio, clock, rng, rtc, pool, tables) {
    memset(rep.self_id.pub_key, SELF, sizeof(rep.self_id.pub_key));
    rep.begin();
  }
  void run(int steps) { for (int i = 0; i < steps; i++) { clock.ms += 100; rep.loop(); } }
  void receive(std::vector<uint8_t> raw) { radio.inbox.push_back(raw); }
};

}  // namespace

TEST(AckHopRetry, ASilentNextHopGetsTheAckAgain) {
  Rig r;
  r.receive(directAck({SELF, NEXT, AFTER}));
  r.run(100);
  ASSERT_EQ(1u + MESH_HOP_RETRIES, r.radio.sent.size());
  for (auto& frame : r.radio.sent) EXPECT_EQ(r.radio.sent[0], frame);
}

TEST(AckHopRetry, HearingTheNextHopPassItOnEndsIt) {
  Rig r;
  r.receive(directAck({SELF, NEXT, AFTER}));
  r.run(3);
  r.receive(directAck({AFTER}));      // the next hop's forward: one hop shorter
  r.run(100);
  EXPECT_EQ(1u, r.radio.sent.size());
  EXPECT_EQ(1u, r.rep.getNumHopAcks());
}

TEST(AckHopRetry, TheLastHopHasNobodyToListenFor) {
  Rig r;
  r.receive(directAck({SELF}));
  r.run(100);
  EXPECT_EQ(1u, r.radio.sent.size());
}

TEST(AckHopRetry, OffWhenHopRetriesAreOff) {
  Rig r;
  r.rep.setHopRetries(0);
  r.receive(directAck({SELF, NEXT, AFTER}));
  r.run(100);
  EXPECT_EQ(1u, r.radio.sent.size());
}

TEST(AckForwardCodingRate, EveryCopyAndRetryKeepsTheRateTheAckArrivedAt) {
  Rig r;
  r.rep.setForwardRxCodingRate(true);
  r.rep.extra_acks = 1;
  r.receive(directAck({SELF, NEXT, AFTER}));
  r.run(100);
  ASSERT_EQ(2u + MESH_HOP_RETRIES, r.radio.sent_cr.size());     // the extra copy, the ack, its retries
  for (uint8_t cr : r.radio.sent_cr) EXPECT_EQ(8, cr);
}

TEST(AckForwardCodingRate, OffByDefault) {
  Rig r;
  r.receive(directAck({SELF, NEXT, AFTER}));
  r.run(100);
  for (uint8_t cr : r.radio.sent_cr) EXPECT_EQ(0, cr);
}

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
