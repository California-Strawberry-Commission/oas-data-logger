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

  /**
   * End the run. Cleans up and closes out log files.
   */
  void close();

  const char* uuid() const { return uuid_; }

  float elapsedSecs() const {
    return static_cast<float>(millis() - startMillis_) / 1000.0f;
  }

  /**
   * Force a manual flush of log files (updates their headers). Only call from
   * within DLFLogger::forEachActiveRun, so the run cannot be closed meanwhile.
   */
  void flushLogFiles();

 private:
  friend class RunLogFilesLock;

  void lockAllLogFiles();
  void unlockAllLogFiles();

  static void taskSampler(void* arg);

  void createLockfile();

  void createMetafile(const Encodable& meta);

  void createLogfile(dlf_stream_type_e t);

  char uuid_[37];
  uint32_t startMillis_;
  fs::FS& fs_;
  char runDir_[128];
  char lockfilePath_[128];
  std::atomic<dlf_file_state_e> status_{UNINITIALIZED};
  SemaphoreHandle_t syncSemaphore_;
  std::chrono::microseconds tickInterval_;
  const std::vector<std::unique_ptr<dlf::datastream::AbstractStream>>& streams_;
  std::vector<std::unique_ptr<LogFile>> logFiles_;
};

/**
 * RAII guard that holds all of a Run's LogFile mutexes, blocking SD writes
 * (e.g. while the run's files are uploaded). Only use within
 * DLFLogger::forEachActiveRun, so the run cannot be closed meanwhile.
 */
class RunLogFilesLock {
 public:
  explicit RunLogFilesLock(Run& run) : run_(run) { run_.lockAllLogFiles(); }

  RunLogFilesLock(const RunLogFilesLock&) = delete;
  RunLogFilesLock& operator=(const RunLogFilesLock&) = delete;

  ~RunLogFilesLock() { run_.unlockAllLogFiles(); }

 private:
  Run& run_;
};

}  // namespace dlf