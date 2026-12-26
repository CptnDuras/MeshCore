#include "Mesh.h"
//#include <Arduino.h>

namespace mesh {

void Mesh::begin() {
  Dispatcher::begin();
}

void Mesh::loop() {
  Dispatcher::loop();
  _load.update(_ms->getMillis(), getReceiveAirTime());
  if (_hop_retries_max) serviceHopRetries();
}

// How long to wait for the next repeater to pass a packet on: its turn to hear us, our packet's airtime, and
// its turn to send.
uint32_t Mesh::hopWaitMillis(int len_bytes) const {
  return (_radio->getEstAirtimeFor(len_bytes) * 3 + 600) * _hop_wait_pct / 100;
}

// Remember a unicast packet we have just sent on, so we can send it again if the next repeater is not heard
// passing it along. A packet with no hops left is on its last leg (to the destination, which does not forward),
// so there is nobody to overhear.
void Mesh::trackHopForward(const Packet* pkt, uint8_t priority, uint32_t delay_millis, uint8_t role) {
  uint8_t count = pkt->getPathHashCount();
  if (count == 0) return;
  uint8_t type = pkt->getPayloadType();
  if (type == PAYLOAD_TYPE_TRACE || type == PAYLOAD_TYPE_MULTIPART) return;

  uint8_t hash[MAX_HASH_SIZE];
  pkt->calculatePacketHash(hash);
  uint8_t raw[MAX_TRANS_UNIT];
  uint8_t len = pkt->writeTo(raw);
  // An overheard packet is not ours to resend, so give the repeater it was meant for twice its usual time to pass it on, plus a random
  // stagger so that, of several repeaters that heard it, usually only the first to time out floods it: the others then hear that flood.
  uint32_t wait = role == HOP_OVERHEARD ? hopWaitMillis(len) * 2 + _rng->nextInt(0, 800) : hopWaitMillis(len);
  // a resend keeps the coding rate the first send used (a relay of a received packet goes at the rate it arrived at, when that is on)
  uint8_t cr = pkt->tx_cr ? pkt->tx_cr : (getForwardRxCodingRate() ? pkt->rx_cr : 0);
  _hop_retry.track(hash, count - 1, raw, len, priority, _ms->getMillis() + delay_millis + wait, role, cr);
}

void Mesh::serviceHopRetries() {
  uint32_t now = _ms->getMillis();
  int slot = _hop_retry.nextDue(now);
  if (slot < 0) return;
  const auto* e = _hop_retry.at(slot);
  if (e->role == HOP_OVERHEARD) {   // not ours to resend: if nobody has passed it on by now, take it over
    if (_mgr->getFreeCount() < 2) return;
    Packet* p = obtainNewPacket();
    if (p == NULL) return;
    if (p->readFrom(e->raw, e->raw_len) && _hop_rescue && !_tables->wasSeen(p) && allowPacketForward(p)
        && makeFloodFallback(p, self_id.pub_key)) {   // wasSeen: another repeater may have flooded it already
      _tables->markSeen(p);
      p->tx_cr = e->cr;
      sendPacket(p, 1, _rng->nextInt(0, 400));
      n_hop_rescues++;
    } else {
      releasePacket(p);
    }
    _hop_retry.release(slot);
    return;
  }
  if (e->tries >= _hop_retries_max) {   // asked enough times: the next hop is not answering
    if (e->role == HOP_RELAYED && _hop_fallback) {
      // The sender's path goes through a repeater that is gone (replaced, or down). Dropping the packet would lose the message until
      // the sender gives up on its cached path, so flood it from here instead. The far end then answers with a PATH return, which
      // replaces the sender's stale path with one through the repeaters that are really there.
      if (_mgr->getFreeCount() < 2) return;   // try again when there are buffers; the entry stays
      Packet* p = obtainNewPacket();
      if (p == NULL) return;
      if (p->readFrom(e->raw, e->raw_len) && allowPacketForward(p) && makeFloodFallback(p, self_id.pub_key)) {
        _tables->markSeen(p);
        p->tx_cr = e->cr;
        sendPacket(p, 1, _rng->nextInt(0, 400));
        n_hop_fallbacks++;
      } else {
        releasePacket(p);
      }
    }
    _hop_retry.release(slot);
    return;
  }
  if (_hop_busy_permille && getChannelLoad() > _hop_busy_permille) {   // a busy channel: another copy competes with everything else on it
    _hop_retry.release(slot);
    n_hop_shed++;
    return;
  }
  if (_mgr->getFreeCount() < 2) return;   // keep the last packet buffers for traffic we are receiving
  Packet* p = obtainNewPacket();
  if (p == NULL) return;
  if (!p->readFrom(e->raw, e->raw_len)) {
    releasePacket(p);
    _hop_retry.release(slot);
    return;
  }
  uint32_t jitter = _rng->nextInt(0, 400);
  p->tx_cr = e->cr;
  sendPacket(p, e->priority, jitter);
  _hop_retry.retried(slot, now + jitter + hopWaitMillis(e->raw_len));
  n_hop_retries++;
}

bool Mesh::allowPacketForward(const mesh::Packet* packet) { 
  return false;  // by default, Transport NOT enabled
}
uint32_t Mesh::getRetransmitDelay(const mesh::Packet* packet) { 
  uint32_t t = (_radio->getEstAirtimeFor(packet->getRawLength()) * 52 / 50) / 2;

  return _rng->nextInt(0, 5)*t;
}
uint32_t Mesh::getDirectRetransmitDelay(const Packet* packet) {
  return 0;  // by default, no delay
}
uint8_t Mesh::getExtraAckTransmitCount() const {
  return 0;
}

uint32_t Mesh::getCADFailRetryDelay() const {
  return _rng->nextInt(1, 4)*120;
}

int Mesh::searchPeersByHash(const uint8_t* hash) {
  return 0;  // not found
}

int Mesh::searchChannelsByHash(const uint8_t* hash, GroupChannel channels[], int max_matches) {
  return 0;  // not found
}

DispatcherAction Mesh::onRecvPacket(Packet* pkt) {
  if (pkt->isRouteFlood() && pkt->getPathHashCount() > 0) {
    // the last hash on a flood's path is the repeater we heard it from: our nearest repeater, for sending by the route tables
    uint8_t hs = pkt->getPathHashSize();
    _entry.heard(&pkt->path[(pkt->getPathHashCount() - 1) * hs], hs, pkt->_snr, nowSeconds());
  }
  if (_hop_retries_max && pkt->isRouteDirect() && _hop_retry.count() > 0) {
    // is this the next repeater passing along a packet we sent on? Same hash, one hop shorter.
    uint8_t h[MAX_HASH_SIZE];
    pkt->calculatePacketHash(h);
    if (_hop_retry.overheard(h, pkt->getPathHashCount())) n_hop_acks++;
  }
  if (pkt->isRouteDirect() && pkt->getPayloadType() == PAYLOAD_TYPE_TRACE) {
    if (pkt->path_len < MAX_PATH_SIZE) {
      uint8_t i = 0;
      uint32_t trace_tag;
      memcpy(&trace_tag, &pkt->payload[i], 4); i += 4;
      uint32_t auth_code;
      memcpy(&auth_code, &pkt->payload[i], 4); i += 4;
      uint8_t flags = pkt->payload[i++];
      uint8_t path_sz = flags & 0x03;  // NEW v1.11+: lower 2 bits is path hash size

      uint8_t len = pkt->payload_len - i;
      // path_len*entry_size can exceed 255 (path_len up to 63, entry_size up to 8);
      // a uint8_t offset would wrap and steer the isHashMatch() read to the wrong place.
      uint16_t offset = (uint16_t)pkt->path_len << path_sz;
      if (offset >= len) {   // TRACE has reached end of given path
        onTraceRecv(pkt, trace_tag, auth_code, flags, pkt->path, &pkt->payload[i], len);
      } else if (self_id.isHashMatch(&pkt->payload[i + offset], 1 << path_sz) && allowPacketForward(pkt) && !_tables->wasSeen(pkt)) {
        _tables->markSeen(pkt);
        // append SNR (Not hash!)
        pkt->path[pkt->path_len++] = (int8_t) (pkt->getSNR()*4);

        uint32_t d = getDirectRetransmitDelay(pkt);
        return ACTION_RETRANSMIT_DELAYED(5, d);  // schedule with priority 5 (for now), maybe make configurable?
      }
    }
    return ACTION_RELEASE;
  }

  if (pkt->isRouteDirect() && pkt->getPayloadType() == PAYLOAD_TYPE_ROUTED) {
    return onRoutedPacket(pkt);
  }

  if (pkt->isRouteDirect() && pkt->getPayloadType() == PAYLOAD_TYPE_CONTROL && (pkt->payload[0] & 0x80) != 0) {
    if (pkt->getPathHashCount() == 0) {
      if (pkt->payload_len >= 2 && (pkt->payload[0] & 0xF0) == 0xC0) {   // a route advert: 0xC0|flags, then the sender's id (2 to 4 bytes)
        static const uint8_t id_bytes_for_code[] = {2, 3, 4, 4};
        uint8_t n = id_bytes_for_code[(pkt->payload[0] >> 2) & 0x03];
        if (pkt->payload_len >= 1 + n) _routing_seen.heard(&pkt->payload[1], n, nowSeconds());
      }
      PingRequest rq;
      PingResponse rs;
      if (pingDecodeRequest(pkt->payload, pkt->payload_len, rq)) {
        onPingRecv(pkt, rq);
      } else if (pingDecodeResponse(pkt->payload, pkt->payload_len, rs)) {
        onPingRespRecv(pkt, rs);
      } else {
        onControlDataRecv(pkt);
      }
    }
    // just zero-hop control packets allowed (for this subset of payloads)
    return ACTION_RELEASE;
  }

  if (pkt->isRouteDirect() && pkt->getPathHashCount() > 0) {
    // check for 'early received' ACK
    if (pkt->getPayloadType() == PAYLOAD_TYPE_ACK) {
      int i = 0;
      uint32_t ack_crc;
      memcpy(&ack_crc, &pkt->payload[i], 4); i += 4;
      if (i <= pkt->payload_len) {
        onAckRecv(pkt, ack_crc);
      }
    }

    if (self_id.isHashMatch(pkt->path, pkt->getPathHashSize()) && allowPacketForward(pkt)) {
      uint32_t d = getDirectRetransmitDelay(pkt);
      if (pkt->getPayloadType() == PAYLOAD_TYPE_MULTIPART) {
        return forwardMultipartDirect(pkt, d);
      } else if (pkt->getPayloadType() == PAYLOAD_TYPE_ACK) {
        if (!_tables->wasSeen(pkt)) {  // don't retransmit!
          _tables->markSeen(pkt);
          removeSelfFromPath(pkt);
          routeDirectRecvAcks(pkt, d);
        }
        return ACTION_RELEASE;
      }

      if (!_tables->wasSeen(pkt)) {
        _tables->markSeen(pkt);
        removeSelfFromPath(pkt);

        if (_hop_retries_max) trackHopForward(pkt, 0, d, HOP_RELAYED);
        return ACTION_RETRANSMIT_DELAYED(0, d);  // Routed traffic is HIGHEST priority 
      }
    }
    // This node is NOT the next hop (or has already forwarded it), so it does not forward it now. But if the next hop is silent (a repeater
    // that died, or was replaced and so has a new id) nobody else will either, and the sender's path is stale. Remember the packet: if the next
    // hop is not heard passing it on, take it over (see serviceHopRetries). Waits long enough for the next hop's own retries first.
    if (_hop_retries_max && _hop_rescue && !self_id.isHashMatch(pkt->path, pkt->getPathHashSize()) && isHopFallbackType(pkt->getPayloadType())
        && allowPacketForward(pkt) && !_tables->wasSeen(pkt) && !hopRecentlyHeard(pkt->path, pkt->getPathHashSize())) {
      trackHopForward(pkt, 1, 0, HOP_OVERHEARD);
    }
    return ACTION_RELEASE;   // this node is NOT the next hop (OR this packet has already been forwarded), so discard.
  }

  if (pkt->isRouteFlood() && filterRecvFloodPacket(pkt)) return ACTION_RELEASE;
  if (pkt->isRouteFlood() && pkt->getPathHashCount() > 0) {   // the last hash is the repeater we heard this copy from
    uint8_t hs = pkt->getPathHashSize();
    _heard_repeaters.note(&pkt->path[(pkt->getPathHashCount() - 1) * hs], hs, _ms->getMillis() / 1000);
  }
  if (_flood_cancel_k && pkt->isRouteFlood()) cancelQueuedFlood(pkt);

  DispatcherAction action = ACTION_RELEASE;

  switch (pkt->getPayloadType()) {
    case PAYLOAD_TYPE_ACK: {
      int i = 0;
      uint32_t ack_crc;
      memcpy(&ack_crc, &pkt->payload[i], 4); i += 4;
      if (i > pkt->payload_len) {
        MESH_DEBUG_PRINTLN("%s Mesh::onRecvPacket(): incomplete ACK packet", getLogDateTime());
      } else if (!_tables->wasSeen(pkt)) {
        _tables->markSeen(pkt);
        onAckRecv(pkt, ack_crc);
        action = routeRecvPacket(pkt);
      }
      break;
    }
    case PAYLOAD_TYPE_PATH:
    case PAYLOAD_TYPE_REQ:
    case PAYLOAD_TYPE_RESPONSE:
    case PAYLOAD_TYPE_TXT_MSG: {
      int i = 0;
      uint8_t dest_hash = pkt->payload[i++];
      uint8_t src_hash = pkt->payload[i++];

      uint8_t* macAndData = &pkt->payload[i];   // MAC + encrypted data 
      if (i + CIPHER_MAC_SIZE >= pkt->payload_len) {
        MESH_DEBUG_PRINTLN("%s Mesh::onRecvPacket(): incomplete data packet", getLogDateTime());
      } else if (!_tables->wasSeen(pkt)) {
        _tables->markSeen(pkt);
        // NOTE: this is a 'first packet wins' impl. When receiving from multiple paths, the first to arrive wins.
        //       For flood mode, the path may not be the 'best' in terms of hops.
        // FUTURE: could send back multiple paths, using createPathReturn(), and let sender choose which to use(?)

        if (self_id.isHashMatch(&dest_hash)) {
          // scan contacts DB, for all matching hashes of 'src_hash' (max 4 matches supported ATM)
          int num = searchPeersByHash(&src_hash);
          // for each matching contact, try to decrypt data
          bool found = false;
          for (int j = 0; j < num; j++) {
            uint8_t secret[PUB_KEY_SIZE];
            getPeerSharedSecret(secret, j);

            // decrypt, checking MAC is valid
            uint8_t data[MAX_PACKET_PAYLOAD];
            int len = Utils::MACThenDecrypt(secret, data, macAndData, pkt->payload_len - i);
            if (len > 0) {  // success!
              if (pkt->getPayloadType() == PAYLOAD_TYPE_PATH) {
                int k = 0;
                uint8_t path_len = data[k++];
                if (!Packet::isValidPathLen(path_len)) {
                  MESH_DEBUG_PRINTLN("%s PAYLOAD_TYPE_PATH, bad path_len: %u", getLogDateTime(), (uint32_t)path_len);
                  break;   // reject bad encoding
                }
                uint8_t hash_size = (path_len >> 6) + 1;
                uint8_t hash_count = path_len & 63;
                uint8_t* path = &data[k]; k += hash_size*hash_count;
                uint8_t extra_type = data[k++] & 0x0F;   // upper 4 bits reserved for future use
                uint8_t* extra = &data[k];
                uint8_t extra_len = len - k;   // remainder of packet (may be padded with zeroes!)
                if (onPeerPathRecv(pkt, j, secret, path, path_len, extra_type, extra, extra_len)) {
                  if (pkt->isRouteFlood()) {
                    // send a reciprocal return path to sender, but send DIRECTLY!
                    mesh::Packet* rpath = createPathReturn(&src_hash, secret, pkt->path, pkt->path_len, 0, NULL, 0);
                    if (rpath) sendDirect(rpath, path, path_len, 500);
                  }
                }
              } else {
                onPeerDataRecv(pkt, pkt->getPayloadType(), j, secret, data, len);
              }
              found = true;
              break;
            }
          }
          if (found) {
            pkt->markDoNotRetransmit();  // packet was for this node, so don't retransmit
          } else {
            MESH_DEBUG_PRINTLN("%s recv matches no peers, src_hash=%02X", getLogDateTime(), (uint32_t)src_hash);
          }
        }
        action = routeRecvPacket(pkt);
      }
      break;
    }
    case PAYLOAD_TYPE_ANON_REQ: {
      int i = 0;
      uint8_t dest_hash = pkt->payload[i++];
      uint8_t* sender_pub_key = &pkt->payload[i]; i += PUB_KEY_SIZE;

      uint8_t* macAndData = &pkt->payload[i];   // MAC + encrypted data 
      if (i + 2 >= pkt->payload_len) {
        MESH_DEBUG_PRINTLN("%s Mesh::onRecvPacket(): incomplete data packet", getLogDateTime());
      } else if (!_tables->wasSeen(pkt)) {
        _tables->markSeen(pkt);
        if (self_id.isHashMatch(&dest_hash)) {
          Identity sender(sender_pub_key);

          uint8_t secret[PUB_KEY_SIZE];
          self_id.calcSharedSecret(secret, sender);

          // decrypt, checking MAC is valid
          uint8_t data[MAX_PACKET_PAYLOAD];
          int len = Utils::MACThenDecrypt(secret, data, macAndData, pkt->payload_len - i);
          if (len > 0) {  // success!
            onAnonDataRecv(pkt, secret, sender, data, len);
            pkt->markDoNotRetransmit();
          }
        }
        action = routeRecvPacket(pkt);
      }
      break;
    }
    case PAYLOAD_TYPE_GRP_DATA: 
    case PAYLOAD_TYPE_GRP_TXT: {
      int i = 0;
      uint8_t channel_hash = pkt->payload[i++];

      uint8_t* macAndData = &pkt->payload[i];   // MAC + encrypted data 
      if (i + 2 >= pkt->payload_len) {
        MESH_DEBUG_PRINTLN("%s Mesh::onRecvPacket(): incomplete data packet", getLogDateTime());
      } else if (!_tables->wasSeen(pkt)) {
        _tables->markSeen(pkt);
        // scan channels DB, for all matching hashes of 'channel_hash' (max 4 matches supported ATM)
        GroupChannel channels[4];
        int num = searchChannelsByHash(&channel_hash, channels, 4);
        // for each matching channel, try to decrypt data
        for (int j = 0; j < num; j++) {
          // decrypt, checking MAC is valid
          uint8_t data[MAX_PACKET_PAYLOAD];
          int len = Utils::MACThenDecrypt(channels[j].secret, data, macAndData, pkt->payload_len - i);
          if (len > 0) {  // success!
            onGroupDataRecv(pkt, pkt->getPayloadType(), channels[j], data, len);
            break;
          }
        }
        action = routeRecvPacket(pkt);
      }
      break;
    }
    case PAYLOAD_TYPE_ADVERT: {
      int i = 0;
      Identity id;
      memcpy(id.pub_key, &pkt->payload[i], PUB_KEY_SIZE); i += PUB_KEY_SIZE;

      uint32_t timestamp;
      memcpy(&timestamp, &pkt->payload[i], 4); i += 4;
      const uint8_t* signature = &pkt->payload[i]; i += SIGNATURE_SIZE;

      if (i > pkt->payload_len) {
        MESH_DEBUG_PRINTLN("%s Mesh::onRecvPacket(): incomplete advertisement packet", getLogDateTime());
      } else if (self_id.matches(id.pub_key)) {
        MESH_DEBUG_PRINTLN("%s Mesh::onRecvPacket(): receiving SELF advert packet", getLogDateTime());
      } else if (!_tables->wasSeen(pkt)) {
        _tables->markSeen(pkt);
        uint8_t* app_data = &pkt->payload[i];
        int app_data_len = pkt->payload_len - i;
        if (app_data_len > MAX_ADVERT_DATA_SIZE) { app_data_len = MAX_ADVERT_DATA_SIZE; }

        // check that signature is valid
        bool is_ok;
        {
          uint8_t message[PUB_KEY_SIZE + 4 + MAX_ADVERT_DATA_SIZE];
          int msg_len = 0;
          memcpy(&message[msg_len], id.pub_key, PUB_KEY_SIZE); msg_len += PUB_KEY_SIZE;
          memcpy(&message[msg_len], &timestamp, 4); msg_len += 4;
          memcpy(&message[msg_len], app_data, app_data_len); msg_len += app_data_len;

          is_ok = id.verify(signature, message, msg_len);
        }
        if (is_ok) {
          MESH_DEBUG_PRINTLN("%s Mesh::onRecvPacket(): valid advertisement received!", getLogDateTime());
          onAdvertRecv(pkt, id, timestamp, app_data, app_data_len);
          action = routeRecvPacket(pkt);
        } else {
          MESH_DEBUG_PRINTLN("%s Mesh::onRecvPacket(): received advertisement with forged signature! (app_data_len=%d)", getLogDateTime(), app_data_len);
        }
      }
      break;
    }
    case PAYLOAD_TYPE_RAW_CUSTOM: {
      if (pkt->isRouteDirect() && !_tables->wasSeen(pkt)) {
        _tables->markSeen(pkt);
        onRawDataRecv(pkt);
        //action = routeRecvPacket(pkt);    don't flood route these (yet)
      }
      break;
    }
    case PAYLOAD_TYPE_MULTIPART:
      if (pkt->payload_len > 2) {
        uint8_t remaining = pkt->payload[0] >> 4;  // num of packets in this multipart sequence still to be sent
        uint8_t type = pkt->payload[0] & 0x0F;

        if (type == PAYLOAD_TYPE_ACK && pkt->payload_len >= 5) {    // a multipart ACK
          Packet tmp;
          tmp.header = pkt->header;
          tmp.path_len = Packet::copyPath(tmp.path, pkt->path, pkt->path_len);
          tmp.payload_len = pkt->payload_len - 1;
          memcpy(tmp.payload, &pkt->payload[1], tmp.payload_len);

          if (!_tables->wasSeen(&tmp)) {
            _tables->markSeen(&tmp);
            uint32_t ack_crc;
            memcpy(&ack_crc, tmp.payload, 4);

            onAckRecv(&tmp, ack_crc);
            //action = routeRecvPacket(&tmp);  // NOTE: currently not needed, as multipart ACKs not sent Flood
          }
        } else {
          // FUTURE: other multipart types??
        }
      }
      break;

    default:
      MESH_DEBUG_PRINTLN("%s Mesh::onRecvPacket(): unknown payload type, header: %d", getLogDateTime(), (int) pkt->header);
      // Don't flood route unknown packet types!   action = routeRecvPacket(pkt);
      break;
  }
  return action;
}

void Mesh::removeSelfFromPath(Packet* pkt) {
  // remove our hash from 'path'
  pkt->setPathHashCount(pkt->getPathHashCount() - 1);  // decrement the count

  uint8_t sz = pkt->getPathHashSize();
  for (int k = 0; k < pkt->getPathHashCount()*sz; k += sz) {  // shuffle path by 1 'entry'
    memcpy(&pkt->path[k], &pkt->path[k + sz], sz);
  }
}

// Another copy of a flood has just arrived. If our own relay of it is still waiting in the queue, count the copy; after
// _flood_cancel_k of them the neighbours have it covered and the relay is dropped. Nothing changes on the wire: the packet
// is already marked seen, so later copies are ignored as before. Only relays are touched (our hash ends their path), never
// a flood this node started.
void Mesh::cancelQueuedFlood(const Packet* heard) {
  uint8_t h[MAX_HASH_SIZE], q[MAX_HASH_SIZE];
  bool have_hash = false;
  uint8_t k = floodCancelCopies(_flood_cancel_k, getRepeatersHeard());
  if (k == 0) return;   // too few neighbours to be sure this node is not the only bridge: always relay
  for (int i = 0; i < _mgr->getOutboundTotal(); i++) {
    Packet* p = _mgr->getOutboundByIdx(i);
    uint8_t n = p ? p->getPathHashCount() : 0;
    if (n == 0 || !p->isRouteFlood() || p->getPayloadType() != heard->getPayloadType()) continue;
    uint8_t hs = p->getPathHashSize();
    if (!self_id.isHashMatch(&p->path[(n - 1) * hs], hs)) continue;   // not a relay of ours
    if (!have_hash) { heard->calculatePacketHash(h); have_hash = true; }
    p->calculatePacketHash(q);
    if (memcmp(h, q, MAX_HASH_SIZE) != 0) continue;
    if (++p->_dups >= k) {
      releasePacket(_mgr->removeOutboundByIdx(i));
      n_flood_cancels++;
    }
    return;   // a relay is queued once
  }
}

DispatcherAction Mesh::routeRecvPacket(Packet* packet) {
  uint8_t n = packet->getPathHashCount();
  if (packet->isRouteFlood() && !packet->isMarkedDoNotRetransmit()
    && (n + 1)*packet->getPathHashSize() <= MAX_PATH_SIZE && allowPacketForward(packet)) {
    // append this node's hash to 'path'
    self_id.copyHashTo(&packet->path[n * packet->getPathHashSize()], packet->getPathHashSize());
    packet->setPathHashCount(n + 1);

    uint32_t d = getRetransmitDelay(packet);
    // as this propagates outwards, give it lower and lower priority
    return ACTION_RETRANSMIT_DELAYED(packet->getPathHashCount(), d);   // give priority to closer sources, than ones further away
  }
  return ACTION_RELEASE;
}

DispatcherAction Mesh::forwardMultipartDirect(Packet* pkt, uint32_t delay_millis) {
  uint8_t remaining = pkt->payload[0] >> 4;  // num of packets in this multipart sequence still to be sent
  uint8_t type = pkt->payload[0] & 0x0F;

  if (type == PAYLOAD_TYPE_ACK && pkt->payload_len >= 5) {    // a multipart ACK
    Packet tmp;
    tmp.header = pkt->header;
    tmp.rx_cr = pkt->rx_cr;
    tmp.path_len = Packet::copyPath(tmp.path, pkt->path, pkt->path_len);
    tmp.payload_len = pkt->payload_len - 1;
    memcpy(tmp.payload, &pkt->payload[1], tmp.payload_len);

    if (!_tables->wasSeen(&tmp)) {   // don't retransmit!
      _tables->markSeen(&tmp);
      removeSelfFromPath(&tmp);
      routeDirectRecvAcks(&tmp, delay_millis + ((uint32_t)remaining + 1) * 300);  // expect multipart ACKs 300ms apart (x2)
    }
  }
  return ACTION_RELEASE;
}

void Mesh::routeDirectRecvAcks(Packet* packet, uint32_t delay_millis) {
  if (!packet->isMarkedDoNotRetransmit()) {
    uint8_t extra = getExtraAckTransmitCount();
    while (extra > 0) {
      auto a1 = createMultiAck(packet->payload, packet->payload_len, extra);
      if (a1) {
        a1->path_len = Packet::copyPath(a1->path, packet->path, packet->path_len);
        a1->header &= ~PH_ROUTE_MASK;
        a1->header |= ROUTE_TYPE_DIRECT;
        a1->tx_cr = getForwardRxCodingRate() ? packet->rx_cr : 0;   // a fresh packet, so the rate has to be carried over
        sendPacket(a1, 0, delay_millis);
        delay_millis += 300;
      }
      extra--;
    }

    auto a2 = createAck(packet->payload, packet->payload_len);
    if (a2) {
      a2->path_len = Packet::copyPath(a2->path, packet->path, packet->path_len);
      a2->header &= ~PH_ROUTE_MASK;
      a2->header |= ROUTE_TYPE_DIRECT;
      a2->tx_cr = getForwardRxCodingRate() ? packet->rx_cr : 0;   // before the hop retry below, which keeps it
      // like any other relayed unicast: send it again if the next repeater is not heard passing it on. A lost ack makes the
      // sender repeat a message that had already arrived.
      if (_hop_retries_max) trackHopForward(a2, 0, delay_millis, HOP_RELAYED);
      sendPacket(a2, 0, delay_millis);
    }
  }
}

Packet* Mesh::createAdvert(const LocalIdentity& id, const uint8_t* app_data, size_t app_data_len) {
  if (app_data_len > MAX_ADVERT_DATA_SIZE) return NULL;

  Packet* packet = obtainNewPacket();
  if (packet == NULL) {
    MESH_DEBUG_PRINTLN("%s Mesh::createAdvert(): error, packet pool empty", getLogDateTime());
    return NULL;
  }

  packet->header = (PAYLOAD_TYPE_ADVERT << PH_TYPE_SHIFT);  // ROUTE_TYPE_* is set later

  int len = 0;
  memcpy(&packet->payload[len], id.pub_key, PUB_KEY_SIZE); len += PUB_KEY_SIZE;

  uint32_t emitted_timestamp = _rtc->getCurrentTime();
  memcpy(&packet->payload[len], &emitted_timestamp, 4); len += 4;

  uint8_t* signature = &packet->payload[len]; len += SIGNATURE_SIZE;  // will fill this in later

  memcpy(&packet->payload[len], app_data, app_data_len); len += app_data_len;

  packet->payload_len = len;

  {
    uint8_t message[PUB_KEY_SIZE + 4 + MAX_ADVERT_DATA_SIZE];
    int msg_len = 0;
    memcpy(&message[msg_len], id.pub_key, PUB_KEY_SIZE); msg_len += PUB_KEY_SIZE;
    memcpy(&message[msg_len], &emitted_timestamp, 4); msg_len += 4;
    memcpy(&message[msg_len], app_data, app_data_len); msg_len += app_data_len;

    id.sign(signature, message, msg_len);
  }

  return packet;
}

#define MAX_COMBINED_PATH  (MAX_PACKET_PAYLOAD - 2 - CIPHER_BLOCK_SIZE)

Packet* Mesh::createPathReturn(const Identity& dest, const uint8_t* secret, const uint8_t* path, uint8_t path_len, uint8_t extra_type, const uint8_t*extra, size_t extra_len) {
  uint8_t dest_hash[PATH_HASH_SIZE];
  dest.copyHashTo(dest_hash);
  return createPathReturn(dest_hash, secret, path, path_len, extra_type, extra, extra_len);
}

Packet* Mesh::createPathReturn(const uint8_t* dest_hash, const uint8_t* secret, const uint8_t* path, uint8_t path_len, uint8_t extra_type, const uint8_t*extra, size_t extra_len) {
  uint8_t path_hash_size = (path_len >> 6) + 1;
  uint8_t path_hash_count = path_len & 63;

  if (path_hash_count*path_hash_size + extra_len + 5 > MAX_COMBINED_PATH) return NULL;  // too long!!

  Packet* packet = obtainNewPacket();
  if (packet == NULL) {
    MESH_DEBUG_PRINTLN("%s Mesh::createPathReturn(): error, packet pool empty", getLogDateTime());
    return NULL;
  }
  packet->header = (PAYLOAD_TYPE_PATH << PH_TYPE_SHIFT);  // ROUTE_TYPE_* set later

  int len = 0;
  memcpy(&packet->payload[len], dest_hash, PATH_HASH_SIZE); len += PATH_HASH_SIZE;  // dest hash
  len += self_id.copyHashTo(&packet->payload[len]);  // src hash

  {
    int data_len = 0;
    uint8_t data[MAX_PACKET_PAYLOAD];

    data[data_len++] = path_len;
    memcpy(&data[data_len], path, path_hash_count*path_hash_size); data_len += path_hash_count*path_hash_size;
    if (extra_len > 0) {
      data[data_len++] = extra_type;
      memcpy(&data[data_len], extra, extra_len); data_len += extra_len;
    } else {
      // append a timestamp, or random blob (to make packet_hash unique)
      data[data_len++] = 0xFF;  // dummy payload type
      getRNG()->random(&data[data_len], 4); data_len += 4;
    }

    len += Utils::encryptThenMAC(secret, &packet->payload[len], data, data_len);
  }

  packet->payload_len = len;

  return packet;
}

Packet* Mesh::createDatagram(uint8_t type, const Identity& dest, const uint8_t* secret, const uint8_t* data, size_t data_len) {
  if (type == PAYLOAD_TYPE_TXT_MSG || type == PAYLOAD_TYPE_REQ || type == PAYLOAD_TYPE_RESPONSE) {
    if (data_len + CIPHER_MAC_SIZE + CIPHER_BLOCK_SIZE-1 > MAX_PACKET_PAYLOAD) return NULL;
  } else {
    return NULL;  // invalid type
  }

  Packet* packet = obtainNewPacket();
  if (packet == NULL) {
    MESH_DEBUG_PRINTLN("%s Mesh::createDatagram(): error, packet pool empty", getLogDateTime());
    return NULL;
  }
  packet->header = (type << PH_TYPE_SHIFT);  // ROUTE_TYPE_* set later

  int len = 0;
  len += dest.copyHashTo(&packet->payload[len]);  // dest hash
  len += self_id.copyHashTo(&packet->payload[len]);  // src hash
  len += Utils::encryptThenMAC(secret, &packet->payload[len], data, data_len);

  packet->payload_len = len;

  return packet;
}

Packet* Mesh::createAnonDatagram(uint8_t type, const LocalIdentity& sender, const Identity& dest, const uint8_t* secret, const uint8_t* data, size_t data_len) {
  if (type == PAYLOAD_TYPE_ANON_REQ) {
    if (data_len + 1 + PUB_KEY_SIZE + CIPHER_BLOCK_SIZE-1 > MAX_PACKET_PAYLOAD) return NULL;
  } else {
    return NULL;  // invalid type
  }

  Packet* packet = obtainNewPacket();
  if (packet == NULL) {
    MESH_DEBUG_PRINTLN("%s Mesh::createAnonDatagram(): error, packet pool empty", getLogDateTime());
    return NULL;
  }
  packet->header = (type << PH_TYPE_SHIFT);  // ROUTE_TYPE_* set later

  int len = 0;
  if (type == PAYLOAD_TYPE_ANON_REQ) {
    len += dest.copyHashTo(&packet->payload[len]);  // dest hash
    memcpy(&packet->payload[len], sender.pub_key, PUB_KEY_SIZE); len += PUB_KEY_SIZE;  // sender pub_key
  } else {
    // FUTURE:
  }
  len += Utils::encryptThenMAC(secret, &packet->payload[len], data, data_len);

  packet->payload_len = len;

  return packet;
}

Packet* Mesh::createGroupDatagram(uint8_t type, const GroupChannel& channel, const uint8_t* data, size_t data_len) {
  if (!(type == PAYLOAD_TYPE_GRP_TXT || type == PAYLOAD_TYPE_GRP_DATA)) return NULL;   // invalid type
  if (data_len + 1 + CIPHER_BLOCK_SIZE-1 > MAX_PACKET_PAYLOAD) return NULL; // too long

  Packet* packet = obtainNewPacket();
  if (packet == NULL) {
    MESH_DEBUG_PRINTLN("%s Mesh::createGroupDatagram(): error, packet pool empty", getLogDateTime());
    return NULL;
  }
  packet->header = (type << PH_TYPE_SHIFT);  // ROUTE_TYPE_* set later

  int len = 0;
  memcpy(&packet->payload[len], channel.hash, PATH_HASH_SIZE); len += PATH_HASH_SIZE;
  len += Utils::encryptThenMAC(channel.secret, &packet->payload[len], data, data_len);

  packet->payload_len = len;

  return packet;
}

Packet* Mesh::createAck(const uint8_t* ack, uint8_t len) {
  Packet* packet = obtainNewPacket();
  if (packet == NULL) {
    MESH_DEBUG_PRINTLN("%s Mesh::createAck(): error, packet pool empty", getLogDateTime());
    return NULL;
  }
  packet->header = (PAYLOAD_TYPE_ACK << PH_TYPE_SHIFT);  // ROUTE_TYPE_* set later

  memcpy(packet->payload, ack, len);
  packet->payload_len = len;

  return packet;
}

Packet* Mesh::createMultiAck(const uint8_t* ack, uint8_t len, uint8_t remaining) {
  Packet* packet = obtainNewPacket();
  if (packet == NULL) {
    MESH_DEBUG_PRINTLN("%s Mesh::createMultiAck(): error, packet pool empty", getLogDateTime());
    return NULL;
  }
  packet->header = (PAYLOAD_TYPE_MULTIPART << PH_TYPE_SHIFT);  // ROUTE_TYPE_* set later

  packet->payload[0] = (remaining << 4) | PAYLOAD_TYPE_ACK;
  memcpy(&packet->payload[1], ack, len);
  packet->payload_len = 1 + len;

  return packet;
}

Packet* Mesh::createRawData(const uint8_t* data, size_t len) {
  if (len > sizeof(Packet::payload)) return NULL;  // invalid arg

  Packet* packet = obtainNewPacket();
  if (packet == NULL) {
    MESH_DEBUG_PRINTLN("%s Mesh::createRawData(): error, packet pool empty", getLogDateTime());
    return NULL;
  }
  packet->header = (PAYLOAD_TYPE_RAW_CUSTOM << PH_TYPE_SHIFT);  // ROUTE_TYPE_* set later

  memcpy(packet->payload, data, len);
  packet->payload_len = len;

  return packet;
}

Packet* Mesh::createTrace(uint32_t tag, uint32_t auth_code, uint8_t flags) {
  Packet* packet = obtainNewPacket();
  if (packet == NULL) {
    MESH_DEBUG_PRINTLN("%s Mesh::createTrace(): error, packet pool empty", getLogDateTime());
    return NULL;
  }
  packet->header = (PAYLOAD_TYPE_TRACE << PH_TYPE_SHIFT);  // ROUTE_TYPE_* set later

  memcpy(packet->payload, &tag, 4);
  memcpy(&packet->payload[4], &auth_code, 4);
  packet->payload[8] = flags;
  packet->payload_len = 9;  // NOTE: path will be appended to payload[] later

  return packet;
}

void Mesh::answerPing(const Packet* packet, const PingRequest& req, uint8_t node_type, const char* name,
                      uint8_t fw_ver, PingRateLimiter& limiter) {
  if (!pingShouldRespond(req, node_type, (uint8_t)_rng->nextInt(0, 256))) return;
  if (!limiter.allow(_rtc->getCurrentTime())) return;

  PingResponse r;
  memset(&r, 0, sizeof(r));
  r.node_type = node_type;
  r.snr_x4 = packet->_snr;
  r.tag = req.tag;
  r.fw_ver = fw_ver;
  memcpy(r.pubkey_prefix, self_id.pub_key, sizeof(r.pubkey_prefix));
  if (name) strncpy(r.name, name, PING_MAX_NAME);

  uint8_t buf[PING_RESP_MIN_LEN + PING_MAX_NAME];
  size_t n = pingEncodeResponse(r, buf);
  Packet* resp = createControlData(buf, n);
  if (resp == NULL) return;

  // straight back to whoever asked (they are in range, or we would not have heard them), after a random delay
  sendZeroHop(resp, pingResponseDelayMs(req, _rng->nextInt(0, 60000)));
}

Packet* Mesh::createControlData(const uint8_t* data, size_t len) {
  if (len > sizeof(Packet::payload)) return NULL;  // invalid arg

  Packet* packet = obtainNewPacket();
  if (packet == NULL) {
    MESH_DEBUG_PRINTLN("%s Mesh::createControlData(): error, packet pool empty", getLogDateTime());
    return NULL;
  }
  packet->header = (PAYLOAD_TYPE_CONTROL << PH_TYPE_SHIFT);  // ROUTE_TYPE_* set later

  memcpy(packet->payload, data, len);
  packet->payload_len = len;

  return packet;
}

void Mesh::sendFlood(Packet* packet, uint32_t delay_millis, uint8_t path_hash_size) {
  if (packet->getPayloadType() == PAYLOAD_TYPE_TRACE) {
    MESH_DEBUG_PRINTLN("%s Mesh::sendFlood(): TRACE type not suspported", getLogDateTime());
    return;
  }
  if (path_hash_size == 0 || path_hash_size > 3) {
    MESH_DEBUG_PRINTLN("%s Mesh::sendFlood(): invalid path_hash_size", getLogDateTime());
    return;
  }

  packet->header &= ~PH_ROUTE_MASK;
  packet->header |= ROUTE_TYPE_FLOOD;
  packet->setPathHashSizeAndCount(path_hash_size, 0);

  _tables->markSeen(packet); // mark this packet as already sent in case it is rebroadcast back to us

  uint8_t pri;
  if (packet->getPayloadType() == PAYLOAD_TYPE_PATH) {
    pri = 2;
  } else if (packet->getPayloadType() == PAYLOAD_TYPE_ADVERT) {
    pri = 3;   // de-prioritie these
  } else {
    pri = 1;
  }
  sendPacket(packet, pri, delay_millis);
}

void Mesh::sendFlood(Packet* packet, uint16_t* transport_codes, uint32_t delay_millis, uint8_t path_hash_size) {
  if (packet->getPayloadType() == PAYLOAD_TYPE_TRACE) {
    MESH_DEBUG_PRINTLN("%s Mesh::sendFlood(): TRACE type not suspported", getLogDateTime());
    return;
  }
  if (path_hash_size == 0 || path_hash_size > 3) {
    MESH_DEBUG_PRINTLN("%s Mesh::sendFlood(): invalid path_hash_size", getLogDateTime());
    return;
  }

  packet->header &= ~PH_ROUTE_MASK;
  packet->header |= ROUTE_TYPE_TRANSPORT_FLOOD;
  packet->transport_codes[0] = transport_codes[0];
  packet->transport_codes[1] = transport_codes[1];
  packet->setPathHashSizeAndCount(path_hash_size, 0);

  _tables->markSeen(packet); // mark this packet as already sent in case it is rebroadcast back to us

  uint8_t pri;
  if (packet->getPayloadType() == PAYLOAD_TYPE_PATH) {
    pri = 2;
  } else if (packet->getPayloadType() == PAYLOAD_TYPE_ADVERT) {
    pri = 3;   // de-prioritie these
  } else {
    pri = 1;
  }
  sendPacket(packet, pri, delay_millis);
}

// Remember an envelope we have just passed on, so we can send it again if the next repeater is not heard passing it along. The next hop's
// copy has the ttl one lower than ours, and the same identity (the identity leaves the ttl out).
void Mesh::trackRoutedForward(const Packet* pkt, uint32_t delay_millis) {
  if (pkt->payload_len < 2 || pkt->payload[1] == 0) return;
  uint8_t hash[MAX_HASH_SIZE];
  routedIdentity(pkt->payload, pkt->payload_len, hash);
  uint8_t raw[MAX_TRANS_UNIT];
  uint8_t len = pkt->writeTo(raw);
  _hop_retry.track(hash, pkt->payload[1] - 1, raw, len, 0, _ms->getMillis() + delay_millis + hopWaitMillis(len));
}

DispatcherAction Mesh::onRoutedPacket(Packet* pkt) {
  RoutedEnvelope e;
  if (!routedDecode(pkt->payload, pkt->payload_len, e)) return ACTION_RELEASE;

  if (_hop_retries_max && _hop_retry.count() > 0) {   // is this the next repeater passing along an envelope we sent on?
    uint8_t h[MAX_HASH_SIZE];
    routedIdentity(pkt->payload, pkt->payload_len, h);
    if (_hop_retry.overheard(h, e.ttl)) n_hop_acks++;
  }

  // only the repeater named as the next hop acts on it
  if (pkt->getPathHashCount() != 1 || !self_id.isHashMatch(pkt->path, pkt->getPathHashSize())) return ACTION_RELEASE;
  if (!allowPacketForward(pkt) || _tables->wasSeen(pkt)) return ACTION_RELEASE;
  _tables->markSeen(pkt);

  RoutedDecision d;
  if (!routedDecision(e, d)) return ACTION_RELEASE;

  switch (d.action) {
    case ROUTED_DELIVER: {
      Packet* inner = obtainNewPacket();
      if (inner == NULL) return ACTION_RELEASE;
      if (!inner->readFrom(e.inner, e.inner_len)) {
        releasePacket(inner);
        return ACTION_RELEASE;
      }
      n_routed_delivered++;
      sendZeroHop(inner, getDirectRetransmitDelay(inner));   // the destination is one of ours: it hears this repeater directly
      return ACTION_RELEASE;
    }
    case ROUTED_FORWARD: {
      uint8_t ph = pkt->getPathHashSize();
      if (ph > ROUTED_MAX_HASH) return ACTION_RELEASE;
      routedRewrite(pkt->path, ph, pkt->payload, d);   // the next hop, as a path hash of the packet's size; one less ttl
      n_routed_fwd++;
      uint32_t delay = getDirectRetransmitDelay(pkt);
      if (_hop_retries_max && !d.next_is_dest) trackRoutedForward(pkt, delay);   // the destination's home does not pass it on: nothing to hear
      return ACTION_RETRANSMIT_DELAYED(0, delay);   // routed traffic goes first
    }
    default:
      n_routed_dropped++;
      return ACTION_RELEASE;
  }
}

bool Mesh::canSendRouted(uint8_t* hash, uint8_t& hsize) {
  uint32_t now = nowSeconds();
  return _entry.get(hash, hsize, now) && _routing_seen.seen(hash, hsize, now);
}

bool Mesh::sendRouted(Packet* inner, const uint8_t* dest_home, uint8_t dest_hsize, uint32_t delay_millis) {
  uint8_t entry[ROUTED_MAX_HASH];
  uint8_t es;
  if (!canSendRouted(entry, es) || dest_hsize < 1) return false;
  uint8_t h = es < dest_hsize ? es : dest_hsize;   // the envelope names both homes with the same number of bytes

  inner->header &= ~PH_ROUTE_MASK;
  inner->header |= ROUTE_TYPE_DIRECT;
  inner->path_len = 0;
  uint8_t raw[MAX_TRANS_UNIT];
  uint8_t raw_len = inner->writeTo(raw);

  uint8_t body[MAX_PACKET_PAYLOAD];
  int n = routedEncode(body, h, ROUTED_DEFAULT_TTL, dest_home, entry, raw, raw_len);
  if (n == 0) return false;                         // too big to wrap: the caller sends it the usual way

  Packet* outer = obtainNewPacket();
  if (outer == NULL) return false;
  outer->header = ROUTE_TYPE_DIRECT | (PAYLOAD_TYPE_ROUTED << PH_TYPE_SHIFT);
  outer->path_len = ((es - 1) << 6) | 1;           // one hash of es bytes: the nearest repeater
  memcpy(outer->path, entry, es);
  memcpy(outer->payload, body, n);
  outer->payload_len = n;

  releasePacket(inner);
  _tables->markSeen(outer);
  n_routed_sent++;
  sendPacket(outer, 0, delay_millis);
  return true;
}

void Mesh::sendDirect(Packet* packet, const uint8_t* path, uint8_t path_len, uint32_t delay_millis) {
  packet->header &= ~PH_ROUTE_MASK;
  packet->header |= ROUTE_TYPE_DIRECT;

  uint8_t pri;
  if (packet->getPayloadType() == PAYLOAD_TYPE_TRACE) {   // TRACE packets are different
    // for TRACE packets, path is appended to end of PAYLOAD. (path is used for SNR's)
    memcpy(&packet->payload[packet->payload_len], path, path_len);  // NOTE: path_len here can be > 64, and NOT in the new scheme
    packet->payload_len += path_len;

    packet->path_len = 0;
    pri = 5;   // maybe make this configurable
  } else {
    packet->path_len = Packet::copyPath(packet->path, path, path_len);
    if (packet->getPayloadType() == PAYLOAD_TYPE_PATH) {
      pri = 1;   // slightly less priority
    } else {
      pri = 0;
    }
  }
  _tables->markSeen(packet); // mark this packet as already sent in case it is rebroadcast back to us
  if (_hop_retries_max && packet->getPayloadType() != PAYLOAD_TYPE_TRACE) trackHopForward(packet, pri, delay_millis);
  sendPacket(packet, pri, delay_millis);
}

void Mesh::sendZeroHop(Packet* packet, uint32_t delay_millis) {
  packet->header &= ~PH_ROUTE_MASK;
  packet->header |= ROUTE_TYPE_DIRECT;

  packet->path_len = 0;  // path_len of zero means Zero Hop

  _tables->markSeen(packet); // mark this packet as already sent in case it is rebroadcast back to us

  sendPacket(packet, 0, delay_millis);
}

void Mesh::sendZeroHop(Packet* packet, uint16_t* transport_codes, uint32_t delay_millis) {
  packet->header &= ~PH_ROUTE_MASK;
  packet->header |= ROUTE_TYPE_TRANSPORT_DIRECT;
  packet->transport_codes[0] = transport_codes[0];
  packet->transport_codes[1] = transport_codes[1];

  packet->path_len = 0;  // path_len of zero means Zero Hop

  _tables->markSeen(packet); // mark this packet as already sent in case it is rebroadcast back to us

  sendPacket(packet, 0, delay_millis);
}

}