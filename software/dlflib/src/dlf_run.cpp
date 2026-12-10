#include "dlflib/dlf_run.h"

#include <time.h>

#include "dlflib/dlf_cfg.h"
#include "dlflib/log.h"
#include "dlflib/util/util.h"
#include "dlflib/util/uuid.h"

namespace dlf {

Run::Run(fs::FS& fs, const char* fsDir,
         const std::vector<std::unique_ptr<dlf::datastream::AbstractStream>>&
             streams,
         std::chrono::microseconds tickInterval, const Encodable& meta)
    : fs_(fs),
      streams_(streams),
      tickInterval_(tickInterval),
      startMillis_(millis()) {
  assert(tickInterval.count() > 0);

  dlf::util::uuidGen(uuid_);
  dlf::util::joinPath(runDir_, sizeof(runDir_), fsDir, uuid_);
  dlf::util::joinPath(lockfilePath_, sizeof(lockfilePath_), runDir_,
                      LOCKFILE_NAME);
  syncSemaphore_ = xSemaphoreCreateCounting(1, 0);
  if (syncSemaphore_ == nullptr) {
    DLFLIB_LOG_ERROR("[Run] Failed to create syncSemaphore_");
    status_ = SYNC_CREATE_ERROR;
    return;
  }

  DLFLIB_LOG_INFO("[Run] Starting run %s", uuid_);

  // Make directory to contain run files
  fs_.mkdir(runDir_);

  // Create the lockfile first, as the presence of the lockfile indicates that
  // the run is incomplete and should not be uploaded
  createLockfile();

  // Writes metafile for this log
  createMetafile(meta);

  // Create logfile instances
  createLogfile(POLLED);
  createLogfile(EVENT);

  DLFLIB_LOG_INFO("[Run] Logfiles inited");

  // Sampler task will terminate once status is no longer LOGGING, so make sure
  // to set it before starting the sampler task
  status_ = LOGGING;

  if (xTaskCreate(taskSampler, "Sampler", 2560, this, 5, NULL) != pdPASS) {
    DLFLIB_LOG_ERROR("[Run] Failed to create Sampler task");
    status_ = FLUSHER_CREATE_ERROR;
    return;
  }
}

void Run::close() {
  DLFLIB_LOG_INFO("[Run] Closing run...");

  if (status_ < 0) {
    DLFLIB_LOG_ERROR("[Run] Cannot close run in error state: %d",
                     (int)status_.load());
    return;
  }

  status_ = FLUSHING;

  // Wait for sampling task to cleanly exit.
  xSemaphoreTake(syncSemaphore_, portMAX_DELAY);
  vSemaphoreDelete(syncSemaphore_);

  for (auto& lf : logFiles_) {
    lf->close();
  }

  // Remove the lockfile last, as the presence of the lockfile indicates that
  // the run is incomplete and should not be uploaded
  DLFLIB_LOG_INFO("[Run] Removing lockfile: %s", lockfilePath_);
  bool lockfileRemoved = fs_.remove(lockfilePath_);
  if (lockfileRemoved) {
    DLFLIB_LOG_INFO("[Run] Lockfile successfully removed");
  } else {
    DLFLIB_LOG_ERROR("[Run] ERROR: Failed to remove lockfile!");
    return;
  }

  DLFLIB_LOG_INFO("[Run] Run closed cleanly");
}

void Run::flushLogFiles() {
  if (status_ != LOGGING) {
    return;
  }

  for (auto& lf : logFiles_) {
    lf->flush();
  }
}

void Run::lockAllLogFiles() {
  for (auto& lf : logFiles_) {
    lf->lock();
  }
}

void Run::unlockAllLogFiles() {
  for (auto& lf : logFiles_) {
    lf->unlock();
  }
}

void Run::createMetafile(const Encodable& meta) {
  dlf_meta_header_t h;
  time_t now = time(NULL);
  h.epoch_time_s = now;
  h.tick_base_us = tickInterval_.count();
  h.meta_structure = meta.typeStructure;
  h.meta_size = meta.dataSize;

#ifdef DEBUG
  DLFLIB_LOG_DEBUG(
      "[Run] Creating metafile\n"
      "\tepoch_time_s: %lu\n"
      "\ttick_base_us: %lu\n"
      "\tmeta_structure: %s (hash: %x)",
      h.epoch_time_s, h.tick_base_us, h.meta_structure, meta.typeHash);
#endif

  char metaPath[128];
  dlf::util::joinPath(metaPath, sizeof(metaPath), runDir_, METAFILE_NAME);
  fs::File metaFile = fs_.open(metaPath, "w", true);

  metaFile.write(reinterpret_cast<uint8_t*>(&h.magic), sizeof(h.magic));
  metaFile.write(reinterpret_cast<uint8_t*>(&h.epoch_time_s),
                 sizeof(h.epoch_time_s));
  metaFile.write(reinterpret_cast<uint8_t*>(&h.tick_base_us),
                 sizeof(h.tick_base_us));
  metaFile.write((uint8_t*)h.meta_structure, strlen(h.meta_structure) + 1);
  metaFile.write(reinterpret_cast<uint8_t*>(&h.meta_size), sizeof(h.meta_size));
  metaFile.write(meta.data, h.meta_size);

  metaFile.close();
}

void Run::createLogfile(dlf_stream_type_e t) {
#ifdef DEBUG
  DLFLIB_LOG_DEBUG("[Run] Creating %s logfile",
                   dlf::datastream::streamTypeToString(t));
#endif
  std::vector<std::unique_ptr<dlf::datastream::AbstractStreamHandle>> handles;

  size_t idx = 0;
  for (const auto& stream : streams_) {
    auto* streamPtr = stream.get();
    if (streamPtr && stream->type() == t) {
      handles.push_back(stream->createHandle(tickInterval_, idx++));
    }
  }
  auto logFile =
      dlf::util::make_unique<LogFile>(std::move(handles), t, runDir_, fs_);
  if (logFile->state() < 0) {
    const char* streamTypeStr = dlf::datastream::streamTypeToString(t);
    DLFLIB_LOG_ERROR(
        "[Run] Failed to create %s logfile (state %d). %s data will NOT be "
        "recorded for run %s",
        streamTypeStr ? streamTypeStr : "unknown", (int)logFile->state(),
        streamTypeStr ? streamTypeStr : "unknown", uuid_);
  }
  logFiles_.push_back(std::move(logFile));
}

void Run::taskSampler(void* arg) {
  auto self = static_cast<Run*>(arg);

  const TickType_t interval =
      std::chrono::duration_cast<DLF_FREERTOS_DURATION>(self->tickInterval_)
          .count();
  DLFLIB_LOG_INFO("[Run][taskSampler] Interval (RTOS ticks): %d", interval);

  TickType_t prev_run = xTaskGetTickCount();

  // Run at constant tick interval
  for (dlf_tick_t tick = 0; self->status_ == LOGGING; tick++) {
    for (auto& lf : self->logFiles_) {
      lf->sample(tick);
    }
    xTaskDelayUntil(&prev_run, interval);
  }

  DLFLIB_LOG_INFO("[Run][taskSampler] Sampler task exiting cleanly");

  xSemaphoreGive(self->syncSemaphore_);
  vTaskDelete(NULL);
}

void Run::createLockfile() {
#ifdef DEBUG
  DLFLIB_LOG_DEBUG("[Run] Creating lockfile");
#endif

  fs::File f = fs_.open(lockfilePath_, "w", true);
  f.write(0);
  f.close();
}

}  // namespace dlf
