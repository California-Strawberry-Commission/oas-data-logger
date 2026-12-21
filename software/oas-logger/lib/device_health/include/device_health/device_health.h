#pragma once

#include <Arduino.h>

/**
 * Device health reporting. Periodically POSTs a signed heartbeat to the server
 * with firmware build, why the device last reset (including a crash summary
 * from the core dump partition after a panic), heap, RSSI and any Wi-Fi
 * disconnects since the last heartbeat.
 *
 * Usage:
 * - Call begin() once, early in setup().
 * - Call restart() instead of ESP.restart(), so the reason gets reported.
 * - Optionally call requestHeartbeat() before deep sleep, then wait for it
 *   with dlf::net::NetworkTask::waitUntilIdle().
 */
namespace device_health {

// Why the firmware restarted itself. Reported alongside ESP_RST_SW, which
// esp_reset_reason() returns for any ESP.restart().
enum class AppResetReason : uint8_t {
  NONE = 0,
  ERROR_STATE = 1,
  WIFI_RESET_BUTTON = 2,
};

struct Config {
  char endpoint[128]{0};
  char deviceId[13]{0};
  char deviceSecret[65]{0};
  // PEM-encoded CA certificate. If nullptr, certificate validation is skipped
  // (insecure).
  const char* caCert{nullptr};
  int firmwareBuild{0};
  char deviceType[16]{0};  // "V0" or "V1"
  char otaChannel[16]{0};  // "STABLE" or "BETA"
  // Returns the current application state. Called from the network task. May
  // be nullptr.
  int (*state)(){nullptr};
  uint32_t intervalMs{5 * 60 * 1000};
  // dlf::net::NetworkTask job priority (lower runs first)
  uint8_t priority{10};
  // Once a heartbeat has been due for this long, it runs ahead of
  // higher-priority network jobs. 0 means never.
  uint32_t maxDeferMs{5 * 60 * 1000};
  // Request timeout
  uint32_t timeoutMs{10 * 1000};
};

/**
 * Records why the device reset, reads any crash summary, starts tracking Wi-Fi
 * disconnects and registers the heartbeat job with dlf::net::NetworkTask
 * (starting the network task if needed). A heartbeat is sent whenever
 * Wi-Fi connects, and every intervalMs while connected.
 *
 * Call once, as early in setup() as possible.
 *
 * @return Whether the heartbeat job was registered (or already was).
 */
bool begin(const Config& config);

/**
 * Record why the firmware is restarting, then restart.
 */
void restart(AppResetReason reason);

/**
 * Queue a heartbeat to be sent as soon as possible (once Wi-Fi is connected
 * and any higher-priority network jobs are done). Does not block. To wait for
 * it, use dlf::net::NetworkTask::waitUntilIdle().
 */
void requestHeartbeat();

}  // namespace device_health
