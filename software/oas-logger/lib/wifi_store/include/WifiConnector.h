#pragma once

#include <WiFiManager.h>
#include <WiFiMulti.h>
#include <stdint.h>

#include "WifiStore.h"

namespace wifi_store {

constexpr uint32_t BACKOFF_SECS[]{0, 60, 120, 300};
constexpr size_t BACKOFF_STEPS{sizeof(BACKOFF_SECS) / sizeof(BACKOFF_SECS[0])};

constexpr uint32_t BOOT_CONNECT_TIMEOUT_MS{15000};
constexpr uint32_t RETRY_CONNECT_TIMEOUT_MS{8000};
constexpr uint32_t RECONNECT_WAIT_MS{4000};
constexpr uint32_t PORTAL_CONNECT_TIMEOUT_SECS{20};

// Owns the credential store, the config portal and AP selection.
class WifiConnector {
 public:
  // Loads stored networks, adopts a pre-multi-AP credential if that is all
  // the device has, then connects to the strongest network in range. Opens
  // the config portal when nothing is stored, or when nothing could be
  // reached and portalOnFailure is set.
  bool connect(bool portalOnFailure = false);

  // Reconnects to the strongest stored network in range, subject to the
  // backoff ladder. Pass force to attempt immediately regardless of backoff.
  void poll(bool force = false);

  // Pushes the next poll attempt half an interval out, to keep WiFi retries
  // from staying phase-locked with SD flushes.
  void staggerNextAttempt();

  // Clears every stored network, both in NVS and in WiFiManager's own
  // config. Callers are expected to reboot afterwards, since WiFiMulti has no
  // way to drop the copy it holds in RAM.
  bool clearCredentials();

  bool isConnected() const;
  size_t knownNetworkCount() const { return store_.count(); }

 private:
  // Appends SSID/password fields for the remaining slots to the config portal,
  // so every network can be entered in one session.
  // Sets manager.setBreakAfterConfig(true), so the portal keeps what was
  // entered even when it cannot reach the network in the main form.
  void attachPortalFields();

  // Reads the portal's own form plus the fields added by attachPortalFields(),
  // into the store and persists it. Blank fields are skipped, and malformed
  // ones are rejected by WifiStore::add(). Returns how many networks were
  // added or updated
  size_t savePortalFields();

  // Mirrors the stored networks into WiFiMulti, which holds its AP list in RAM
  // only. A network WiFiMulti rejects is logged and cannot be connected to.
  void loadKnownNetworks();
  uint32_t currentIntervalMs() const {
    return BACKOFF_SECS[backoffStep_] * 1000;
  }

  WifiStore store_;
  WiFiManager manager_;
  WiFiMulti multi_;
  size_t backoffStep_{0};
  unsigned long lastAttemptMs_{0};
};

}  // namespace wifi_store
