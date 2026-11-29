/* Linux /proc monitor. Public lifecycle calls are serialized by main.
 * Only the worker writes samples; readers receive copies under snapshot_lock.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "monitor.h"

#ifndef PA_PROC_ROOT
#define PA_PROC_ROOT "/proc"
#endif

typedef struct {
    ProcessInfo info;
    unsigned long long ticks;
    double sampled_at;
} Sample;

static pthread_mutex_t snapshot_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t worker;
static int started, stopping;
static Sample *samples;
static size_t sample_count;
static SystemInfo system_info;
static unsigned long long last_total, last_idle;
static int have_cpu_sample;
static long ticks_per_second, page_size;

/* Bounded reads avoid depending on procfs file sizes (usually zero). */
static int read_text(const char *path, char *buf, size_t cap)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -errno;
    size_t used = 0;
    while (used < cap - 1) {
        ssize_t n = read(fd, buf + used, cap - 1 - used);
        if (n < 0) {
            if (errno == EINTR) continue;
            int error = errno;
            close(fd);
            return -error;
        }
        if (!n) break;
        used += (size_t)n;
    }
    close(fd);
    buf[used] = '\0';
    return used == cap - 1 ? -EOVERFLOW : 0;
}

static double monotonic_seconds(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0) return -1;
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

static int parse_stat(char *text, Sample *sample)
{
    char *open_paren = strchr(text, '(');
    char *close_paren = strrchr(text, ')');
    if (!open_paren || !close_paren || close_paren <= open_paren)
        return -EINVAL;
    /* comm may contain spaces and parentheses; never split the whole line. */
    size_t len = (size_t)(close_paren - open_paren - 1);
    if (len >= sizeof sample->info.name) len = sizeof sample->info.name - 1;
    memcpy(sample->info.name, open_paren + 1, len);
    sample->info.name[len] = '\0';
    char *save = NULL;
    char *token = strtok_r(close_paren + 1, " \t\n", &save);
    unsigned long long utime = 0, stime = 0;
    for (int field = 3; field <= 24; ++field) {
        if (!token) return -EINVAL;
        if (field == 3) sample->info.state = token[0];
        if (field == 4 || field == 14 || field == 15 || field == 22 || field == 24) {
            char *end;
            errno = 0;
            if (field == 4 || field == 24) {
                long long value = strtoll(token, &end, 10);
                if (errno || *end || value < 0) return -EINVAL;
                if (field == 4) {
                    if (value > INT_MAX) return -ERANGE;
                    sample->info.ppid = (pid_t)value;
                } else {
                    if ((unsigned long long)value > (unsigned long long)LONG_MAX / (unsigned long long)page_size)
                        return -ERANGE;
                    sample->info.memory_kb = (long)(value * page_size / 1024);
                }
            } else {
                unsigned long long value = strtoull(token, &end, 10);
                if (errno || *end || token[0] == '-') return -EINVAL;
                if (field == 14) utime = value;
                if (field == 15) stime = value;
                if (field == 22) sample->info.start_time = value;
            }
        }
        token = strtok_r(NULL, " \t\n", &save);
    }
    if (ULLONG_MAX - utime < stime) return -ERANGE;
    sample->ticks = utime + stime;
    return 0;
}

static int compare_pid(const void *a, const void *b)
{
    pid_t x = ((const Sample *)a)->info.pid;
    pid_t y = ((const Sample *)b)->info.pid;
    return (x > y) - (x < y);
}

static int collect_processes(Sample **out, size_t *count)
{
    DIR *dir = opendir(PA_PROC_ROOT);
    if (!dir) return -errno;
    Sample *next = NULL;
    size_t n = 0, capacity = 0;
    int result = 0;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) { if (errno) result = -errno; break; }
        char *end;
        if (entry->d_name[0] < '1' || entry->d_name[0] > '9') continue;
        errno = 0;
        long pid = strtol(entry->d_name, &end, 10);
        if (errno || *end || pid > INT_MAX) continue;
        char path[512], buf[8192];
        int length = snprintf(path, sizeof path, "%s/%ld/stat", PA_PROC_ROOT, pid);
        if (length < 0 || (size_t)length >= sizeof path) continue;
        Sample current = {0};
        current.info.pid = (pid_t)pid;
        /* Disappeared, inaccessible, or malformed entries do not abort a scan. */
        if (read_text(path, buf, sizeof buf) < 0 || parse_stat(buf, &current) < 0) continue;
        current.sampled_at = monotonic_seconds();
        if (current.sampled_at < 0) { result = -EIO; break; }
        const Sample *old = sample_count ? bsearch(&current, samples, sample_count,
                                                  sizeof *samples, compare_pid) : NULL;
        if (old && old->info.start_time == current.info.start_time && current.ticks >= old->ticks) {
            double elapsed = current.sampled_at - old->sampled_at;
            if (elapsed > 0)
                current.info.cpu_usage = 100.0 * (current.ticks - old->ticks) / ticks_per_second / elapsed;
        }
        if (n == capacity) {
            size_t new_capacity = capacity ? capacity * 2 : 256;
            if (new_capacity > INT_MAX || new_capacity > SIZE_MAX / sizeof *next) {
                result = -EOVERFLOW; break;
            }
            Sample *grown = realloc(next, new_capacity * sizeof *next);
            if (!grown) { result = -ENOMEM; break; }
            next = grown;
            capacity = new_capacity;
        }
        next[n++] = current;
    }
    closedir(dir);
    if (result < 0) { free(next); return result; }
    if (n > 1) qsort(next, n, sizeof *next, compare_pid);
    *out = next;
    *count = n;
    return 0;
}

