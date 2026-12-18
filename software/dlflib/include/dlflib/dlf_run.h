#pragma once

#include <Arduino.h>
#include <FS.h>
#include <stdint.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <vector>

#include "dlflib/datastream/abstract_stream.h"
#include "dlflib/dlf_logfile.h"
#include "dlflib/dlf_types.h"

namespace dlf {

class Run {
 public:
  Run(fs::FS& fs, const char* fsDir,
      const std::vector<std::unique_ptr<dlf::datastream::AbstractStream>>&
          streams,
      std::chrono::microseconds tickInterval, const Encodable& meta);
  ~Run();

  // The sampler and flusher tasks hold a pointer to this object
  Run(const Run&) = delete;
  Run& operator=(const Run&) = delete;

  /**
   * End the run. Cleans up and closes out log files. Does nothing if the run
   * is already closed.
   */
  void close();

  const char* uuid() const { return uuid_; }

  float elapsedSecs() const {
    return static_cast<float>(millis() - startMillis_) / 1000.0f;
  }

 private:
  static void samplerTask(void* arg);

  /**
   * Writes the data buffered by every LogFile to the SD card, until
   * stopFlusher() is called. Then writes out all remaining data and exits.
   */
  static void flusherTask(void* arg);

  /**
   * Tells the flusher task to write out all remaining data and exit, and waits
   * until it has. Call only after the sampler task has exited, so no more data
   * is buffered after the final write.
   */
  void stopFlusher();

  void createLockfile();

  void createMetafile(const Encodable& meta);

  void createLogfile(dlf_stream_type_e t);

  /**
   * Closes the log files, then deletes the run directory and the files in it,
   * if it exists. Only call when no sampler or flusher task is running.
   */
  void removeRunDir();

  char uuid_[37];
  uint32_t startMillis_;
  fs::FS& fs_;
  char runDir_[128];
  char lockfilePath_[128];
  std::atomic<dlf_file_state_e> status_{UNINITIALIZED};
  // Given by the sampler task when it exits
  SemaphoreHandle_t samplerDoneSemaphore_{nullptr};
  // Given by the flusher task when it exits
  SemaphoreHandle_t flusherDoneSemaphore_{nullptr};
  TaskHandle_t flusherTask_{nullptr};
  std::atomic<bool> stopFlusher_{false};
  std::chrono::microseconds tickInterval_;
  const std::vector<std::unique_ptr<dlf::datastream::AbstractStream>>& streams_;
  std::vector<std::unique_ptr<LogFile>> logFiles_;
};

}  // namespace dlf