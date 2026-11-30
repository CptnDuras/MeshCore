#pragma once

#include <stdint.h>

namespace mesh {

// LoRa coding rates are written 4/5 to 4/8; this code carries the x of 4/x (5 to 8), and 0 for "not known".
// Pure functions, kept apart from the radio drivers so they can be tested on a computer.

/** The rate bits a chip reports for a received header (1 to 4 for 4/5 to 4/8) as the x of 4/x, or 0 if they are anything else. */
inline uint8_t codingRateFromHeader(uint8_t raw) {
  return (raw >= 1 && raw <= 4) ? (uint8_t)(raw + 4) : 0;
}

inline bool isValidCodingRate(uint8_t cr) { return cr >= 5 && cr <= 8; }

/**
 * Air-time of a packet at coding rate `cr`, given its air-time `at_cfg` at the configured rate `cr_cfg`. The payload grows with the
 * rate and the preamble and header do not, so scaling the whole time is a slight over-estimate, which is the safe side for time-outs.
 * Unchanged when either rate is unknown or they are the same.
 */
inline uint32_t scaleAirtimeForCodingRate(uint32_t at_cfg, uint8_t cr_cfg, uint8_t cr) {
  if (!isValidCodingRate(cr_cfg) || !isValidCodingRate(cr) || cr == cr_cfg) return at_cfg;
  return (uint32_t)(((uint64_t)at_cfg * cr + cr_cfg - 1) / cr_cfg);
}

/**
 * Which rate the modem should be at for the next send, given the configured rate and the rate asked for (0 = none): what was asked
 * for when valid, else the configured rate. A rate of 0 means the radio cannot change rate, so the modem is left alone.
 */
inline uint8_t codingRateToSend(uint8_t cr_cfg, uint8_t cr_asked) {
  if (!isValidCodingRate(cr_cfg)) return 0;
  return isValidCodingRate(cr_asked) ? cr_asked : cr_cfg;
}

}
