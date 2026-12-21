#include "dlflib/datastream/event_stream_handle.h"

#include <fnv.h>

#include "dlflib/log.h"

namespace dlf::datastream {

EventStreamHandle::EventStreamHandle(EventStream* stream, dlf_stream_idx_t idx)
    : AbstractStreamHandle(stream, idx), dataBuffer_(stream->dataSize()) {}

size_t EventStreamHandle::currentHash() {
  return fnv_32_buf(stream->dataSource(), stream->dataSize(), FNV1_32_INIT);
}

// This called every tick to determine whether we need to write new data.
// currentHash uses FNV to try to be efficient, but if perf is an issue look for
// alternatives.
bool EventStreamHandle::available(dlf_tick_t tick) {
  return hash_ != currentHash();
}

size_t EventStreamHandle::encodeHeaderInto(StreamBufferHandle_t buf) {
#ifdef DEBUG
  DLFLIB_LOG_DEBUG(
      "[EventStreamHandle] Encoding event header:\n"
      "\tidx: %d\n"
      "\ttype_structure: %s (hash: %x)\n"
      "\tid: %s\n"
      "\tnotes: %s",
      idx, stream->typeStructure(), stream->typeHash(), stream->id(),
      stream->notes());
#endif

  return AbstractStreamHandle::encodeHeaderInto(buf);
}

size_t EventStreamHandle::encodeInto(StreamBufferHandle_t buf,
                                     dlf_tick_t tick) {
#ifdef DEBUG
  DLFLIB_LOG_DEBUG(
      "[EventStreamHandle] Encoding event data:\n"
      "\tid: %s",
      stream->id());
#endif

  // Ensure the full record (header + data) fits before writing anything. This
  // is important for the event stream because the stream buffer may overflow
  // when there are many event data samples to log on the initial tick. If there
  // is not enough space in the stream buffer, skip this tick. On the next tick,
  // the write will be attempted again as the current hash will not have
  // changed.
  const size_t required{sizeof(dlf_event_stream_sample_t) + stream->dataSize()};
  if (xStreamBufferSpacesAvailable(buf) < required) {
    DLFLIB_LOG_WARNING(
        "[EventStreamHandle] Buffer full, deferring write for stream %s",
        stream->id());
    return 0;
  }

  if (stream->mutex()) {
    if (xSemaphoreTake(stream->mutex(), portMAX_DELAY) != pdTRUE) {
      DLFLIB_LOG_ERROR(
          "[EventStreamHandle] Failed to acquire mutex for stream %s",
          stream->id());
      return 0;
    }
  }

  // Before calling xStreamBufferSend, copy the data out under the mutex
  // so we don't hold the mutex for longer than necessary.
  memcpy(dataBuffer_.data(), stream->dataSource(), dataBuffer_.size());

  if (stream->mutex()) {
    xSemaphoreGive(stream->mutex());
  }

  // Update the hash from the copy, so it matches the data being written, and
  // available() returns false until the data changes again
  hash_ = fnv_32_buf(dataBuffer_.data(), dataBuffer_.size(), FNV1_32_INIT);

  // Write event stream sample header
  dlf_event_stream_sample_t h;
  h.stream = idx;
  h.sample_tick = tick;
  xStreamBufferSend(buf, &h, sizeof(h), portMAX_DELAY);

  // Write event stream sample data
  return xStreamBufferSend(buf, dataBuffer_.data(), dataBuffer_.size(),
                           portMAX_DELAY);
}

}  // namespace dlf::datastream