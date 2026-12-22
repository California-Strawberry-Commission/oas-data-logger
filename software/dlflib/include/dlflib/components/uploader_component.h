#pragma once

#include <Arduino.h>
#include <FS.h>
#include <WiFi.h>
#include <WiFiClient.h>
#include <WiFiClientSecure.h>

#include <atomic>

#include "dlflib/auth/request_signer.h"
#include "dlflib/components/component.h"

namespace dlf {
class DLFLogger;
}  // namespace dlf

namespace dlf::components {

// Progress file written to the run directory by uploadRunChunked to track which
// chunks have been successfully uploaded. Allows resuming after interruption.
constexpr const char* UPLOAD_PROGRESS_FILE = ".uploadprog";

class UploaderComponent : public Component {
 public:
  enum class RetentionMode : uint8_t {
    KEEP,   // keep run data on SD card (no marker, no deletion)
    MARK,   // add upload marker file after successful upload
    DELETE  // delete run data after successful upload
  };

  struct Options {
    RetentionMode retentionMode = RetentionMode::MARK;
    // Secret used to sign upload requests. nullptr or empty string disables
    // signing.
    const char* secret = nullptr;
    // PEM-encoded CA certificate for HTTPS connections. If nullptr, certificate
    // validation is skipped (insecure).
    const char* caCert = nullptr;
    // Attempts to upload the active runs' data at a regular interval. <= 0
    // disables active run uploads.
    int activeRunsUploadIntervalSecs = 0;
    // Read timeout per chunk POST.
    int chunkUploadTimeoutMs = 10000;
    // dlf::net::NetworkTask job priorities (lower runs first)
    uint8_t completedRunsUploadJobPriority = 0;
    uint8_t activeRunsUploadJobPriority = 20;
  };

  /**
   * @param fs Filesystem containing run directories (e.g. SD card).
   * @param fsDir Root path under which run directories are stored.
   * @param endpointFmt printf-style format string for the upload endpoint URL,
   * with a single %s placeholder for the run UUID. Example:
   * "https://host/api/upload/%s"
   * @param deviceUid Unique device identifier sent in auth headers.
   * @param options Configuration options.
   */
  UploaderComponent(fs::FS& fs, const char* fsDir, const char* endpointFmt,
                    const char* deviceUid, const Options& options);

  bool begin() override;

  /**
   * Requests a pass over completed runs to upload. Called by DLFLogger when a
   * run is stopped.
   */
  void onRunComplete();

 private:
  // Network job that uploads the next completed run of the current pass
  // (starting a pass if none is in progress).
  bool completedRunsUploadJobFn();
  // Ends the current pass of uploading completed runs
  void endCompletedRunsUploadPass();
  // Network job that uploads the data so far of each active run
  bool activeRunsUploadJobFn();

  // Next chunk to upload for one file of a run
  struct FileProgress {
    uint32_t nextChunkNum{1};
    uint32_t nextByteOffset{0};
  };
  // Persisted as-is in UPLOAD_PROGRESS_FILE, so the member order (and thus the
  // file format) must not change: next chunk number and next byte offset for
  // meta.dlf, polled.dlf, then event.dlf, as six uint32_t
  struct UploadProgress {
    FileProgress meta;
    FileProgress polled;
    FileProgress event;
  };
  static_assert(sizeof(UploadProgress) == 6 * sizeof(uint32_t),
                "UploadProgress must match the progress file format");

  WiFiClient* getWiFiClient(bool secure = true);
  // Stops the WiFi clients, freeing any TLS session kept alive for reuse, so
  // that the next network job has the heap.
  void stopClients();
  bool deleteRunDir(fs::File runDir, const char* runDirPath);

  /**
   * Uploads all available DLF data in a run directory using the resumable
   * chunked upload protocol. Files are split into variable-size chunks and
   * uploaded sequentially. Progress is persisted after each chunk so uploads
   * can resume after interruption.
   *
   * When finalize=true, a finalize request is sent after all chunks, triggering
   * server-side reassembly and database record creation. When finalize=false,
   * chunks are uploaded without finalizing, useful for incremental uploads
   * during an active run.
   *
   * Stops the WiFi clients (freeing the TLS session) before returning.
   *
   * @param runDir Open directory handle for the run to upload.
   * @param runUuid UUID string identifying the run (used in the URL and auth).
   * @param isActive Whether the run is still actively being recorded.
   * @param finalize Whether to send the finalize request after uploading
   * chunks.
   * @param durationS Duration of the run so far.
   * @param maxChunkSize Maximum bytes per chunk.
   * @return true on success (or if there was nothing new to upload).
   */
  bool uploadRunChunked(fs::File runDir, const char* runUuid,
                        bool isActive = false, bool finalize = false,
                        float durationS = 0.0f,
                        size_t maxChunkSize = 256 * 1024);

  // Chunked upload helpers
  bool sendChunk(HTTPClient& http, const char* runUuid, uint32_t chunkNumber,
                 fs::File& file, size_t chunkBytes, bool isActive,
                 float durationS = 0.0f);
  bool sendFinalizeRequest(const char* finalizeUrl, const char* runUuid,
                           bool isActive);
  bool loadUploadProgress(const char* progressFilePath,
                          UploadProgress& progress);
  bool saveUploadProgress(const char* progressFilePath,
                          const UploadProgress& progress);

  std::unique_ptr<WiFiClient> wifiClient_;
  std::unique_ptr<WiFiClientSecure> wifiClientSecure_;
  dlf::auth::RequestSigner signer_;
  fs::FS& fs_;
  char fsDir_[128];
  char endpointFmt_[256];
  Options options_;
  DLFLogger* logger_{nullptr};
  // dlf::net::NetworkTask job ids
  int completedRunsUploadJob_{-1};
  int activeRunsUploadJob_{-1};
  fs::File completedRunsUploadRoot_;
  int completedRunsUploadFailures_{0};
  // Set when a run completes, so that another pass follows the current one
  // (which may already have skipped that run while it was active)
  std::atomic<bool> completedRunsUploadRequested_{false};
};

}  // namespace dlf::components