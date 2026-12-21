#pragma once

#include <Arduino.h>
#include <WiFi.h>
#include <dlflib/auth/request_signer.h>
#include <dlflib/dlf_logfile.h>

#include "EzLog.h"
#include "device_health/device_health.h"
#include "device_health/event_log.h"

namespace device_health {

/**
 * Sends heartbeats as a dlf::net::NetworkTask job, when begun, whenever Wi-Fi
 * connects, and every intervalMs while connected.
 *
 * Also records Wi-Fi disconnects, file write issues and recent ERROR log
 * lines (in RTC memory, so they survive software resets and panics). Reported
 * events and the core dump are cleared only once the server acknowledges a
 * heartbeat.
 */
class HeartbeatClient {
 public:
  explicit HeartbeatClient(const Config& cfg);
  // Must outlive the network task, which calls into it
  ~HeartbeatClient() = default;

  HeartbeatClient(const HeartbeatClient&) = delete;
  HeartbeatClient& operator=(const HeartbeatClient&) = delete;

  /**
   * Register the heartbeat job and start handling Wi-Fi events, dlflib file
   * write issues and ezlog ERROR lines. Call once.
   *
   * @return Whether the job was registered.
   */
  bool begin();

  /**
   * Queue a heartbeat to be sent as soon as possible (once Wi-Fi is connected
   * and any higher-priority network jobs are done). Does not block. To wait
   * for it, use dlf::net::NetworkTask::waitUntilIdle().
   */
  void requestNow();

 private:
  Config config_;
  dlf::auth::RequestSigner signer_;
  int jobId_{-1};
  WifiDisconnectLog disconnectLog_;
  // Guards disconnectLog_, which is written from the WiFi event task
  portMUX_TYPE disconnectLogMux_ = portMUX_INITIALIZER_UNLOCKED;
  FileWriteIssueLog fileWriteIssueLog_;
  // Guards fileWriteIssueLog_, which is written from dlflib's flusher tasks
  portMUX_TYPE fileWriteIssueLogMux_ = portMUX_INITIALIZER_UNLOCKED;
  LogLineLog logLineLog_;
  // Guards logLineLog_, which is written from any task that logs
  portMUX_TYPE logLineLogMux_ = portMUX_INITIALIZER_UNLOCKED;
  // Log lines peeked for the heartbeat being sent, since it may be too large
  // for the network task's stack
  LogLineEvent logLinesToSend_[LogLineLog::CAPACITY];
  volatile bool wifiConnected_{false};

  void onWiFiEvent(WiFiEvent_t event, WiFiEventInfo_t info);
  // Called from dlflib's flusher tasks, so must not block
  void recordFileWriteIssue(const dlf::FileWriteIssue& issue);
  // Called from ezlog on any task that logs, so must not block or log
  void recordLogLine(ezlog::Level level, const char* file, uint16_t line,
                     const char* msg);
  // Sends a heartbeat. Runs on the network task.
  bool jobFn();
};

}  // namespace device_health
