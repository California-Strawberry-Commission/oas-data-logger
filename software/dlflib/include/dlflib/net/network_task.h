#pragma once

#include <Arduino.h>
#include <WiFi.h>

#include <functional>

#include "dlflib/net/job_queue.h"

namespace dlf::net {

/**
 * A single FreeRTOS task that runs network jobs one at a time, in priority
 * order.
 *
 * TLS sessions use significant heap memory (~44KB), so all HTTP(S) work in the
 * application should run as a job here rather than on its own task.
 *
 * Jobs only run while Wi-Fi is connected, and jobs that become due while Wi-Fi
 * is down stay pending and run (in priority order) once Wi-Fi reconnects.
 *
 * Note that a job runs to completion and is not preempted, so a long piece of
 * work should be split into steps, with each step rescheduling the job, so that
 * higher-priority jobs can run in between.
 */
class NetworkTask {
 public:
  using JobFn = std::function<bool()>;
  static constexpr uint32_t WAIT_FOREVER{UINT32_MAX};

  static NetworkTask& instance() {
    static NetworkTask networkTask;
    return networkTask;
  }

  NetworkTask(const NetworkTask&) = delete;
  NetworkTask& operator=(const NetworkTask&) = delete;

  /**
   * Start the task. Safe to call more than once; later calls do nothing.
   *
   * @return Whether the task is running.
   */
  bool begin(uint32_t stackSize = 8192, UBaseType_t priority = 2);

  /**
   * Register a job. The job is idle until scheduled.
   *
   * @param name Name for logging. Must outlive the task (e.g. a literal).
   * @param priority Lower numbers run first.
   * @param maxDeferMs Once the job has been due for at least this long, it runs
   * ahead of higher-priority jobs. 0 means never.
   * @param fn Runs on the network task. Returns whether it succeeded.
   * @return Job id, or -1 on failure.
   */
  int registerJob(const char* name, uint8_t priority, uint32_t maxDeferMs,
                  JobFn fn);

  /**
   * Make a job pending, due in delayMs. If it is already pending, the earlier
   * due time is kept.
   */
  void scheduleJob(int jobId, uint32_t delayMs = 0);

  /**
   * Make a job idle. Does not stop it if it is running.
   */
  void cancelJob(int jobId);

  /**
   * Block until the network task is idle (no job is running, and either no job
   * is due or Wi-Fi is not connected). Jobs scheduled for later do not count.
   *
   * Use before sleeping, to let pending network work finish. Note that this
   * returns right away if Wi-Fi is not connected, or drops while waiting.
   *
   * Must not be called from the network task itself.
   *
   * @param timeoutMs Max time to wait
   * @return Whether the task became idle within timeoutMs. False if called
   * from the network task.
   */
  bool waitUntilIdle(uint32_t timeoutMs = WAIT_FOREVER);

  bool isWifiReady() const { return wifiReady_; }

 private:
  NetworkTask();

  static void taskEntry(void* arg);
  void run();
  void onWifiEvent(WiFiEvent_t event, WiFiEventInfo_t info);
  void notify();
  bool isIdle() const;
  // Wakes waitUntilIdle() callers to re-check whether the task is idle
  void signalStateChanged();

  JobQueue queue_;
  bool running_{false};
  JobFn fns_[JobQueue::MAX_JOBS];
  // Mutex to protect queue_ and running_
  SemaphoreHandle_t mutex_{nullptr};
  TaskHandle_t taskHandle_{nullptr};
  EventGroupHandle_t stateEvents_{nullptr};
  volatile bool wifiReady_{false};
};

}  // namespace dlf::net
