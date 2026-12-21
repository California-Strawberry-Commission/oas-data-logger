#include "ota_updater/ota_background_updater.h"

#include <dlflib/net/network_task.h>

#include "EzLog.h"

namespace ota {

OtaBackgroundUpdater::OtaBackgroundUpdater(const OtaUpdater::Config& cfg,
                                           const Options& opts)
    : updater_(cfg), options_(opts) {}

bool OtaBackgroundUpdater::begin() {
  if (jobId_ >= 0) {
    return true;  // already begun
  }

  dlf::net::NetworkTask& networkTask{dlf::net::NetworkTask::instance()};
  if (!networkTask.begin()) {
    return false;
  }

  jobId_ =
      networkTask.registerJob("ota", options_.priority, options_.maxDeferMs,
                              [this] { return jobFn(); });
  if (jobId_ < 0) {
    return false;  // failed to register job
  }

  networkTask.scheduleJob(jobId_, options_.initialDelayMs);
  return true;
}

bool OtaBackgroundUpdater::jobFn() {
  const auto res{updater_.updateIfAvailable(/*rebootOnSuccess=*/false)};

  if (!res.ok || !res.updateApplied) {
    // !res.ok means that the attempt failed, so try again in retryIntervalMs.
    // res.ok but !res.updateApplied means that there was no update available,
    // so check again for an update in recheckIntervalMs
    dlf::net::NetworkTask::instance().scheduleJob(
        jobId_, res.ok ? options_.recheckIntervalMs : options_.retryIntervalMs);
  }

  if (options_.onResult) {
    options_.onResult(res);
  }
  return res.ok;
}

}  // namespace ota
