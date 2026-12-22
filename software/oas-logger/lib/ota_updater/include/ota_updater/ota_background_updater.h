#pragma once

#include <Arduino.h>

#include "ota_updater/ota_updater.h"

namespace ota {

/**
 * Runs OtaUpdater as a dlf::net::NetworkTask job. Whenever WiFi is connected,
 * it checks for an update and, if one is available, downloads and verifies it
 * into the inactive OTA partition and sets it as the boot partition, without
 * rebooting. The new firmware is installed on the next boot. Once an update is
 * staged, no further attempts are made.
 *
 * An interrupted download leaves the boot partition unchanged, so it is safe
 * to reset or deep sleep at any time.
 */
class OtaBackgroundUpdater {
 public:
  using ResultCallback = void (*)(const OtaUpdater::UpdateResult& result);

  struct Options {
    // Delay before retrying after a failed check or download.
    uint32_t retryIntervalMs{5 * 60 * 1000};
    // Delay before checking again after finding the firmware up to date.
    uint32_t recheckIntervalMs{6 * 60 * 60 * 1000};
    // Called from the network task after each update attempt. May be
    // nullptr.
    ResultCallback onResult{nullptr};
    // dlf::net::NetworkTask job priority (lower runs first)
    uint8_t priority{30};
    // Delay before the first attempt.
    uint32_t initialDelayMs{0};
    // Once an attempt has been due for this long, it runs ahead of
    // higher-priority network jobs. 0 means never.
    uint32_t maxDeferMs{0};
  };

  explicit OtaBackgroundUpdater(const OtaUpdater::Config& cfg,
                                const Options& opts);

  OtaBackgroundUpdater(const OtaBackgroundUpdater&) = delete;
  OtaBackgroundUpdater& operator=(const OtaBackgroundUpdater&) = delete;

  /**
   * Register the update job with the network task (starting it if needed) and
   * schedule the first attempt.
   *
   * @return Whether the job was registered (or already was).
   */
  bool begin();

 private:
  OtaUpdater updater_;
  Options options_;
  int jobId_{-1};

  // Runs on the network task
  bool jobFn();
};

}  // namespace ota
