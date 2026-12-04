#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/reboot.h>
#include <linux/rtc.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/random.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define CHECK(test) do { \
    if (!(test)) { \
        fprintf(stderr, "RTC failure at line %d: %s, errno=%d\n", __LINE__, #test, errno); \
        exit(1); \
    } \
} while (0)

static unsigned records;

static void record(const char *name)
{
    printf("ABI rtc.%s 0 0 0 0 0 -\n", name);
    records++;
}

static struct rtc_time calendar(time_t seconds)
{
    struct tm tm;
    CHECK(gmtime_r(&seconds, &tm));
    return (struct rtc_time){tm.tm_sec, tm.tm_min, tm.tm_hour, tm.tm_mday, tm.tm_mon,
                             tm.tm_year, tm.tm_wday, tm.tm_yday, tm.tm_isdst};
}

static time_t epoch(const struct rtc_time *date)
{
    struct tm tm = {.tm_sec = date->tm_sec, .tm_min = date->tm_min, .tm_hour = date->tm_hour,
                    .tm_mday = date->tm_mday, .tm_mon = date->tm_mon, .tm_year = date->tm_year};
    return timegm(&tm);
}

static time_t read_rtc(int fd)
{
    struct rtc_time date;
    CHECK(ioctl(fd, RTC_RD_TIME, &date) == 0);
    return epoch(&date);
}

static void poll_event(int fd, unsigned type)
{
    struct pollfd wait = {.fd = fd, .events = POLLIN};
    unsigned long event;
    CHECK(poll(&wait, 1, 5000) == 1 && (wait.revents & POLLIN));
    CHECK(read(fd, &event, sizeof(event)) == sizeof(event));
    CHECK((event & (RTC_IRQF | RTC_AF | RTC_UF)) == (RTC_IRQF | type) && event >> 8);
}

static void no_event(int fd, int timeout)
{
    struct pollfd wait = {.fd = fd, .events = POLLIN};
    unsigned long event;
    CHECK(poll(&wait, 1, timeout) == 0);
    CHECK(read(fd, &event, sizeof(event)) == -1 && errno == EAGAIN);
}

static void set_alarm(int fd, time_t seconds)
{
    struct rtc_wkalrm alarm = {.enabled = 1, .time = calendar(seconds)};
    CHECK(ioctl(fd, RTC_WKALM_SET, &alarm) == 0);
}

static void block_and_rng(void)
{
    int file = open("/rtc-irq-data", O_CREAT | O_TRUNC | O_RDWR, 0600);
    CHECK(file >= 0);
    unsigned char written[4096], readback[sizeof(written)];
    memset(written, 0x53, sizeof(written));
    for (unsigned i = 0; i < 16; ++i)
        CHECK(write(file, written, sizeof(written)) == sizeof(written));
    CHECK(fsync(file) == 0 && lseek(file, 0, SEEK_SET) == 0);
    for (unsigned i = 0; i < 16; ++i) {
        CHECK(read(file, readback, sizeof(readback)) == sizeof(readback));
        CHECK(memcmp(written, readback, sizeof(written)) == 0);
    }
    CHECK(close(file) == 0);
    CHECK(getrandom(readback, sizeof(readback), 0) == sizeof(readback));
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    puts("ABI BEGIN 1");
    int mounted = mount("devtmpfs", "/dev", "devtmpfs", 0, NULL) == 0;
    CHECK(mounted || errno == EBUSY);
    int fd = open("/dev/rtc0", O_RDONLY | O_NONBLOCK);
    CHECK(fd >= 0);
    CHECK(open("/dev/rtc0", O_RDONLY) == -1 && errno == EBUSY);
    time_t initial = read_rtc(fd);
    struct timespec wall;
    CHECK(clock_gettime(CLOCK_REALTIME, &wall) == 0);
    const struct rtc_time boot = {.tm_year = 126, .tm_mon = 11, .tm_mday = 31,
                                  .tm_hour = 23, .tm_min = 59, .tm_sec = 58};
    CHECK(initial >= epoch(&boot) && initial < epoch(&boot) + 30);
    CHECK(wall.tv_sec >= initial - 1 && wall.tv_sec <= initial + 1);
    record("boot-wall-and-exclusive-open");

    CHECK(ioctl(fd, RTC_RD_TIME, (void *)1) == -1 && errno == EFAULT);
    CHECK(ioctl(fd, 0xdeadbeef, 0) == -1 && errno == ENOTTY);
    struct rtc_time invalid = calendar(initial);
    invalid.tm_mon = 12;
    CHECK(ioctl(fd, RTC_SET_TIME, &invalid) == -1 && errno == EINVAL);
    record("fault-and-invalid-date");

    struct rtc_time outside = calendar((time_t)UINT32_MAX + 1);
    struct rtc_wkalrm alarm = {.enabled = 1, .time = outside};
    CHECK(ioctl(fd, RTC_SET_TIME, &outside) == -1 && errno == ERANGE);
    CHECK(ioctl(fd, RTC_WKALM_SET, &alarm) == -1 && errno == ERANGE);
    record("counter-range");

    struct rtc_time set = boot;
    set.tm_year = 130;
    CHECK(ioctl(fd, RTC_SET_TIME, &set) == 0);
    time_t updated = read_rtc(fd);
    CHECK(updated >= epoch(&set) && updated <= epoch(&set) + 1);
    CHECK(clock_gettime(CLOCK_REALTIME, &wall) == 0 && wall.tv_sec < epoch(&set));
    record("set-device-leaves-system-wall");

    for (unsigned round = 0; round < 2; ++round) {
        time_t deadline = read_rtc(fd) + 2;
        set_alarm(fd, deadline);
        CHECK(ioctl(fd, RTC_WKALM_RD, &alarm) == 0 && alarm.enabled && epoch(&alarm.time) == deadline);
        if (!round) block_and_rng();
        poll_event(fd, RTC_AF);
        CHECK(read_rtc(fd) >= deadline);
        no_event(fd, 200);
    }
    struct rtc_time rolled = calendar(read_rtc(fd));
    CHECK(rolled.tm_year == 131 && rolled.tm_mon == 0 && rolled.tm_mday == 1);
    record("two-alarms-mixed-device-utc-rollover");

    CHECK(ioctl(fd, RTC_UIE_ON, 0) == 0);
    poll_event(fd, RTC_UF);
    CHECK(ioctl(fd, RTC_UIE_OFF, 0) == 0);
    record("second-update");

    set_alarm(fd, read_rtc(fd) - 1);
    poll_event(fd, RTC_AF);
    no_event(fd, 0);
    record("already-due-alarm");

    set_alarm(fd, read_rtc(fd) + 1);
    CHECK(ioctl(fd, RTC_AIE_OFF, 0) == 0);
    no_event(fd, 1300);
    record("alarm-disabled");

    set_alarm(fd, read_rtc(fd) + 3600);
    CHECK(close(fd) == 0);
    if (mounted) CHECK(umount("/dev") == 0);
    sync();
    printf("ABI END %u\n", records);
    CHECK(syscall(SYS_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2, LINUX_REBOOT_CMD_POWER_OFF, 0) == 0);
    return 0;
}
