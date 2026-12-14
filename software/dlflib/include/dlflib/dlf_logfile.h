#pragma once

#include <Arduino.h>
#include <FS.h>
#include <freertos/stream_buffer.h>

#include <atomic>
#include <functional>
#include <vector>

#include "dlflib/datastream/abstract_stream_handle.h"
#include "dlflib/dlf_types.h"

namespace dlf {

/**
 * A file write issue encountered while writing a logfile.
 */
struct FileWriteIssue {
  enum class Type : uint8_t {
    // A write failed, but succeeded on a retry.
    RECOVERED = 0,
    // A write kept failing until the retry timeout, so all further writes to
    // the file were abandoned. The file is truncated.
    ABANDONED = 1,
    // After reopening, the file size did not match the bytes written, meaning
    // data was lost when closing.
    SIZE_MISMATCH = 2,
  };

  Type type;
  dlf_stream_type_e streamType;
  uint32_t offset;      // offset of the failed write
  uint32_t attempts;    // failed attempts (0 for SIZE_MISMATCH)
  uint32_t uptimeMs;    // millis() at the first failure
  uint32_t durationMs;  // duration from the first failure until recovered or
                        // abandoned
};

using FileWriteIssueHandler = std::function<void(const FileWriteIssue& issue)>;

/**
 * Sets the handler called whenever a logfile write issue occurs. The handler
 * is called from the run's flusher task, so it must not block.
 *
 * Must be set before starting any run, since it is not synchronized with the
 * flusher tasks that call it.
 *
 * @param handler Handler to call, or an empty function for none.
 */
void setFileWriteIssueHandler(FileWriteIssueHandler handler);

/**
 * Logs the stream handles of a single stream type (polled or event) to a
 * single file.
 *
 * The run's sampler task calls sample(), which encodes data into a stream
 * buffer. The run's flusher task calls flushBuffered(), which writes the
 * buffered data to the SD card.
 *
 * If construction fails (state() is negative), the LogFile must not be used,
 * other than to be destroyed.
 */
class LogFile {
 public:
  LogFile(std::vector<std::unique_ptr<dlf::datastream::AbstractStreamHandle>>
              handles,
          dlf_stream_type_e streamType, const char* dir, fs::FS& fs);
  ~LogFile();

  LogFile(const LogFile&) = delete;
  LogFile& operator=(const LogFile&) = delete;

  /**
   * Writes the file header into the stream buffer. Call once, after the run's
   * flusher task has started, since this blocks until the header fits in the
   * buffer.
   */
  void writeHeader();

  /**
   * Samples data. Called by run's sampler task at the tick interval.
   *
   * @param tick The tick to sample data at
   */
  void sample(dlf_tick_t tick);

  /**
   * @return Whether at least one whole SD block of data is buffered.
   */
  bool blockReady() const;

  /**
   * Writes buffered data to the SD card. Syncs the SD card periodically. Only
   * call from the run's flusher task.
   *
   * @param final Write all remaining data, including a partial block, with a
   * shorter retry timeout. Pass true once, after the sampler task has exited.
   */
  void flushBuffered(bool final = false);

  /**
   * Closes this logfile and commits its data to the SD card. Only call once,
   * after the run's flusher task has called flushBuffered(true) and exited.
   */
  void close();

  /**
   * @return Current state. A negative value indicate that construction failed
   * and nothing will be logged to this file.
   */
  dlf_file_state_e state() const { return state_; }

 private:
  /**
   * Writes a chunk at the end of the data written so far, retrying until the
   * write is verified or timeoutMs elapses. If it fails, all further writes are
   * abandoned. Must be called from the flusher task.
   * @return true if the chunk was written
   */
  bool writeChunk(const uint8_t* data, size_t len, uint32_t timeoutMs);

  /**
   * Writes lastTick_ into the file_'s header's tick_span field.
   */
  void writeTickSpan();

  /**
   * Updates the header's tick_span, then flushes and closes the file, which
   * commits the written data to the SD card.
   */
  void commit();

  /**
   * Commits written data to the SD card and reopens the file, once
   * SYNC_THRESHOLD_BYTES or SYNC_INTERVAL_MS has passed since the last sync.
   */
  void syncIfDue();

  /**
   * Reopens the file in "r+" mode, positioned at the end of the data written
   * so far. Called from the flusher task.
   * @return true if the file was reopened
   */
  bool reopen();

  void logCreateError(const char* reason);

  /**
   * Reports a write issue to the handler set with setFileWriteIssueHandler(),
   * if any.
   */
  void reportWriteIssue(FileWriteIssue::Type type, uint32_t attempts,
                        uint32_t uptimeMs, uint32_t durationMs);

  // Data stream handles logged by this logfile
  std::vector<std::unique_ptr<dlf::datastream::AbstractStreamHandle>> handles_;
  fs::FS& fs_;
  dlf_stream_type_e streamType_;
  char filename_[128];
  fs::File file_;
  // Buffers data written by sampler task, and read by flusher task
  StreamBufferHandle_t stream_{nullptr};
  std::atomic<dlf_file_state_e> state_{UNINITIALIZED};
  uint32_t lastWriteMs_{0};
  uint32_t lastSyncMs_{0};
  size_t bytesSinceLastSync_{0};
  // Last tick sampled. Written by the sampler task and read by the flusher task
  // when it updates the header's tick_span.
  std::atomic<dlf_tick_t> lastTick_{0};
  // Tracks file end position to prevent truncation on close. This is also the
  // offset of the next write.
  size_t fileEndPosition_{0};
  // Set once a chunk could not be written within its retry timeout. All
  // subsequent data is discarded so that the file is truncated at the last
  // good byte.
  bool writesAbandoned_{false};
  bool bufferFullLogged_{false};
};

}  // namespace dlf