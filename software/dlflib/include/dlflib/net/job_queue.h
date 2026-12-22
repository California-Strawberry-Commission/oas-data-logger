#pragma once

#include <stddef.h>
#include <stdint.h>

namespace dlf::net {

/**
 * Queue of jobs which are either idle or pending with a due time.
 *
 * Jobs are registered once with `registerJob()`, then made pending with
 * `schedule()`.
 *
 * Note that JobQueue has no dependency on Arduino/FreeRTOS, and thus nowMs must
 * be passed in (such as millis()) where required.
 */
class JobQueue {
 public:
  static constexpr size_t MAX_JOBS{8};
  static constexpr uint32_t NO_JOB_DUE{UINT32_MAX};

  /**
   * Register a job. The job is idle until scheduled.
   *
   * @param name Name for logging. Must outlive the queue.
   * @param priority Lower numbers run first.
   * @param maxDeferMs Once a job has been due for at least this long, it runs
   * before any job that is merely higher priority. 0 means never promoted.
   * @return Job id, or -1 if there are already MAX_JOBS jobs.
   */
  int registerJob(const char* name, uint8_t priority, uint32_t maxDeferMs) {
    if (numJobs_ >= MAX_JOBS) {
      return -1;
    }
    jobs_[numJobs_] = Job{name, priority, maxDeferMs, false, 0};
    return static_cast<int>(numJobs_++);
  }

  /**
   * Make a job pending, due delayMs after nowMs. If the job is already pending,
   * it keeps whichever due time is earlier.
   */
  void schedule(int jobId, uint32_t nowMs, uint32_t delayMs) {
    if (!valid(jobId)) {
      return;
    }

    Job& job{jobs_[jobId]};
    const uint32_t dueMs{nowMs + delayMs};
    if (!job.pending || before(dueMs, job.dueMs)) {
      job.dueMs = dueMs;
    }
    job.pending = true;
  }

  /**
   * Sets job back to idle.
   */
  void cancel(int jobId) {
    if (valid(jobId)) {
      jobs_[jobId].pending = false;
    }
  }

  /**
   * Pick the job to run now, and mark it idle (so that it may reschedule
   * itself while it is running).
   *
   * Among the jobs that are due, jobs that have been due for at least their
   * maxDeferMs come first (earliest due first), then by priority, then
   * earliest due.
   *
   * @param msUntilNextDue If no job is due, set to the time until the next
   * pending job is due, or NO_JOB_DUE if no job is pending. Set to 0 if a job
   * is returned. May be nullptr.
   * @return Job id, or -1 if no job is due.
   */
  int pickNext(uint32_t nowMs, uint32_t* msUntilNextDue = nullptr) {
    int best{-1};
    bool bestPromoted{false};
    uint32_t nextDueIn{NO_JOB_DUE};

    for (size_t i{0}; i < numJobs_; ++i) {
      const Job& job{jobs_[i]};
      if (!job.pending) {
        continue;
      }

      const int32_t overdueMs{static_cast<int32_t>(nowMs - job.dueMs)};
      if (overdueMs < 0) {
        const uint32_t dueIn{static_cast<uint32_t>(-overdueMs)};
        if (dueIn < nextDueIn) {
          nextDueIn = dueIn;
        }
        continue;
      }

      const bool promoted{job.maxDeferMs > 0 &&
                          static_cast<uint32_t>(overdueMs) >= job.maxDeferMs};
      if (best < 0 || isBetter(job, promoted, jobs_[best], bestPromoted)) {
        best = static_cast<int>(i);
        bestPromoted = promoted;
      }
    }

    if (best >= 0) {
      jobs_[best].pending = false;
      nextDueIn = 0;
    }
    if (msUntilNextDue) {
      *msUntilNextDue = nextDueIn;
    }
    return best;
  }

  /**
   * Whether any pending job is due at nowMs.
   */
  bool hasDue(uint32_t nowMs) const {
    for (size_t i{0}; i < numJobs_; ++i) {
      if (jobs_[i].pending && !before(nowMs, jobs_[i].dueMs)) {
        return true;
      }
    }
    return false;
  }

  bool isPending(int id) const { return valid(id) && jobs_[id].pending; }

  const char* name(int id) const { return valid(id) ? jobs_[id].name : ""; }

  size_t size() const { return numJobs_; }

 private:
  struct Job {
    const char* name;
    uint8_t priority;
    uint32_t maxDeferMs;
    bool pending;
    uint32_t dueMs;
  };

  Job jobs_[MAX_JOBS]{};
  size_t numJobs_{0};

  bool valid(int jobId) const {
    return jobId >= 0 && static_cast<size_t>(jobId) < numJobs_;
  }

  static bool before(uint32_t a, uint32_t b) {
    return static_cast<int32_t>(a - b) < 0;
  }

  // Whether job `a` should run before `b`, assuming both are due.
  static bool isBetter(const Job& a, bool aPromoted, const Job& b,
                       bool bPromoted) {
    if (aPromoted != bPromoted) {
      return aPromoted;
    }
    if (!aPromoted && a.priority != b.priority) {
      return a.priority < b.priority;
    }
    return before(a.dueMs, b.dueMs);
  }
};

}  // namespace dlf::net
