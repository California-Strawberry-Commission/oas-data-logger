#include "dlflib/net/network_task.h"

#include "dlflib/log.h"
#include "dlflib/util/util.h"

namespace dlf::net {

namespace {

constexpr uint32_t MAX_IDLE_WAIT_MS{60 * 1000};
constexpr EventBits_t STATE_CHANGED{1};

}  // namespace

NetworkTask::NetworkTask()
    : mutex_(xSemaphoreCreateMutex()), stateEvents_(xEventGroupCreate()) {}

bool NetworkTask::begin(uint32_t stackSize, UBaseType_t priority) {
  if (taskHandle_ != nullptr) {
    return true;
  }

  if (mutex_ == nullptr || stateEvents_ == nullptr) {
    DLFLIB_LOG_ERROR("[NetworkTask] Failed to create mutex or event group");
    return false;
  }

  wifiReady_ = WiFi.status() == WL_CONNECTED;
  WiFi.onEvent([this](WiFiEvent_t event, WiFiEventInfo_t info) {
    onWifiEvent(event, info);
  });

  if (xTaskCreate(taskEntry, "network", stackSize, this, priority,
                  &taskHandle_) != pdPASS) {
    DLFLIB_LOG_ERROR("[NetworkTask] Failed to create task");
    taskHandle_ = nullptr;
    return false;
  }
  return true;
}

int NetworkTask::registerJob(const char* name, uint8_t priority,
                             uint32_t maxDeferMs, JobFn fn) {
  if (mutex_ == nullptr || !fn) {
    return -1;
  }

  dlf::util::MutexLock lock{mutex_};
  const int jobId{queue_.registerJob(name, priority, maxDeferMs)};
  if (jobId < 0) {
    DLFLIB_LOG_ERROR("[NetworkTask] Too many jobs, cannot add %s", name);
    return -1;
  }
  fns_[jobId] = std::move(fn);
  return jobId;
}

void NetworkTask::scheduleJob(int jobId, uint32_t delayMs) {
  if (mutex_ == nullptr) {
    return;
  }

  {
    dlf::util::MutexLock lock{mutex_};
    queue_.schedule(jobId, millis(), delayMs);
  }
  notify();
}

void NetworkTask::cancelJob(int jobId) {
  if (mutex_ == nullptr) {
    return;
  }
  dlf::util::MutexLock lock{mutex_};
  queue_.cancel(jobId);
}

bool NetworkTask::waitUntilIdle(uint32_t timeoutMs) {
  if (mutex_ == nullptr || stateEvents_ == nullptr) {
    return true;
  }
  if (taskHandle_ != nullptr && xTaskGetCurrentTaskHandle() == taskHandle_) {
    DLFLIB_LOG_ERROR(
        "[NetworkTask] waitUntilIdle cannot be called from the network task "
        "itself");
    return false;
  }

  const uint32_t startMs{millis()};
  while (true) {
    {
      dlf::util::MutexLock lock{mutex_};
      xEventGroupClearBits(stateEvents_, STATE_CHANGED);
      if (isIdle()) {
        return true;
      }
    }

    TickType_t waitTicks{portMAX_DELAY};
    if (timeoutMs != WAIT_FOREVER) {
      const uint32_t elapsedMs{millis() - startMs};
      if (elapsedMs >= timeoutMs) {
        DLFLIB_LOG_WARNING("[NetworkTask] Timed out waiting until idle");
        return false;
      }
      waitTicks = pdMS_TO_TICKS(timeoutMs - elapsedMs);
    }
    xEventGroupWaitBits(stateEvents_, STATE_CHANGED, pdFALSE, pdFALSE,
                        waitTicks);
  }
}

bool NetworkTask::isIdle() const {
  if (taskHandle_ == nullptr) {
    return true;
  }
  return !running_ && (!wifiReady_ || !queue_.hasDue(millis()));
}

void NetworkTask::signalStateChanged() {
  if (stateEvents_ != nullptr) {
    xEventGroupSetBits(stateEvents_, STATE_CHANGED);
  }
}

void NetworkTask::taskEntry(void* arg) {
  static_cast<NetworkTask*>(arg)->run();
  vTaskDelete(nullptr);
}

void NetworkTask::run() {
  DLFLIB_LOG_INFO("[NetworkTask] Started");

  while (true) {
    if (!wifiReady_) {
      ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(MAX_IDLE_WAIT_MS));
      continue;
    }

    int jobId;
    uint32_t msUntilNextDue;
    {
      dlf::util::MutexLock lock{mutex_};
      jobId = queue_.pickNext(millis(), &msUntilNextDue);
      running_ = jobId >= 0;
    }

    // If no pending job is found, wait
    if (jobId < 0) {
      const uint32_t waitMs{msUntilNextDue < MAX_IDLE_WAIT_MS
                                ? msUntilNextDue
                                : MAX_IDLE_WAIT_MS};
      ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(waitMs));
      continue;
    }

    const char* name{queue_.name(jobId)};
    DLFLIB_LOG_INFO("[NetworkTask] Running %s", name);
    const uint32_t startMs{millis()};
    const bool ok{fns_[jobId]()};
    const unsigned durationMs{static_cast<unsigned>(millis() - startMs)};
    const unsigned minStackFree{
        static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr))};
    DLFLIB_LOG_INFO("[NetworkTask] %s %s in %u ms (min stack free: %u)", name,
                    ok ? "succeeded" : "failed", durationMs, minStackFree);

    {
      dlf::util::MutexLock lock{mutex_};
      running_ = false;
    }
    signalStateChanged();
  }
}

void NetworkTask::onWifiEvent(WiFiEvent_t event, WiFiEventInfo_t info) {
  switch (event) {
    case ARDUINO_EVENT_WIFI_STA_GOT_IP:
      DLFLIB_LOG_INFO("[WiFi] Connected to %s (%d dBm)", WiFi.SSID().c_str(),
                      WiFi.RSSI());
      wifiReady_ = true;
      notify();
      break;
    case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
      DLFLIB_LOG_INFO("[WiFi] Disconnected");
      wifiReady_ = false;
      // Due jobs can no longer run, so waitUntilIdle() callers may return
      signalStateChanged();
      break;
    default:
      break;
  }
}

void NetworkTask::notify() {
  if (taskHandle_ != nullptr) {
    xTaskNotifyGive(taskHandle_);
  }
}

}  // namespace dlf::net
