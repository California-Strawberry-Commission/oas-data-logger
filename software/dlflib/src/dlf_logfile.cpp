#include "dlflib/dlf_logfile.h"

#include "dlflib/datastream/abstract_stream.h"
#include "dlflib/dlf_cfg.h"
#include "dlflib/log.h"

namespace dlf {

namespace {

FileWriteIssueHandler writeIssueHandler;

// Commit written data to the SD card after this many bytes or this long
// (whichever comes first)
constexpr size_t SYNC_THRESHOLD_BYTES = 4096;
constexpr uint32_t SYNC_INTERVAL_MS = 60000;
// Write a partial block once its data has waited this long
constexpr uint32_t PARTIAL_WRITE_DELAY_MS = 1000;
// How long to retry a failed write while logging. While retrying, the sampler
// keeps filling the stream buffers and blocks once one is full.
constexpr uint32_t WRITE_TIMEOUT_MS = 60000;
// How long to retry a failed write during the final flush, so that closing a
// run doesn't wait too long on a failing SD card
constexpr uint32_t FINAL_WRITE_TIMEOUT_MS = 10000;
// Longest wait between write retries
constexpr uint32_t WRITE_MAX_DELAY_MS = 2000;

}  // namespace

void setFileWriteIssueHandler(FileWriteIssueHandler handler) {
  writeIssueHandler = std::move(handler);
}

LogFile::LogFile(
    std::vector<std::unique_ptr<dlf::datastream::AbstractStreamHandle>> handles,
    dlf_stream_type_e streamType, const char* dir, fs::FS& fs)
    : handles_(std::move(handles)), fs_(fs), streamType_(streamType) {
  const char* streamTypeStr = dlf::datastream::streamTypeToString(streamType);
  snprintf(filename_, sizeof(filename_), "%s/%s.dlf", dir,
           streamTypeStr ? streamTypeStr : "unknown");

  // Set up class internals
  stream_ =
      xStreamBufferCreate(DLF_LOGFILE_BUFFER_SIZE, DLF_SD_BLOCK_WRITE_SIZE);
  if (stream_ == nullptr) {
    state_ = STREAM_CREATE_ERROR;
    logCreateError("Failed to create stream buffer");
    return;
  }

  // Open logfile
  file_ = fs_.open(filename_, "w", true);
  if (!file_) {
    state_ = FILE_OPEN_ERROR;
    logCreateError("Failed to open file");
    return;
  }

  lastWriteMs_ = millis();
  lastSyncMs_ = millis();
  state_ = LOGGING;
}

LogFile::~LogFile() {
  if (stream_) {
    vStreamBufferDelete(stream_);
  }
}

void LogFile::writeHeader() {
  dlf_logfile_header_t h;
  h.stream_type = streamType_;
  h.tick_span = 0;  // updated by writeTickSpan() on each SD sync and on close
  h.num_streams = handles_.size();
  xStreamBufferSend(stream_, &h, sizeof(h), portMAX_DELAY);

  for (auto& handle : handles_) {
    handle->encodeHeaderInto(stream_);
  }
}

void LogFile::sample(dlf_tick_t tick) {
  lastTick_ = tick;

  for (auto& h : handles_) {
    if (h->available(tick)) {
      h->encodeInto(stream_, tick);
    }
  }

  // encodeInto blocks until the whole sample fits, so a full buffer doesn't
  // lose data. It does mean the flusher is falling behind, so log once until
  // the buffer drains. The buffer may have filled up partway through the loop
  // above, so treat less than one block of free space as full.
  if (xStreamBufferSpacesAvailable(stream_) < DLF_SD_BLOCK_WRITE_SIZE) {
    if (!bufferFullLogged_) {
      DLFLIB_LOG_ERROR("[LogFile][sample] Stream buffer full at tick %llu: %s",
                       tick, filename_);
      bufferFullLogged_ = true;
    }
  } else if (xStreamBufferBytesAvailable(stream_) <
             DLF_LOGFILE_BUFFER_SIZE / 2) {
    bufferFullLogged_ = false;
  }
}

bool LogFile::blockReady() const {
  return xStreamBufferBytesAvailable(stream_) >= DLF_SD_BLOCK_WRITE_SIZE;
}

void LogFile::flushBuffered(bool final) {
  // Write whole blocks as they fill. Write a partial block only once data has
  // waited PARTIAL_WRITE_DELAY_MS, to avoid many small SD writes. The final
  // flush writes everything that remains.
  const bool writePartial =
      final || millis() - lastWriteMs_ >= PARTIAL_WRITE_DELAY_MS;
  const uint32_t timeoutMs = final ? FINAL_WRITE_TIMEOUT_MS : WRITE_TIMEOUT_MS;
  uint8_t buf[DLF_SD_BLOCK_WRITE_SIZE];
  size_t available;
  while ((available = xStreamBufferBytesAvailable(stream_)) >= sizeof(buf) ||
         (writePartial && available > 0)) {
    size_t received = xStreamBufferReceive(stream_, buf, sizeof(buf), 0);
    if (received == 0) {
      break;
    }

#ifdef DEBUG
    DLFLIB_LOG_DEBUG("[LogFile][flushBuffered] %s: Received %zu bytes",
                     filename_, received);
#endif

    if (writeChunk(buf, received, timeoutMs)) {
      bytesSinceLastSync_ += received;
    }
    lastWriteMs_ = millis();

    syncIfDue();
  }
}

void LogFile::close() {
  if (state_ != LOGGING) {
    return;
  }

  state_ = CLOSED;

  // The run's flusher task has already written out all buffered data with
  // flushBuffered(true) and exited. The file handle may be invalid if a reopen
  // failed during an earlier SD sync.
  if (!file_ && !reopen()) {
    DLFLIB_LOG_ERROR("[LogFile][close] Could not reopen file: %s", filename_);
    return;
  }

  commit();
  DLFLIB_LOG_INFO("[LogFile][close] Closed %s (%zu bytes)", filename_,
                  fileEndPosition_);
}

bool LogFile::writeChunk(const uint8_t* data, size_t len, uint32_t timeoutMs) {
  if (writesAbandoned_) {
    return false;
  }

  uint32_t delayMs = 50;
  uint32_t firstFailureMs = 0;

  // Transient SD card errors (such as from a brownout) otherwise silently
  // discard the chunk, leaving a gap in the file. Each attempt rewrites the
  // whole chunk at the same offset, so a failed attempt never leaves a gap.
  for (uint32_t attempt = 1;; ++attempt) {
    // File::write() only copies into the stdio buffer, so it reports success
    // even when the subsequent flush to the SD card fails and the buffered
    // bytes are discarded. Checking the file position after the flush catches
    // this.
    bool written = false;
    if (file_ && file_.seek(fileEndPosition_)) {
      written = file_.write(data, len) == len;
      file_.flush();
      written = written && file_.position() == fileEndPosition_ + len;
    }
    if (written) {
      if (attempt > 1) {
        reportWriteIssue(FileWriteIssue::Type::RECOVERED, attempt - 1,
                         firstFailureMs, millis() - firstFailureMs);
      }
      fileEndPosition_ += len;
      return true;
    }

    if (attempt == 1) {
      firstFailureMs = millis();
    }

    // If writes fail even after timeout, we do not want to continue writing
    // data to this file anymore.
    if (millis() - firstFailureMs >= timeoutMs) {
      DLFLIB_LOG_ERROR(
          "[LogFile][writeChunk][FATAL] Could not write %zu bytes at offset "
          "%zu within timeout. Preventing all further writes for %s",
          len, fileEndPosition_, filename_);
      writesAbandoned_ = true;
      reportWriteIssue(FileWriteIssue::Type::ABANDONED, attempt, firstFailureMs,
                       millis() - firstFailureMs);
      return false;
    }

    DLFLIB_LOG_ERROR(
        "[LogFile][writeChunk] Write of %zu bytes at offset %zu failed "
        "(attempt %u), retrying in %u ms: %s",
        len, fileEndPosition_, attempt, delayMs, filename_);
    vTaskDelay(pdMS_TO_TICKS(delayMs));
    delayMs =
        (delayMs * 2 < WRITE_MAX_DELAY_MS) ? delayMs * 2 : WRITE_MAX_DELAY_MS;

    // A failed write can leave the file handle in a persistent error state, so
    // also reopen the file on every other failure, or whenever it is not open.
    if (!file_ || attempt % 2 == 0) {
      file_.close();
      if (!reopen()) {
        DLFLIB_LOG_ERROR("[LogFile][writeChunk] Reopen failed: %s", filename_);
      }
    }
  }
}

void LogFile::writeTickSpan() {
  constexpr size_t TICK_SPAN_OFFSET = offsetof(dlf_logfile_header_t, tick_span);

  // Don't write tick span if the file does not contain the whole header yet
  if (!file_ || fileEndPosition_ < TICK_SPAN_OFFSET + sizeof(dlf_tick_t)) {
    return;
  }

  const dlf_tick_t tickSpan = lastTick_.load();
  if (!file_.seek(TICK_SPAN_OFFSET) ||
      file_.write(reinterpret_cast<const uint8_t*>(&tickSpan),
                  sizeof(tickSpan)) != sizeof(tickSpan)) {
    DLFLIB_LOG_WARNING("[LogFile][writeTickSpan] Failed to update header: %s",
                       filename_);
  }
}

void LogFile::commit() {
  writeTickSpan();
  file_.flush();
  file_.close();
}

void LogFile::syncIfDue() {
  // flush() commits data to the SD card. Only on close() will the directory
  // entry be updated (e.g. 9MB to 10MB).
  if (bytesSinceLastSync_ == 0 || (bytesSinceLastSync_ < SYNC_THRESHOLD_BYTES &&
                                   millis() - lastSyncMs_ < SYNC_INTERVAL_MS)) {
    return;
  }

  DLFLIB_LOG_INFO("[LogFile][syncIfDue] Forcing SD sync: %s", filename_);

  // commit() also keeps the header's tick_span current, so a run that is never
  // properly closed (for example, if cut off by power loss) still records
  // roughly how long it ran.
  commit();
  if (reopen()) {
    DLFLIB_LOG_INFO("[LogFile][syncIfDue] SD sync complete, file reopened: %s",
                    filename_);
  } else {
    // Note that writeChunk will attempt to reopen the file on its next write.
    DLFLIB_LOG_ERROR(
        "[LogFile][syncIfDue] Failed to reopen file during SD sync: %s",
        filename_);
  }

  lastSyncMs_ = millis();
  bytesSinceLastSync_ = 0;
}

bool LogFile::reopen() {
  // IMPORTANT: we use "r+" (read/write) mode instead of "a" (append)
  // here because any write in append mode will always go to end of file
  // regardless of any seeks.
  file_ = fs_.open(filename_, "r+");
  if (!file_) {
    return false;
  }

  // If the file is shorter than expected, data was lost when closing. Seeking
  // past the end still keeps all subsequent data at the expected offsets, so
  // only the samples within the lost region are corrupted.
  const size_t fileSize = file_.size();
  if (fileSize != fileEndPosition_) {
    DLFLIB_LOG_ERROR(
        "[LogFile][reopen] File size %zu after reopen does not match "
        "bytes written %zu: %s",
        fileSize, fileEndPosition_, filename_);
    reportWriteIssue(FileWriteIssue::Type::SIZE_MISMATCH, 0, millis(), 0);
  }
  return file_.seek(fileEndPosition_);
}

void LogFile::logCreateError(const char* reason) {
  DLFLIB_LOG_ERROR(
      "[LogFile] %s for %s (state %d, free heap=%u, largest free block=%u)",
      reason, filename_, (int)state_.load(), ESP.getFreeHeap(),
      ESP.getMaxAllocHeap());
}

void LogFile::reportWriteIssue(FileWriteIssue::Type type, uint32_t attempts,
                               uint32_t uptimeMs, uint32_t durationMs) {
  if (writeIssueHandler) {
    writeIssueHandler({type, streamType_,
                       static_cast<uint32_t>(fileEndPosition_), attempts,
                       uptimeMs, durationMs});
  }
}

}  // namespace dlf
