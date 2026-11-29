/* UI fixtures. Job commands are labels only. */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "monitor.h"
#include "scheduler.h"
#include "output.h"

static JobInfo jobs[24] = {
    {1,2154,1,JOB_RUNNING,-1,0,"demo"},
    {2,0,2,JOB_QUEUED,-1,0,"waiting-demo"},
    {3,4203,1,JOB_RUNNING,-1,0,"quick-scan"}
};
static int count=3;
static unsigned scan_runtime;
static time_t last_sample;
static time_t started;

int monitor_start(void) { return 0; }
void monitor_stop(void) {}
int monitor_get_processes(ProcessInfo *list,size_t cap)
{
    time_t now=time(NULL);
    if (!started) started=last_sample=now;
    if (jobs[2].status==JOB_RUNNING && now>last_sample) {
        scan_runtime+=(unsigned)(now-last_sample);
        if (scan_runtime>=15) {
            jobs[2].status=JOB_FINISHED;
            jobs[2].exit_code=0;
        }
    }
    if (jobs[2].status>=JOB_FINISHED && jobs[1].status==JOB_QUEUED) {
        jobs[1].pid=4202;
        jobs[1].status=JOB_RUNNING;
    }
    last_sample=now;
    ProcessInfo demo[]={
        {2154,1,"demo-parent",jobs[0].status==JOB_PAUSED?'T':'R',12.3,54000,10},
        {3101,now-started>=5?1:2154,"demo-child",'S',2.1,82000,20},
        {567,2154,"demo-paused",'T',0,32000,30},
        {568,2154,"demo-zombie",'Z',0,0,40},
        {6110,1,"cpu-worker",'R',92.0,46000,50},
        {6111,1,"idle-service",'S',0.1,12000,60},
        {6112,6111,"service-child",'S',1.0,9000,70},
        {7100,1,"reef-server",'R',31.0,48000,102},
        {7101,7100,"reef-reader",'S',0.3,8000,103},
        {7102,7100,"reef-writer",'R',24.0,12000,104},
        {7200,1,"tide-clock",'S',0.1,3200,105},
        {4203,1,"quick-scan",jobs[2].status==JOB_PAUSED?'T':'R',
         jobs[2].status==JOB_PAUSED?0.0:48.0,24000,80}
    };
    size_t n=0;
    for (size_t i=0;i<sizeof(demo)/sizeof(demo[0]) && n<cap;++i) {
        if (demo[i].pid==jobs[0].pid && jobs[0].status==JOB_CANCELED) continue;
        if (demo[i].pid==jobs[2].pid && jobs[2].status>=JOB_FINISHED) continue;
        list[n++]=demo[i];
    }
    if (n<cap && (jobs[1].status==JOB_RUNNING || jobs[1].status==JOB_PAUSED)) {
        int paused=jobs[1].status==JOB_PAUSED;
        list[n++]=(ProcessInfo){4202,1,"waiting-demo",paused?'T':'R',
                                paused?0.0:18.0,16000,90};
    }
    return (int)n;
}
int monitor_get_system_info(SystemInfo *info)
{
    *info=(SystemInfo){23.7,8000000,2000000,2000000,100000};
    return 0;
}
int scheduler_start(size_t slots) { (void)slots; return 0; }
void scheduler_stop(void) {}
int scheduler_add_job(const char *const argv[],int priority)
{
    if (!argv || !argv[0]) return -EINVAL;
    if (count==24) return -ENOSPC;
    JobInfo job={.job_id=count+1,.priority=priority,.status=JOB_QUEUED,.exit_code=-1};
    size_t used=0;
    for (int i=0;argv[i];++i) {
        int n=snprintf(job.command+used,sizeof(job.command)-used,"%s%s",i?" ":"",argv[i]);
        if (n<0 || (size_t)n>=sizeof(job.command)-used) return -E2BIG;
        used+=(size_t)n;
    }
    jobs[count++]=job;
    return job.job_id;
}
int scheduler_pause_job(int id)
{
    if (id<1 || id>count || jobs[id-1].status!=JOB_RUNNING) return -EINVAL;
    jobs[id-1].status=JOB_PAUSED;
    return 0;
}
int scheduler_resume_job(int id)
{
    if (id<1 || id>count || jobs[id-1].status!=JOB_PAUSED) return -EINVAL;
    jobs[id-1].status=JOB_RUNNING;
    return 0;
}
int scheduler_stop_job(int id)
{
    if (id<1 || id>count || jobs[id-1].status>=JOB_FINISHED) return -EINVAL;
    jobs[id-1].status=JOB_CANCELED;
    return 0;
}
int scheduler_get_jobs(JobInfo *out,size_t cap)
{
    size_t n=(size_t)count<cap?(size_t)count:cap;
    memcpy(out,jobs,n*sizeof(*out));
    return (int)n;
}
int output_get_log(int id,OutputLog *out,size_t cap)
{
    static OutputLog history[32]={{1,OUTPUT_STDOUT,"Processing..."},{2,OUTPUT_STDERR,"Demo warning"}};
    static size_t n=2;
    static time_t last;
    if (id<1 || id>count) return -ENOENT;
    if (id==2 && jobs[1].pid && cap) {
        out[0]=(OutputLog){1,OUTPUT_STDOUT,"Worker started in released slot"};
        return 1;
    }
    if (id==3) {
        if (!cap) return 0;
        out[0]=(OutputLog){.sequence=1+scan_runtime,.stream=OUTPUT_STDOUT};
        snprintf(out[0].text,sizeof(out[0].text),"Scan progress: %u/15 seconds",
                 scan_runtime>15?15:scan_runtime);
        return 1;
    }
    if (id!=1) return 0;
    time_t now=time(NULL);
    if (now!=last && jobs[0].status==JOB_RUNNING) {
        if (n==32) {memmove(history,history+1,31*sizeof(*history)); --n;}
        history[n].sequence=history[n-1].sequence+1;
        history[n].stream=OUTPUT_STDOUT;
        snprintf(history[n].text,sizeof(history[n].text),"Mock sample %llu",(unsigned long long)history[n].sequence);
        ++n;
        last=now;
    }
    size_t take=n<cap?n:cap;
    memcpy(out,history+n-take,take*sizeof(*out));
    return (int)take;
}
int scheduler_get_job_times(int id,JobTimes *out)
{
    if (!out) return -EINVAL;
    for (int i=0;i<count;++i) {
        if (jobs[i].job_id!=id) continue;
        memset(out,0,sizeof(*out));  /* fixtures carry no timing */
        clock_gettime(CLOCK_REALTIME,&out->submit_time);
        if (jobs[i].status!=JOB_QUEUED) out->start_time=out->submit_time;
        return 0;
    }
    return -ENOENT;
}
int scheduler_set_log_dir(const char *dir) { (void)dir; return 0; }
int scheduler_get_log_dir(char *buf,size_t cap) { (void)buf; (void)cap; return -ENOENT; }

int scheduler_get_decision(int id, SchedulerDecision *d) { (void)id; *d=(SchedulerDecision){0}; return 0; }
