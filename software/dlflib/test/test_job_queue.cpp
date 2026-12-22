#include <gtest/gtest.h>

#include "dlflib/net/job_queue.h"

using dlf::net::JobQueue;

TEST(JobQueue, EmptyQueueHasNothingDue) {
  JobQueue q;
  uint32_t next{0};
  EXPECT_EQ(q.pickNext(1000, &next), -1);
  EXPECT_EQ(next, JobQueue::NO_JOB_DUE);
}

TEST(JobQueue, AddFailsWhenFull) {
  JobQueue q;
  for (size_t i{0}; i < JobQueue::MAX_JOBS; ++i) {
    EXPECT_EQ(q.registerJob("job", 0, 0), static_cast<int>(i));
  }
  EXPECT_EQ(q.registerJob("extra", 0, 0), -1);
}

TEST(JobQueue, DueJobsRunInPriorityOrder) {
  JobQueue q;
  const int jobA{q.registerJob("a", 3, 0)};
  const int jobB{q.registerJob("b", 1, 0)};
  const int jobC{q.registerJob("c", 0, 0)};
  const int jobD{q.registerJob("d", 2, 0)};
  for (int job : {jobA, jobB, jobC, jobD}) {
    q.schedule(job, 0, 0);
  }

  EXPECT_EQ(q.pickNext(0), jobC);
  EXPECT_EQ(q.pickNext(0), jobB);
  EXPECT_EQ(q.pickNext(0), jobD);
  EXPECT_EQ(q.pickNext(0), jobA);
  EXPECT_EQ(q.pickNext(0), -1);
}

TEST(JobQueue, SamePriorityRunsEarliestDueFirst) {
  JobQueue q;
  const int jobA{q.registerJob("a", 5, 0)};
  const int jobB{q.registerJob("b", 5, 0)};
  q.schedule(jobA, 0, 200);
  q.schedule(jobB, 0, 100);
  EXPECT_EQ(q.pickNext(300), jobB);
  EXPECT_EQ(q.pickNext(300), jobA);
}

TEST(JobQueue, NotYetDueJobsAreSkipped) {
  JobQueue q;
  const int jobA{q.registerJob("a", 0, 0)};
  const int jobB{q.registerJob("b", 1, 0)};
  q.schedule(jobA, 1000, 500);  // due at 1500
  q.schedule(jobB, 1000, 0);    // due at 1000

  uint32_t next{0};
  EXPECT_EQ(q.pickNext(1000, &next), jobB);
  EXPECT_EQ(next, 0u);

  EXPECT_EQ(q.pickNext(1100, &next), -1);
  EXPECT_EQ(next, 400u);

  EXPECT_EQ(q.pickNext(1500, &next), jobA);
}

TEST(JobQueue, RescheduleKeepsEarlierDueTime) {
  JobQueue q;
  const int jobA{q.registerJob("a", 0, 0)};
  q.schedule(jobA, 0, 1000);

  // Reschedule jobA for a later time (which should be ignored)
  q.schedule(jobA, 0, 5000);
  uint32_t next{0};
  EXPECT_EQ(q.pickNext(0, &next), -1);
  EXPECT_EQ(next, 1000u);

  // Reschedule jobA for an earlier time (which should become the new due time)
  q.schedule(jobA, 0, 100);
  EXPECT_EQ(q.pickNext(0, &next), -1);
  EXPECT_EQ(next, 100u);
}

TEST(JobQueue, PickedJobIsIdleAndCanRescheduleItself) {
  JobQueue q;
  const int jobA{q.registerJob("a", 0, 0)};
  q.schedule(jobA, 0, 0);
  EXPECT_EQ(q.pickNext(0), jobA);
  EXPECT_FALSE(q.isPending(jobA));

  // Rescheduling from within the job (as a recurring job does)
  q.schedule(jobA, 0, 60000);
  EXPECT_TRUE(q.isPending(jobA));
  uint32_t next{0};
  EXPECT_EQ(q.pickNext(1000, &next), -1);
  EXPECT_EQ(next, 59000u);
  EXPECT_EQ(q.pickNext(60000), jobA);
}

TEST(JobQueue, OverdueJobIsPromotedPastMaxDefer) {
  JobQueue q;
  const int jobA{q.registerJob("a", 0, 0)};
  const int jobB{q.registerJob("b", 1, 5000)};
  q.schedule(jobB, 0, 0);
  q.schedule(jobA, 0, 0);
  EXPECT_EQ(q.pickNext(0), jobA);
  q.schedule(jobA, 4999, 0);
  EXPECT_EQ(q.pickNext(4999), jobA);
  q.schedule(jobA, 5000, 0);
  // At 5000, jobB is at its maxDeferMs, so it is now promoted.
  EXPECT_EQ(q.pickNext(5000), jobB);
  EXPECT_EQ(q.pickNext(5000), jobA);
}

TEST(JobQueue, PromotedJobsRunEarliestDueFirst) {
  JobQueue q;
  const int jobA{q.registerJob("a", 3, 100)};
  const int jobB{q.registerJob("b", 1, 100)};
  q.schedule(jobA, 0, 0);   // due at 0
  q.schedule(jobB, 0, 50);  // due at 50
  // Both jobs promoted at 1000. jobA has been due longer, despite lower
  // priority.
  EXPECT_EQ(q.pickNext(1000), jobA);
  EXPECT_EQ(q.pickNext(1000), jobB);
}

TEST(JobQueue, HandlesMillisWraparound) {
  JobQueue q;
  const int jobA{q.registerJob("a", 0, 0)};
  const uint32_t now{UINT32_MAX - 100};
  q.schedule(jobA, now, 200);  // due at 99 after wrapping

  uint32_t next{0};
  EXPECT_EQ(q.pickNext(now, &next), -1);
  EXPECT_EQ(next, 200u);
  EXPECT_EQ(q.pickNext(50, &next), -1);
  EXPECT_EQ(next, 49u);
  EXPECT_EQ(q.pickNext(99), jobA);
}

TEST(JobQueue, Cancel) {
  JobQueue q;
  const int jobA{q.registerJob("a", 0, 0)};
  q.schedule(jobA, 0, 0);
  q.cancel(jobA);
  EXPECT_FALSE(q.isPending(jobA));
  uint32_t next{0};
  EXPECT_EQ(q.pickNext(0, &next), -1);
  EXPECT_EQ(next, JobQueue::NO_JOB_DUE);
}

TEST(JobQueue, InvalidIdsAreIgnored) {
  JobQueue q;
  q.schedule(-1, 0, 0);
  q.schedule(3, 0, 0);
  q.cancel(7);
  EXPECT_FALSE(q.isPending(0));
  EXPECT_EQ(q.pickNext(0), -1);
}

TEST(JobQueue, HasDue) {
  JobQueue q;
  EXPECT_FALSE(q.hasDue(0));

  const int jobA{q.registerJob("a", 0, 0)};
  q.schedule(jobA, 0, 100);
  EXPECT_FALSE(q.hasDue(99));
  EXPECT_TRUE(q.hasDue(100));

  // Picking the job makes it idle, so nothing is due
  EXPECT_EQ(q.pickNext(100), jobA);
  EXPECT_FALSE(q.hasDue(100));
}
