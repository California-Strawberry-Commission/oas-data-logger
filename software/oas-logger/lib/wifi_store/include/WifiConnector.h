#pragma once

#include <WiFiManager.h>
#include <WiFiMulti.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <stdint.h>

#include <atomic>

#include "WifiStore.h"

namespace wifi_store {

constexpr uint32_t BACKOFF_SECS[]{0, 60, 120, 300};
constexpr size_t BACKOFF_STEPS{sizeof(BACKOFF_SECS) / sizeof(BACKOFF_SECS[0])};

constexpr uint32_t BOOT_CONNECT_TIMEOUT_MS{15000};
constexpr uint32_t RETRY_CONNECT_TIMEOUT_MS{8000};
constexpr uint32_t RECONNECT_WAIT_MS{4000};
constexpr uint32_t PORTAL_CONNECT_TIMEOUT_SECS{20};

// Long enough to cover a scan plus RECONNECT_WAIT_MS and
// RETRY_CONNECT_TIMEOUT_MS.
constexpr uint32_t BLOCKING_POLL_TIMEOUT_MS{20000};

constexpr uint32_t POLL_TASK_STACK_BYTES{4096};
constexpr UBaseType_t POLL_TASK_PRIORITY{2};

// Owns the credential store, the config portal and AP selection.
class WifiConnector {
 public:
  WifiConnector();

  // Loads stored networks, adopts a pre-multi-AP credential if that is all
  // the device has, then connects to the strongest network in range. Opens
  // the config portal when nothing is stored, or when nothing could be
  // reached and portalOnFailure is set. Also starts the poll task.
  bool connect(bool portalOnFailure = false);

  // Asks the poll task to reconnect to the strongest stored network in range,
  // and reports whether the device is connected.
  //
  // Non-blocking (the default) returns straight away, and only starts an
  // attempt once the backoff interval has elapsed.
  //
  // Blocking starts an attempt regardless of backoff and waits up to
  // timeoutMs for it to finish.
  bool poll(bool blocking = false,
            uint32_t timeoutMs = BLOCKING_POLL_TIMEOUT_MS);

  // Pushes the next poll attempt half an interval out, to keep WiFi retries
  // from staying phase-locked with SD flushes.
  void staggerNextAttempt();

  // Clears every stored network, both in NVS and in WiFiManager's own
  // config. Callers are expected to reboot afterwards, since WiFiMulti has no
  // way to drop the copy it holds in RAM. Waits for any attempt already
  // running on the poll task.
  bool clearCredentials();

  bool isConnected() const;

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

  // Creates the poll task and its event group. False if either could not be
  // allocated
  bool startPollTask();

  // Waits on a notification from poll(), runs one attempt, then reports it
  // finished.
  static void pollTaskEntry(void* arg);

  // Quick retry of the current AP on the first step,
  // then a scan across the stored networks. Runs on the poll task only, and
  // advances the backoff ladder when it fails.
  void runAttempt();

  uint32_t currentIntervalMs() const {
    return BACKOFF_SECS[backoffStep_] * 1000;
  }

  WifiStore store_;
  WiFiManager manager_;
  WiFiMulti multi_;
  // Written by runAttempt() under the mutex, read by poll() and
  // staggerNextAttempt() on the loop task without the mutex.
  std::atomic<size_t> backoffStep_{0};
  unsigned long lastAttemptMs_{0};

  SemaphoreHandle_t mutex_{nullptr};
  TaskHandle_t pollTask_{nullptr};
  EventGroupHandle_t pollEventGroup_{nullptr};
  std::atomic<bool> attemptInFlight_{false};
};

}  // namespace wifi_store
