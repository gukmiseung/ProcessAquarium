#include <assert.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <stdlib.h>
#include <unistd.h>
#include "scheduler.h"
#include "output.h"

static void wait_status(int id, JobStatus expected)
{
    for (int i=0;i<300;i++) {
        JobInfo jobs[128]; int n=scheduler_get_jobs(jobs,128);
        for(int j=0;j<n;j++) if(jobs[j].job_id==id && jobs[j].status==expected) return;
        struct timespec pause={0,10000000L}; nanosleep(&pause,NULL);
    }
    assert(!"job did not reach expected status");
}

static JobInfo get_job(int id)
{
    JobInfo jobs[128]; int n=scheduler_get_jobs(jobs,128);
    for(int i=0;i<n;i++) if(jobs[i].job_id==id) return jobs[i];
    assert(!"missing job"); return jobs[0];
}

static SchedulerDecision decision_for(int id)
{
    SchedulerDecision decision;
    assert(scheduler_get_decision(id, &decision) == 0);
    return decision;
}

static void test_hrrn(void)
{
    const char *const slow[] = {"/bin/sleep", "0.45", NULL};
    const char *const fast[] = {"/bin/sleep", "0.01", NULL};
    const char *const gate[] = {"/bin/sleep", "90", NULL};
    scheduler_set_log_dir(NULL);   /* 테스트가 ./logs 를 남기지 않도록 파일 로그 끔 */
    assert(scheduler_start(1) == 0);
    int first = scheduler_add_job(slow, SCHEDULER_AUTO_PRIORITY);
    wait_status(first, JOB_FINISHED);
    assert(decision_for(first).samples == 0);
    int second = scheduler_add_job(fast, SCHEDULER_AUTO_PRIORITY);
    wait_status(second, JOB_FINISHED);
    assert(decision_for(second).global_estimate);

    /* Keep the slot occupied so arrival order and dispatch order can differ. */
    for (int protected = 0; protected <= 1; ++protected) {
        int blocker = scheduler_add_job(gate, SCHEDULER_AUTO_PRIORITY);
        wait_status(blocker, JOB_RUNNING);
        int older = scheduler_add_job(slow, SCHEDULER_AUTO_PRIORITY);
        if (protected) sleep(31);
        int newer = scheduler_add_job(fast, SCHEDULER_AUTO_PRIORITY);
        struct timespec settle = {0, 120000000};
        nanosleep(&settle, NULL);
        assert(scheduler_stop_job(blocker) == 0);
        if (protected) {
            wait_status(older, JOB_RUNNING);
            assert(get_job(newer).status == JOB_QUEUED);
            assert(decision_for(older).protected_wait);
        } else {
            wait_status(newer, JOB_FINISHED);
            assert(get_job(older).status != JOB_FINISHED);
            assert(decision_for(newer).samples == 1);
            assert(!decision_for(newer).global_estimate);
            assert(decision_for(newer).estimate_ms < decision_for(older).estimate_ms);
        }
        wait_status(older, JOB_FINISHED);
        wait_status(newer, JOB_FINISHED);
    }
    scheduler_stop();
}

int main(void)
{
    test_hrrn();
    puts("HRRN tests passed");
    return 0;
}