static int collect_system(SystemInfo *info, unsigned long long *total,
                          unsigned long long *idle)
{
    char buf[16384];
    int rc = read_text(PA_PROC_ROOT "/stat", buf, sizeof buf);
    /* /proc/stat can exceed this buffer on large machines; its first line fits. */
    if (rc < 0 && rc != -EOVERFLOW) return rc;
    unsigned long long user, nice, sys, idle_ticks, wait = 0, irq = 0, soft = 0, steal = 0;
    if (sscanf(buf, "cpu %llu %llu %llu %llu %llu %llu %llu %llu",
               &user, &nice, &sys, &idle_ticks, &wait, &irq, &soft, &steal) < 4) return -EIO;
    /* guest and guest_nice are already included in user and nice. */
    *total = user + nice + sys + idle_ticks + wait + irq + soft + steal;
    *idle = idle_ticks + wait;
    info->cpu_usage = 0;
    if (have_cpu_sample && *total > last_total && *idle >= last_idle) {
        unsigned long long delta = *total - last_total, idle_delta = *idle - last_idle;
        if (idle_delta <= delta) info->cpu_usage = 100.0 * (delta - idle_delta) / delta;
    }
    rc = read_text(PA_PROC_ROOT "/meminfo", buf, sizeof buf);
    if (rc < 0) return rc;
    long available = -1, swap_free = -1;
    int got_memory = 0, got_swap = 0;
    char *save;
    for (char *line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char key[64]; long value;
        if (sscanf(line, "%63s %ld", key, &value) != 2 || value < 0) continue;
        if (!strcmp(key, "MemTotal:")) { info->total_memory = value; got_memory = 1; }
        else if (!strcmp(key, "MemAvailable:")) available = value;
        else if (!strcmp(key, "SwapTotal:")) { info->total_swap = value; got_swap = 1; }
        else if (!strcmp(key, "SwapFree:")) swap_free = value;
    }
    if (!got_memory || !got_swap || available < 0 || swap_free < 0 ||
        available > info->total_memory || swap_free > info->total_swap) return -EIO;
    info->used_memory = info->total_memory - available;
    info->used_swap = info->total_swap - swap_free;
    return 0;
}

static int refresh(void)
{
    Sample *next = NULL;
    size_t count = 0;
    SystemInfo info = {0};
    unsigned long long total, idle;
    int rc = collect_system(&info, &total, &idle);
    if (rc < 0) return rc;
    rc = collect_processes(&next, &count);
    if (rc < 0) return rc;
    pthread_mutex_lock(&snapshot_lock);
    Sample *old = samples;
    samples = next;
    sample_count = count;
    system_info = info;
    pthread_mutex_unlock(&snapshot_lock);
    free(old);
    last_total = total;
    last_idle = idle;
    have_cpu_sample = 1;
    return 0;
}

static void *monitor_worker(void *unused)
{
    (void)unused;
    for (;;) {
        /* Short sleeps bound stop latency without a busy loop. */
        for (int i = 0; i < 10; ++i) {
            struct timespec delay = {0, 50000000L};
            while (nanosleep(&delay, &delay) < 0 && errno == EINTR) {}
            pthread_mutex_lock(&snapshot_lock);
            int quit = stopping;
            pthread_mutex_unlock(&snapshot_lock);
            if (quit) return NULL;
        }
        /* Retain the last complete snapshot on a transient collection failure. */
        (void)refresh();
    }
}

int monitor_start(void)
{
    pthread_mutex_lock(&snapshot_lock);
    int active = started;
    pthread_mutex_unlock(&snapshot_lock);
    if (active) return -EALREADY;
    ticks_per_second = sysconf(_SC_CLK_TCK);
    page_size = sysconf(_SC_PAGESIZE);
    if (ticks_per_second <= 0 || page_size <= 0) return -EINVAL;
    have_cpu_sample = 0;
    int rc = refresh();
    if (rc < 0) return rc;
    pthread_mutex_lock(&snapshot_lock);
    stopping = 0;
    rc = pthread_create(&worker, NULL, monitor_worker, NULL);
    if (!rc) started = 1;
    else { free(samples); samples = NULL; sample_count = 0; }
    pthread_mutex_unlock(&snapshot_lock);
    return -rc;
}

void monitor_stop(void)
{
    pthread_mutex_lock(&snapshot_lock);
    if (!started) { pthread_mutex_unlock(&snapshot_lock); return; }
    stopping = 1;
    pthread_mutex_unlock(&snapshot_lock);
    pthread_join(worker, NULL);
    pthread_mutex_lock(&snapshot_lock);
    free(samples);
    samples = NULL;
    sample_count = 0;
    started = 0;
    pthread_mutex_unlock(&snapshot_lock);
}

int monitor_get_processes(ProcessInfo *list, size_t cap)
{
    if (!list && cap) return -EINVAL;
    pthread_mutex_lock(&snapshot_lock);
    if (!started) { pthread_mutex_unlock(&snapshot_lock); return -ENODEV; }
    size_t n = sample_count < cap ? sample_count : cap;
    for (size_t i = 0; i < n; ++i) list[i] = samples[i].info;
    pthread_mutex_unlock(&snapshot_lock);
    return (int)n;
}

int monitor_get_system_info(SystemInfo *info)
{
    if (!info) return -EINVAL;
    pthread_mutex_lock(&snapshot_lock);
    if (!started) { pthread_mutex_unlock(&snapshot_lock); return -ENODEV; }
    *info = system_info;
    pthread_mutex_unlock(&snapshot_lock);
    return 0;
}
