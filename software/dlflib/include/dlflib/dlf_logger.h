#pragma once

#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include <chrono>
#include <vector>

#include "dlflib/components/component.h"
#include "dlflib/components/uploader_component.h"
#include "dlflib/datastream/event_stream.h"
#include "dlflib/datastream/polled_stream.h"
#include "dlflib/dlf_logfile.h"
#include "dlflib/dlf_run.h"
#include "dlflib/dlf_types.h"
#include "dlflib/util/util.h"

#define POLL(type_name)                                                        \
  DLFLogger& poll(                                                             \
      type_name& value, const char* id,                                        \
      std::chrono::microseconds sampleInterval,                                \
      std::chrono::microseconds phase = std::chrono::microseconds::zero(),     \
      const char* notes = nullptr, SemaphoreHandle_t mutex = nullptr) {        \
    return pollInternal(Encodable(value, #type_name), id, sampleInterval,      \
                        phase, notes, mutex);                                  \
  }                                                                            \
  DLFLogger& poll(type_name& value, const char* id,                            \
                  std::chrono::microseconds sampleInterval, const char* notes, \
                  SemaphoreHandle_t mutex = nullptr) {                         \
    return pollInternal(Encodable(value, #type_name), id, sampleInterval,      \
                        std::chrono::microseconds::zero(), notes, mutex);      \
  }                                                                            \
  DLFLogger& poll(type_name& value, const char* id,                            \
                  std::chrono::microseconds sampleInterval,                    \
                  SemaphoreHandle_t mutex) {                                   \
    return pollInternal(Encodable(value, #type_name), id, sampleInterval,      \
                        std::chrono::microseconds::zero(), nullptr, mutex);    \
  }

#define WATCH(type_name)                                                  \
  DLFLogger& watch(type_name& value, const char* id,                      \
                   const char* notes = nullptr,                           \
                   SemaphoreHandle_t mutex = nullptr) {                   \
    return watchInternal(Encodable(value, #type_name), id, notes, mutex); \
  }

#define MAX_ACTIVE_RUNS 1

namespace dlf {

// 0 is error, > 0 is valid handle
using run_handle_t = int;

class DLFLogger : public dlf::components::Component,
                  public dlf::components::ComponentRegistry {
 public:
  enum LoggerEvents : uint32_t { RUN_COMPLETE = 1 };

  DLFLogger(fs::FS& fs, const char* fsDir = "/");
  ~DLFLogger() override;

  bool begin() override;

  run_handle_t startRun(
      const Encodable& meta,
      std::chrono::microseconds tickRate = std::chrono::milliseconds(100));

  void stopRun(run_handle_t h);

  WATCH(uint8_t)
  WATCH(uint16_t)
  WATCH(uint32_t)
  WATCH(uint64_t)
  WATCH(int8_t)
  WATCH(int16_t)
  WATCH(int32_t)
  WATCH(int64_t)
  WATCH(bool)
  WATCH(double)
  WATCH(float)

  POLL(uint8_t)
  POLL(uint16_t)
  POLL(uint32_t)
  POLL(uint64_t)
  POLL(int8_t)
  POLL(int16_t)
  POLL(int32_t)
  POLL(int64_t)
  POLL(bool)
  POLL(double)
  POLL(float)

  DLFLogger& syncTo(const char* endpoint, const char* deviceUid,
                    const dlf::components::UploaderComponent::Options& options);

  void waitForSyncCompletion();

  /**
   * Whether the uploader has finished its first sync pass since boot. True if
   * there is no uploader component.
   */
  bool isInitialSyncComplete();

  EventBits_t waitForRunComplete(TickType_t ticksToWait = portMAX_DELAY) {
    if (!loggerEventGroup_) {
      return 0;
    }
    return xEventGroupWaitBits(loggerEventGroup_, RUN_COMPLETE, pdTRUE, pdTRUE,
                               ticksToWait);
  }

  /**
   * Whether any run is active.
   */
  bool hasActiveRun();

  /**
   * Calls fn(Run&) for each active run while holding runsMutex_, so the run
   * cannot be stopped while fn runs. fn must not start or stop runs.
   */
  template <typename F>
  void forEachActiveRun(F&& fn) {
    dlf::util::MutexLock lock{runsMutex_};
    for (auto& run : runs_) {
      if (run) {
        fn(*run);
      }
    }
  }

 private:
  DLFLogger& watchInternal(const Encodable& value, const char* id,
                           const char* notes,
                           SemaphoreHandle_t mutex = nullptr);

  DLFLogger& pollInternal(const Encodable& value, const char* id,
                          std::chrono::microseconds sampleInterval,
                          std::chrono::microseconds phase, const char* notes,
                          SemaphoreHandle_t mutex = nullptr);

  run_handle_t getAvailableHandle();

  void prune();

  // ComponentRegistry
  dlf::components::Component* findById(size_t id) const override;

  template <typename T>
  T* addComponent(std::unique_ptr<T> component) {
    static_assert(std::is_base_of<dlf::components::Component, T>::value,
                  "T must derive from Component");
    if (!component) {
      return nullptr;
    }

    component->setRegistry(this);
    component->setId(dlf::util::hashType<T>());

    T* raw = component.get();
    components_.push_back(std::move(component));
    return raw;
  }

  std::vector<std::unique_ptr<dlf::components::Component>> components_;
  std::unique_ptr<Run> runs_[MAX_ACTIVE_RUNS];
  std::vector<std::unique_ptr<dlf::datastream::AbstractStream>> streams_;
  fs::FS& fs_;
  char fsDir_[128];
  // Used to signal that a new run is available
  EventGroupHandle_t loggerEventGroup_{nullptr};
  // Guards runs_ and the lifetime of each Run
  SemaphoreHandle_t runsMutex_{nullptr};
};

}  // namespace dlf

#undef POLL
#undef WATCH

#define WATCH(logger, value, ...) logger.watch(value, #value, ##__VA_ARGS__)
#define POLL(logger, value, ...) logger.poll(value, #value, ##__VA_ARGS__)