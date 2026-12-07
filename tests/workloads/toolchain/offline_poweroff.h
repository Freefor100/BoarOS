#ifndef BOAROS_TEST_OFFLINE_POWEROFF_H
#define BOAROS_TEST_OFFLINE_POWEROFF_H

#ifdef BOAROS_OFFLINE_POWER_OFF
#include <stdio.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <unistd.h>
#endif

static inline int offline_probe_exit(void)
{
#ifdef BOAROS_OFFLINE_POWER_OFF
    sync();
    if (mount(NULL, "/", NULL, MS_REMOUNT | MS_RDONLY, NULL)) {
        perror("read-only root remount");
        return 95;
    }
    puts("TOOLCHAIN root remounted read-only");
    if (fflush(stdout)) return 96;
    reboot(RB_POWER_OFF);
    perror("poweroff");
    return 97;
#else
    return 42;
#endif
}

#endif
