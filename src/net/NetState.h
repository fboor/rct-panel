// Wi-Fi up/down transitions, in one number.
//
// The RCT driver keeps its TCP socket between polls and drops it when the
// network under the socket changes. The app closes on the first IO error, but a
// socket from before a Wi-Fi drop is dead without one, so this has to be seen
// from the Wi-Fi side.
//
// Sampling WiFi.status() only at the poll (every 10 s) would miss a drop that
// recovered inside that interval, and the old socket would be kept. main.cpp
// therefore samples at 1 Hz, and the driver reads the counter at each poll.
//
// SPDX-License-Identifier: MIT
#ifndef RCT_PANEL_NET_STATE_H
#define RCT_PANEL_NET_STATE_H

#include <Arduino.h>
#include <WiFi.h>

// One counter for every translation unit: an inline function's static object is
// shared, a plain file-static would not be.
inline uint32_t &netLinkGenerationRef() {
  static uint32_t generation = 0;
  return generation;
}

// Sample WiFi.status(), at most once a second unless forced. Every transition
// in either direction bumps the counter; the first sample counts as a
// transition from "unknown", so nothing that happened before boot is reported
// as a change. The driver forces a sample at each poll, so it never compares a
// value that is up to a second old.
inline void netWatchLink(bool force = false) {
  static uint32_t lastMs = 0;
  static int8_t lastUp = -1;
  const uint32_t now = millis();
  if (!force && lastMs != 0 && (uint32_t)(now - lastMs) < 1000) {
    return;
  }
  lastMs = now;
  const int8_t up = (WiFi.status() == WL_CONNECTED) ? 1 : 0;
  if (up == lastUp) {
    return;
  }
  lastUp = up;
  netLinkGenerationRef()++;
}

inline uint32_t netLinkGeneration() { return netLinkGenerationRef(); }

#endif // RCT_PANEL_NET_STATE_H
