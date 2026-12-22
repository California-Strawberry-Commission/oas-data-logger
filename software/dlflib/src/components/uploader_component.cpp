#include "dlflib/components/uploader_component.h"

#include "dlflib/dlf_cfg.h"
#include "dlflib/dlf_logger.h"
#include "dlflib/log.h"
#include "dlflib/net/network_task.h"
#include "dlflib/util/http.h"
#include "dlflib/util/util.h"

namespace dlf::components {

namespace {

// A pass over completed runs ends after this many failed uploads
constexpr int MAX_FAILURES_PER_PASS{3};

}  // namespace

UploaderComponent::UploaderComponent(fs::FS& fs, const char* fsDir,
                                     const char* endpointFmt,
                                     const char* deviceUid,
                                     const Options& options)
    : fs_(fs), options_(options), signer_(deviceUid, options.secret) {
  snprintf(fsDir_, sizeof(fsDir_), "%s", fsDir ? fsDir : "");
  snprintf(endpointFmt_, sizeof(endpointFmt_), "%s",
           endpointFmt ? endpointFmt : "");
}

bool UploaderComponent::begin() {
  DLFLIB_LOG_INFO("[UploaderComponent] begin");
  if (completedRunsUploadJob_ >= 0) {
    return true;  // already begun
  }

  logger_ = getComponent<DLFLogger>();
  if (!logger_) {
    DLFLIB_LOG_ERROR("[UploaderComponent] No logger. This should not happen.");
    return false;
  }

  dlf::net::NetworkTask& networkTask{dlf::net::NetworkTask::instance()};
  if (!networkTask.begin()) {
    DLFLIB_LOG_ERROR("[UploaderComponent] Failed to start network task");
    return false;
  }

  completedRunsUploadJob_ = networkTask.registerJob(
      "completed-runs-upload", options_.completedRunsUploadJobPriority,
      /*maxDeferMs=*/0, [this] { return completedRunsUploadJobFn(); });
  if (completedRunsUploadJob_ < 0) {
    DLFLIB_LOG_ERROR(
        "[UploaderComponent] Failed to register completed runs upload job on "
        "NetworkTask");
    return false;
  }
  // Schedule the completed runs upload to occur immediately
  networkTask.scheduleJob(completedRunsUploadJob_);

  const int activeRunsUploadIntervalSecs{options_.activeRunsUploadIntervalSecs};
  if (activeRunsUploadIntervalSecs > 0) {
    DLFLIB_LOG_INFO("[UploaderComponent] Active runs upload interval: %d",
                    activeRunsUploadIntervalSecs);
    activeRunsUploadJob_ = networkTask.registerJob(
        "active-runs-upload", options_.activeRunsUploadJobPriority,
        /*maxDeferMs=*/0, [this] { return activeRunsUploadJobFn(); });
    if (activeRunsUploadJob_ < 0) {
      DLFLIB_LOG_ERROR(
          "[UploaderComponent] Failed to register active runs upload job on "
          "NetworkTask");
      return false;
    }
    // Schedule the first active runs upload to occur one interval from now
    networkTask.scheduleJob(activeRunsUploadJob_,
                            activeRunsUploadIntervalSecs * 1000);
  }

  return true;
}

void UploaderComponent::onRunComplete() {
  if (completedRunsUploadJob_ < 0) {
    return;
  }
  completedRunsUploadRequested_ = true;
  dlf::net::NetworkTask::instance().scheduleJob(completedRunsUploadJob_);
}

/**
 * Network job that uploads closed runs that have not been uploaded yet.
 *
 * A pass walks the run directories once. Each invocation uploads one run at
 * most and then reschedules the job, so that higher-priority network jobs can
 * run between uploads. The pass ends when all run directories have been
 * visited, after MAX_FAILURES_PER_PASS failed uploads, or when Wi-Fi drops.
 */
bool UploaderComponent::completedRunsUploadJobFn() {
  dlf::net::NetworkTask& networkTask{dlf::net::NetworkTask::instance()};

  // Start a pass
  if (!completedRunsUploadRoot_) {
    completedRunsUploadRequested_ = false;

    // Make sure SD is inserted and provided path is a dir
    completedRunsUploadRoot_ = fs_.open(fsDir_);
    if (!completedRunsUploadRoot_) {
      DLFLIB_LOG_ERROR(
          "[UploaderComponent][completedRunsUpload] No storage found");
      return false;
    }
    if (!completedRunsUploadRoot_.isDirectory()) {
      DLFLIB_LOG_ERROR(
          "[UploaderComponent][completedRunsUpload] Root is not dir");
      completedRunsUploadRoot_.close();
      return false;
    }

    completedRunsUploadFailures_ = 0;
    DLFLIB_LOG_INFO("[UploaderComponent][completedRunsUpload] Starting pass");
  }

  // Find the next run to upload
  while (true) {
    fs::File runDir = completedRunsUploadRoot_.openNextFile();
    if (!runDir) {
      // No more dirs to read. We've reached the end of the pass
      endCompletedRunsUploadPass();
      return true;
    }

    // Skip files, hidden dirs, and system volume information dir
    if (!runDir.isDirectory() || runDir.name()[0] == '.' ||
        !strcmp(runDir.name(), "System Volume Information")) {
      runDir.close();
      continue;
    }

    char runDirPath[128];
    dlf::util::joinPath(runDirPath, sizeof(runDirPath), fsDir_, runDir.name());

    // Detect lockfile (indicates an active run), upload marker file
    // (indicates that the run has already been uploaded), and metafile
    // (indicates that the run actually has been created)
    bool lockfileFound = false;
    bool uploadMarkerFound = false;
    bool metafileFound = false;

    while (fs::File file = runDir.openNextFile()) {
      const bool isLockfile = !strcmp(file.name(), LOCKFILE_NAME);
      const bool isUploadMarker = !strcmp(file.name(), UPLOAD_MARKER_FILE_NAME);
      const bool isMetafile = !strcmp(file.name(), METAFILE_NAME);
      file.close();

      if (isLockfile) {
        lockfileFound = true;
        break;
      }
      uploadMarkerFound = uploadMarkerFound || isUploadMarker;
      metafileFound = metafileFound || isMetafile;
    }

    // Skip uploading active run
    if (lockfileFound) {
      DLFLIB_LOG_INFO(
          "[UploaderComponent][completedRunsUpload] %s is active and/or "
          "incomplete. Skipping",
          runDirPath);
      runDir.close();
      continue;
    }

    // Skip run still being initialized
    if (!metafileFound) {
      DLFLIB_LOG_INFO(
          "[UploaderComponent][completedRunsUpload] %s has no metafile (run "
          "may still be initializing). Skipping",
          runDirPath);
      runDir.close();
      continue;
    }

    // Skip (or delete) already uploaded run
    if (uploadMarkerFound) {
      if (options_.retentionMode == RetentionMode::DELETE) {
        DLFLIB_LOG_INFO(
            "[UploaderComponent][completedRunsUpload] %s has already been "
            "uploaded. RetentionMode is DELETE. Deleting run data.",
            runDirPath);
        deleteRunDir(runDir, runDirPath);
      } else {
        DLFLIB_LOG_INFO(
            "[UploaderComponent][completedRunsUpload] %s has already been "
            "uploaded. Skipping.",
            runDirPath);
        runDir.close();
      }
      continue;
    }

    // Upload completed run that has not been uploaded yet
    DLFLIB_LOG_INFO("[UploaderComponent][completedRunsUpload] Uploading: %s",
                    runDir.name());
    runDir.rewindDirectory();

    const bool uploadSuccess{uploadRunChunked(
        runDir, runDir.name(), /*isActive=*/false, /*finalize=*/true)};

    if (!uploadSuccess) {
      DLFLIB_LOG_ERROR(
          "[UploaderComponent][completedRunsUpload] Upload failed");
      runDir.close();
    } else {
      DLFLIB_LOG_INFO(
          "[UploaderComponent][completedRunsUpload] Upload successful");
      switch (options_.retentionMode) {
        case RetentionMode::DELETE: {
          DLFLIB_LOG_INFO(
              "[UploaderComponent][completedRunsUpload] RetentionMode is "
              "DELETE. Deleting run data for %s",
              runDir.name());
          deleteRunDir(runDir, runDirPath);
          break;
        }

        case RetentionMode::MARK: {
          // Add upload marker to indicate that this run has been uploaded
          char markerFilePath[128];
          dlf::util::joinPath(markerFilePath, sizeof(markerFilePath),
                              runDirPath, UPLOAD_MARKER_FILE_NAME);
          fs::File file = fs_.open(markerFilePath, "w", true);
          if (file) {
            file.write(0);
            file.close();
          }
          DLFLIB_LOG_INFO(
              "[UploaderComponent][completedRunsUpload] RetentionMode is "
              "MARK. Marked %s as uploaded",
              runDir.name());
          runDir.close();
          break;
        }

        case RetentionMode::KEEP:
        default:
          runDir.close();
          break;
      }
    }

    if (!networkTask.isWifiReady()) {
      // Wi-Fi dropped. End the pass and retry with a new pass once Wi-Fi
      // reconnects (the network task only runs jobs while connected).
      endCompletedRunsUploadPass();
      networkTask.scheduleJob(completedRunsUploadJob_);
    } else if (!uploadSuccess &&
               ++completedRunsUploadFailures_ >= MAX_FAILURES_PER_PASS) {
      // There were too many failures during the pass. End the pass.
      endCompletedRunsUploadPass();
    } else {
      // Reschedule the job to continue the current pass
      networkTask.scheduleJob(completedRunsUploadJob_);
    }
    return uploadSuccess;
  }
}

void UploaderComponent::endCompletedRunsUploadPass() {
  completedRunsUploadRoot_.close();
  DLFLIB_LOG_INFO(
      "[UploaderComponent] Done uploading completed runs (failures: %d)",
      completedRunsUploadFailures_);

  // A run completed during the pass. Start a new pass.
  if (completedRunsUploadRequested_) {
    dlf::net::NetworkTask::instance().scheduleJob(completedRunsUploadJob_);
  }
}

bool UploaderComponent::activeRunsUploadJobFn() {
  // Get UUID and elapsedSecs for each active run
  char uuids[MAX_ACTIVE_RUNS][37];
  float elapsedSecs[MAX_ACTIVE_RUNS];
  size_t numActiveRuns = 0;
  logger_->forEachActiveRun([&](Run& run) {
    if (numActiveRuns < MAX_ACTIVE_RUNS) {
      snprintf(uuids[numActiveRuns], sizeof(uuids[numActiveRuns]), "%s",
               run.uuid());
      elapsedSecs[numActiveRuns] = run.elapsedSecs();
      numActiveRuns++;
    }
  });

  // Note that no file locks are needed when uploading, since the only file
  // writer (the flusher task) only appends to the files past the size a read
  // handle captures when opened, while the upload will only read up to that
  // size. If the run closes during the upload, its directory stays in place,
  // since only completedRunsUploadJobFn deletes run directories, and it runs on
  // the same task (the network task).
  bool allSucceeded{true};
  for (size_t i = 0; i < numActiveRuns; ++i) {
    DLFLIB_LOG_INFO(
        "[UploaderComponent][activeRunsUpload] Attempting upload for "
        "active run %s",
        uuids[i]);

    char runDirPath[128];
    dlf::util::joinPath(runDirPath, sizeof(runDirPath), fsDir_, uuids[i]);
    fs::File runDir = fs_.open(runDirPath);
    if (!runDir || !runDir.isDirectory()) {
      DLFLIB_LOG_WARNING(
          "[UploaderComponent][activeRunsUpload] Invalid run dir %s. "
          "Skipping.",
          runDirPath);
      allSucceeded = false;
      continue;
    }

    const bool uploadSuccess{uploadRunChunked(runDir, runDir.name(),
                                              /*isActive=*/true,
                                              /*finalize=*/false,
                                              elapsedSecs[i])};

    if (uploadSuccess) {
      DLFLIB_LOG_INFO(
          "[UploaderComponent][activeRunsUpload] Upload successful");
    } else {
      DLFLIB_LOG_ERROR("[UploaderComponent][activeRunsUpload] Upload failed");
      allSucceeded = false;
    }

    runDir.close();
  }

  // The next upload is one interval after this one finishes
  dlf::net::NetworkTask::instance().scheduleJob(
      activeRunsUploadJob_, options_.activeRunsUploadIntervalSecs * 1000);
  return allSucceeded;
}

WiFiClient* UploaderComponent::getWiFiClient(bool secure) {
  if (secure) {
    if (!wifiClientSecure_) {
      // See SafeWiFiClientSecure for why plain WiFiClientSecure isn't used
      wifiClientSecure_ =
          dlf::util::make_unique<dlf::util::SafeWiFiClientSecure>();
      if (options_.caCert != nullptr) {
        wifiClientSecure_->setCACert(options_.caCert);
      } else {
        wifiClientSecure_->setInsecure();
      }
    }
    return wifiClientSecure_.get();
  } else {
    if (!wifiClient_) {
      wifiClient_ = dlf::util::make_unique<WiFiClient>();
    }
    return wifiClient_.get();
  }
}

void UploaderComponent::stopClients() {
  if (wifiClientSecure_) {
    wifiClientSecure_->stop();
  }
  if (wifiClient_) {
    wifiClient_->stop();
  }
}

bool UploaderComponent::deleteRunDir(fs::File runDir, const char* runDirPath) {
  if (!runDir || !runDir.isDirectory() || !runDirPath) {
    return false;
  }

  runDir.rewindDirectory();

  char path[128];
  while (fs::File file = runDir.openNextFile()) {
    dlf::util::joinPath(path, sizeof(path), runDirPath, file.name());
    file.close();

    if (!fs_.remove(path)) {
      // Continue best-effort deletion, but log failure
      DLFLIB_LOG_WARNING("[UploaderComponent] Failed to remove %s", path);
    }
  }

  const bool ok = fs_.rmdir(runDirPath);
  runDir.close();
  return ok;
}

bool UploaderComponent::uploadRunChunked(fs::File runDir, const char* runUuid,
                                         bool isActive, bool finalize,
                                         float durationS, size_t maxChunkSize) {
  if (!runDir) {
    DLFLIB_LOG_ERROR("[UploaderComponent][uploadRunChunked] No file to upload");
    return false;
  }

  if (!runUuid) {
    DLFLIB_LOG_ERROR("[UploaderComponent][uploadRunChunked] Invalid run UUID");
    return false;
  }

  char baseUrl[256];
  snprintf(baseUrl, sizeof(baseUrl), endpointFmt_, runUuid);
  char chunkUrl[256];
  snprintf(chunkUrl, sizeof(chunkUrl), "%s/chunk", baseUrl);
  char finalizeUrl[256];
  snprintf(finalizeUrl, sizeof(finalizeUrl), "%s/finalize", baseUrl);

  char runDirPath[128];
  dlf::util::joinPath(runDirPath, sizeof(runDirPath), fsDir_, runUuid);
  char progressFilePath[128];
  dlf::util::joinPath(progressFilePath, sizeof(progressFilePath), runDirPath,
                      UPLOAD_PROGRESS_FILE);

  // Load persisted upload progress
  UploadProgress progress;
  loadUploadProgress(progressFilePath, progress);
  DLFLIB_LOG_INFO(
      "[UploaderComponent][uploadRunChunked] Starting upload for %s "
      "(next byte offsets: meta=%u polled=%u event=%u)",
      runUuid, progress.meta.nextByteOffset, progress.polled.nextByteOffset,
      progress.event.nextByteOffset);

  // Free the TLS session on every return, so that the next network job has the
  // heap. Declared before the HTTPClient so that it runs after
  // HTTPClient::end().
  struct StopClientsOnExit {
    UploaderComponent& uploader;
    ~StopClientsOnExit() { uploader.stopClients(); }
  } stopClientsOnExit{*this};

  WiFiClient* wifiClient = getWiFiClient(strncmp(chunkUrl, "https", 5) == 0);
  HTTPClient httpClient;
  // Use an RAII guard to automatically end the HTTPClient when it goes out of
  // scope
  dlf::util::HTTPClientGuard httpClientGuard{httpClient};
  httpClient.setReuse(true);  // keep the TLS session alive between requests
  httpClient.setTimeout(options_.chunkUploadTimeoutMs);
  if (!httpClient.begin(*wifiClient, chunkUrl)) {
    DLFLIB_LOG_ERROR(
        "[UploaderComponent][uploadRunChunked] HTTPClient::begin failed");
    return false;
  }

  // Upload remaining data for each file
  struct FileEntry {
    const char* name;
    FileProgress& progress;
  };
  FileEntry entries[] = {
      {METAFILE_NAME, progress.meta},
      {"event.dlf", progress.event},
      {"polled.dlf", progress.polled},
  };
  constexpr size_t numEntries = sizeof(entries) / sizeof(entries[0]);
  size_t numFilesUploaded = 0;
  for (FileEntry& entry : entries) {
    const char* filename = entry.name;
    uint32_t& nextChunkNum = entry.progress.nextChunkNum;
    uint32_t& nextByteOffset = entry.progress.nextByteOffset;

    // Open the file
    char filePath[128];
    dlf::util::joinPath(filePath, sizeof(filePath), runDirPath, filename);
    fs::File file;
    if (fs_.exists(filePath)) {
      file = fs_.open(filePath, "r");
    }
    if (!file) {
      DLFLIB_LOG_INFO(
          "[UploaderComponent][uploadRunChunked] %s not found, skipping",
          filename);
      continue;
    }

    const size_t fileSize = file.size();
    if (fileSize == 0) {
      file.close();
      DLFLIB_LOG_INFO(
          "[UploaderComponent][uploadRunChunked] %s is empty, skipping",
          filename);
      continue;
    }

    if (nextByteOffset >= fileSize) {
      file.close();
      DLFLIB_LOG_INFO(
          "[UploaderComponent][uploadRunChunked] %s already fully uploaded "
          "(%u bytes)",
          filename, nextByteOffset);
      ++numFilesUploaded;
      continue;
    }

    // Seek to the next byte to upload
    if (!file.seek(nextByteOffset)) {
      file.close();
      DLFLIB_LOG_ERROR(
          "[UploaderComponent][uploadRunChunked] Seek failed for %s", filePath);
      return false;
    }

    DLFLIB_LOG_INFO(
        "[UploaderComponent][uploadRunChunked] Uploading %s starting at byte "
        "%u/%zu",
        filename, nextByteOffset, fileSize);

    // Send chunks to backend
    while (nextByteOffset < fileSize) {
      const size_t remaining = fileSize - nextByteOffset;
      const size_t chunkBytes =
          (remaining < maxChunkSize) ? remaining : maxChunkSize;
      if (!sendChunk(httpClient, runUuid, nextChunkNum, file, chunkBytes,
                     isActive, durationS)) {
        file.close();
        DLFLIB_LOG_ERROR(
            "[UploaderComponent][uploadRunChunked] Chunk %u (byte %u) failed "
            "for %s. Aborting upload.",
            nextChunkNum, nextByteOffset, filename);
        return false;
      }

      nextChunkNum++;
      nextByteOffset += chunkBytes;
      DLFLIB_LOG_INFO(
          "[UploaderComponent][uploadRunChunked] %s chunk OK, %u/%zu bytes "
          "uploaded",
          filename, nextByteOffset, fileSize);

      // Update progress after each successful chunk
      saveUploadProgress(progressFilePath, progress);
    }

    file.close();
    ++numFilesUploaded;
  }

  if (!finalize) {
    return true;
  }

  if (numFilesUploaded == 0) {
    DLFLIB_LOG_WARNING(
        "[UploaderComponent][uploadRunChunked] No files to finalize for %s",
        runUuid);
    // Treat as a failure so that retention does not delete the run
    return false;
  }

  // A file that was missing, so we log that this occurred.
  if (numFilesUploaded < numEntries) {
    DLFLIB_LOG_WARNING(
        "[UploaderComponent][uploadRunChunked] Finalizing %s with only %zu of "
        "%zu files uploaded. If retention deletes this run, the missing file "
        "is lost.",
        runUuid, numFilesUploaded, numEntries);
  }

  // Send finalize request
  if (!sendFinalizeRequest(finalizeUrl, runUuid, isActive)) {
    DLFLIB_LOG_ERROR(
        "[UploaderComponent][uploadRunChunked] Finalize request failed for %s",
        runUuid);
    return false;
  }

  DLFLIB_LOG_INFO(
      "[UploaderComponent][uploadRunChunked] Upload complete for %s", runUuid);
  return true;
}

bool UploaderComponent::sendChunk(HTTPClient& httpClient, const char* runUuid,
                                  uint32_t chunkNumber, fs::File& file,
                                  size_t chunkBytes, bool isActive,
                                  float durationS) {
  signer_.writeAuthHeaders(httpClient, runUuid);
  httpClient.addHeader("x-filename", file.name());
  httpClient.addHeader("x-chunk-number", String(chunkNumber));
  httpClient.addHeader("Content-Type", "application/octet-stream");
  if (isActive) {
    httpClient.addHeader("x-is-active", "true");
    if (durationS > 0.0f) {
      httpClient.addHeader("x-duration-s", String(durationS, 1));
    }
  }

  int code = httpClient.sendRequest("POST", &file, chunkBytes);
  if (code < 200 || code >= 300) {
    DLFLIB_LOG_ERROR("[UploaderComponent][sendChunk] Server returned %d", code);
    return false;
  }

  return true;
}

bool UploaderComponent::sendFinalizeRequest(const char* finalizeUrl,
                                            const char* runUuid,
                                            bool isActive) {
  WiFiClient* wifiClient = getWiFiClient(strncmp(finalizeUrl, "https", 5) == 0);
  HTTPClient httpClient;
  dlf::util::HTTPClientGuard httpClientGuard{httpClient};
  if (!httpClient.begin(*wifiClient, finalizeUrl)) {
    DLFLIB_LOG_ERROR(
        "[UploaderComponent][sendFinalizeRequest] HTTPClient::begin failed");
    return false;
  }

  signer_.writeAuthHeaders(httpClient, runUuid);
  httpClient.addHeader("x-is-active", isActive ? "true" : "false");

  int code = httpClient.POST("");
  if (code < 200 || code >= 300) {
    DLFLIB_LOG_ERROR(
        "[UploaderComponent][sendFinalizeRequest] Server returned %d", code);
    return false;
  }

  DLFLIB_LOG_INFO(
      "[UploaderComponent][sendFinalizeRequest] Finalize accepted (%d)", code);
  return true;
}

bool UploaderComponent::loadUploadProgress(const char* progressFilePath,
                                           UploadProgress& progress) {
  if (!fs_.exists(progressFilePath)) {
    return false;
  }
  fs::File progressFile = fs_.open(progressFilePath, "r");
  if (!progressFile) {
    return false;
  }

  // A file of the wrong size (e.g. a partial write) is ignored, restarting the
  // upload from the beginning
  UploadProgress loaded;
  if (progressFile.size() == sizeof(loaded)) {
    progressFile.read(reinterpret_cast<uint8_t*>(&loaded), sizeof(loaded));
  }
  progressFile.close();

  progress = loaded;
  return true;
}

bool UploaderComponent::saveUploadProgress(const char* progressFilePath,
                                           const UploadProgress& progress) {
  fs::File progressFile = fs_.open(progressFilePath, "w", true);
  if (!progressFile) {
    DLFLIB_LOG_ERROR("[UploaderComponent][saveUploadProgress] Cannot write %s",
                     progressFilePath);
    return false;
  }

  progressFile.write(reinterpret_cast<const uint8_t*>(&progress),
                     sizeof(progress));
  progressFile.close();
  return true;
}

}  // namespace dlf::components