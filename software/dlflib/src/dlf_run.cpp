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
  samplerDoneSemaphore_ = xSemaphoreCreateCounting(1, 0);
  flusherDoneSemaphore_ = xSemaphoreCreateCounting(1, 0);
  if (samplerDoneSemaphore_ == nullptr || flusherDoneSemaphore_ == nullptr) {
    DLFLIB_LOG_ERROR("[Run] Failed to create semaphores");
    status_ = SYNC_CREATE_ERROR;
    return;
  }

  DLFLIB_LOG_INFO("[Run] Starting run %s", uuid_);

  // Make directory to contain run files
  fs_.mkdir(runDir_);

  // Create the lockfile first, as the presence of the lockfile indicates that
  // the run is incomplete and should not be uploaded. Then, create the meta.dlf
  // file, then the polled and event `LogFile`s.
  createLockfile();
  createMetafile(meta);
  createLogfile(POLLED);
  createLogfile(EVENT);

  DLFLIB_LOG_INFO("[Run] Logfiles created");

  // The flusher task writes the data of all of the run's log files (buffered in
  // stream buffers) to the SD card. It is started after logFiles_ is filled in,
  // since it iterates over it.
  // Note that the stack size is set to 8192 to handle deep SD card call stack
  // (especially for file_.size() and file_.position() which trigger
  // vfs/fatfs/sdmmc operations)
  if (xTaskCreate(flusherTask, "flusher", 8192, this, 5, &flusherTask_) !=
      pdPASS) {
    DLFLIB_LOG_ERROR("[Run] Failed to create flusher task");
    status_ = FLUSHER_CREATE_ERROR;
    return;
  }

  // Write the file headers (which are written to stream buffers) now that
  // the flusher task is draining the stream buffers.
  for (auto& lf : logFiles_) {
    lf->writeHeader();
  }

  // The sampler task will terminate once status_ is no longer LOGGING
  status_ = LOGGING;
  if (xTaskCreate(samplerTask, "sampler", 2560, this, 5, NULL) != pdPASS) {
    DLFLIB_LOG_ERROR("[Run] Failed to create sampler task");
    stopFlusher();
    status_ = FLUSHER_CREATE_ERROR;
    return;
  }
}

Run::~Run() {
  // A run that is still logging has sampler and flusher tasks that reference
  // this object, so stop them (and commit the data) first
  if (status_ == LOGGING) {
    close();
  }

  // A failed run records no samples so just delete it, as otherwise the next
  // boot would prune its lockfile and upload it as an empty run.
  if (status_ < 0) {
    removeRunDir();
  }

  if (samplerDoneSemaphore_) {
    vSemaphoreDelete(samplerDoneSemaphore_);
    samplerDoneSemaphore_ = nullptr;
  }
  if (flusherDoneSemaphore_) {
    vSemaphoreDelete(flusherDoneSemaphore_);
    flusherDoneSemaphore_ = nullptr;
  }
}

void Run::close() {
  if (status_ < 0) {
    DLFLIB_LOG_ERROR("[Run] Cannot close run in error state: %d",
                     (int)status_.load());
    return;
  }

  if (status_ != LOGGING) {
    // Already closed
    return;
  }

  DLFLIB_LOG_INFO("[Run] Closing run...");

  status_ = FLUSHING;

  // Wait for sampling task to cleanly exit.
  xSemaphoreTake(samplerDoneSemaphore_, portMAX_DELAY);

  // No more data will be buffered, so have the flusher write out the rest
  stopFlusher();

  for (auto& lf : logFiles_) {
    lf->close();
  }

  // The data is committed and both tasks have exited
  status_ = CLOSED;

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

void Run::removeRunDir() {
  // Close the log files and free their stream buffers
  logFiles_.clear();

  // The directory doesn't exist if the constructor failed before creating it
  if (!fs_.exists(runDir_)) {
    return;
  }

  fs::File dir = fs_.open(runDir_);
  if (!dir || !dir.isDirectory()) {
    DLFLIB_LOG_ERROR("[Run] Failed to open run dir for removal: %s", runDir_);
    return;
  }

  char path[128];
  while (fs::File file = dir.openNextFile()) {
    dlf::util::joinPath(path, sizeof(path), runDir_, file.name());
    file.close();
    if (!fs_.remove(path)) {
      DLFLIB_LOG_WARNING("[Run] Failed to remove %s", path);
    }
  }
  dir.close();

  if (fs_.rmdir(runDir_)) {
    DLFLIB_LOG_INFO("[Run] Removed run dir: %s", runDir_);
  } else {
    DLFLIB_LOG_ERROR("[Run] Failed to remove run dir: %s", runDir_);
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
    return;
  }
  logFiles_.push_back(std::move(logFile));
}

void Run::samplerTask(void* arg) {
  auto self = static_cast<Run*>(arg);

  const TickType_t interval =
      std::chrono::duration_cast<DLF_FREERTOS_DURATION>(self->tickInterval_)
          .count();
  DLFLIB_LOG_INFO("[Run][samplerTask] Interval (RTOS ticks): %d", interval);

  // Run at constant tick interval
  TickType_t lastWake = xTaskGetTickCount();
  for (dlf_tick_t tick = 0; self->status_ == LOGGING; tick++) {
    bool blockReady = false;
    for (auto& lf : self->logFiles_) {
      lf->sample(tick);
      blockReady = blockReady || lf->blockReady();
    }
    // Wake the flusher as soon as a whole SD block is buffered, rather than
    // waiting for its periodic wakeup
    if (blockReady) {
      xTaskNotifyGive(self->flusherTask_);
    }
    xTaskDelayUntil(&lastWake, interval);
  }

  DLFLIB_LOG_INFO("[Run][samplerTask] Sampler task exiting cleanly");

  xSemaphoreGive(self->samplerDoneSemaphore_);
  vTaskDelete(NULL);
}

void Run::flusherTask(void* arg) {
  auto self = static_cast<Run*>(arg);

  constexpr uint32_t FLUSH_INTERVAL_MS = 1000;

  DLFLIB_LOG_INFO("[Run][flusherTask] Flusher task started");

  while (!self->stopFlusher_) {
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(FLUSH_INTERVAL_MS));
    for (auto& lf : self->logFiles_) {
      lf->flushBuffered();
    }
  }

  for (auto& lf : self->logFiles_) {
    lf->flushBuffered(/*final=*/true);
  }

  DLFLIB_LOG_INFO("[Run][flusherTask] Flusher task exiting cleanly");

  xSemaphoreGive(self->flusherDoneSemaphore_);
  vTaskDelete(NULL);
}

void Run::stopFlusher() {
  stopFlusher_ = true;
  xTaskNotifyGive(flusherTask_);
  xSemaphoreTake(flusherDoneSemaphore_, portMAX_DELAY);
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
