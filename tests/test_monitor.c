#include <stdio.h>
#include <time.h>
#include <errno.h>
#include "monitor.h"

int main(void)
{
    ProcessInfo list[32];
    SystemInfo info;
    int failed = 0;

    if (monitor_start() < 0) {
        fprintf(stderr, "FAIL: monitor_start\n");
        return 1;
    }

    struct timespec delay = {1, 0};
    nanosleep(&delay, NULL);

    int n = monitor_get_processes(list, 32);
    int s = monitor_get_system_info(&info);

    if (n <= 0 || n > 32) {
        fprintf(stderr, "FAIL: process collection\n");
        failed = 1;
    } else {
        for (int i = 0; i < n; ++i) {
            if (list[i].pid <= 0 ||
                list[i].memory_kb < 0 ||
                list[i].cpu_usage < 0) {
                fprintf(stderr, "FAIL: invalid process data\n");
                failed = 1;
            }
        }
    }

    if (s != 0) {
        fprintf(stderr, "FAIL: system information\n");
        failed = 1;
    } else {
        if (info.total_memory <= 0 ||
            info.used_memory < 0 ||
            info.used_memory > info.total_memory ||
            info.cpu_usage < 0 ||
            info.cpu_usage > 100) {
            fprintf(stderr, "FAIL: invalid system data\n");
            failed = 1;
        }
    }

    monitor_stop();

    if (monitor_get_processes(list, 32) != -ENODEV ||
        monitor_get_system_info(&info) != -ENODEV) {
        fprintf(stderr, "FAIL: monitor shutdown\n");
        failed = 1;
    }

    if (!failed)
        printf("PASS: monitor tests\n");

    return failed;
}
