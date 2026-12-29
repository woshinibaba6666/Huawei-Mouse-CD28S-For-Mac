/*
 * seize_daemon.c — root daemon mode compiled into the Huawei Mouse CD28S.app executable
 *
 * Entered via hm_seize_daemon_main() when the app re-executes itself with
 * `--seize-daemon` after administrator authorization. Because it is the same
 * executable (same code identity), TCC's Input Monitoring grant applies to
 * the app and no separate helper authorization is required.
 *
 * Minimal root daemon that opens the HUAWEI Mouse CD28/CD28S NearLink dongle
 * (VID 0x12D1, PID 0x10DB / 0x10DD) composite HID interface
 * (PrimaryUsagePage 1 / PrimaryUsage 6) with kIOHIDOptionsTypeSeizeDevice.
 *
 * This interface periodically sends vendor-private Consumer status reports;
 * in the kernel, IOHIDEventService::dispatchEvent treats keyboard-type events
 * with Down=1 as key presses and calls sleepDisplayTickle(), which requests
 * user activity and lights the display on sleep/wake. This happens before
 * user-space UserKeyMapping filtering, so hidutil mappings cannot block it.
 * Seizing the interface prevents the system HID event driver from receiving
 * these reports, eliminating the tickle.
 *
 * The pointer interface (PrimaryUsagePage 1 / PrimaryUsage 2) is a separate
 * HID device and is unaffected. In USB wired mode (0x10DA/0x10DC) the pointer
 * and keyboard share one interface, so it is not handled here (the user-space
 * huawei-mouse-remap fallback remains).
 *
 * Local control socket (/var/run/huawei-mouse-seize.sock, mode 0666):
 *   PAUSE   -> release the seizure (for temporary configuration access), auto-resume after 120 s
 *   RESUME  -> seize again
 *   STATUS  -> query status
 *
 * Compiled into the app executable by build.rs together with hid_bridge.c.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/hid/IOHIDManager.h>
#include <IOKit/hid/IOHIDDevice.h>
#include <IOKit/hid/IOHIDKeys.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#ifndef SOCK_PATH
#define SOCK_PATH "/var/run/huawei-mouse-seize.sock"
#endif

#ifndef PID_PATH
#define PID_PATH "/var/run/huawei-mouse-seize.pid"
#endif

#ifndef GUARD_PLIST_PATH
#define GUARD_PLIST_PATH "/Library/LaunchDaemons/com.local.huawei-mouse.guard.plist"
#endif

#define MAX_SLOTS 8
#define REPORT_BUF_SIZE 64
#define PAUSE_TIMEOUT_SECONDS 120
#define POLL_INTERVAL_SEC 1.0
#define CTRL_TIMEOUT_SEC 0.8

typedef struct {
    IOHIDDeviceRef dev;
    uint8_t *buf;
    int pid;
    int opened;
    int failCount;
} Slot;

static Slot g_slots[MAX_SLOTS];
static IOHIDManagerRef g_manager;
static int g_paused = 0;
static time_t g_paused_until = 0;
static volatile sig_atomic_t g_stop = 0;
/* Device hotplug / daemon-observed state change counter; the app reads dirty= from STATUS to decide whether to refresh. */
static unsigned long g_event_seq = 0;

/* State machine for the daemon's own mouse profile queries (without releasing the exclusive interface):
 * 1) ping 0xAA -> 2) read active profile index (cmd 0x05 addr 0) -> 3) read profile data.
 * When active stage / polling rate / per-stage DPI changes, g_event_seq++ so the app refreshes. */
typedef struct {
    int active;
    int step; /* 1=ping, 2=profile index, 3=profile data */
    uint8_t expect_cmd;
    uint8_t got;
    uint8_t response[64];
    double deadline;
    uint8_t profile_idx;
    int valid;
    int active_stage;
    int rate_idx;
    int dpi_x[4];
    int enabled[4];
} StatusPoll;

static StatusPoll g_poll;
static double g_last_poll = 0;

static void log_line(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void log_line(const char *fmt, ...) {
    char ts[32];
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", &tm);
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "%s ", ts);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    fflush(stderr);
    va_end(ap);
}

static void input_report_cb(void *context, IOReturn result, void *sender,
                            IOHIDReportType type, uint32_t reportID,
                            uint8_t *report, CFIndex reportLength) {
    (void)context; (void)result; (void)sender; (void)type;
    /* Response to the daemon's own query command (Report ID 0x05): pass it to the state machine and do not count it as a UI event. */
    if (reportID == 0x05 && report && reportLength >= 8) {
        if (g_poll.active && !g_poll.got && report[0] == 0x05 && report[3] == g_poll.expect_cmd) {
            CFIndex n = reportLength < 64 ? reportLength : 64;
            memcpy(g_poll.response, report, (size_t)n);
            if (n < 64) memset(g_poll.response + n, 0, 64 - (size_t)n);
            g_poll.got = 1;
        }
        return;
    }
    (void)report; (void)reportLength;
    /* Other input reports are not counted as events: the firmware periodically sends changing
     * status reports, and counting them would make the app PAUSE/refresh repeatedly.
     * Stage/DPI/polling rate are queried by hm_poll_tick; device hotplug is counted by
     * device_matched/removed callbacks. */
}

static Slot *first_opened_slot(void) {
    for (int i = 0; i < MAX_SLOTS; i++) {
        if (g_slots[i].dev && g_slots[i].opened) return &g_slots[i];
    }
    return NULL;
}

static void hm_poll_send(uint8_t cmd, uint8_t length, uint16_t addr) {
    Slot *s = first_opened_slot();
    if (!s) { g_poll.active = 0; return; }
    uint8_t frame[64];
    memset(frame, 0, sizeof frame);
    frame[0] = 0x05; /* Control Report ID of the NearLink dongle */
    frame[3] = cmd;
    frame[4] = length;
    frame[5] = (uint8_t)(addr & 0xFF);
    frame[6] = (uint8_t)((addr >> 8) & 0xFF);
    uint32_t sum = 0;
    for (int i = 3; i < 64; i++) sum += frame[i];
    frame[1] = (uint8_t)(sum & 0xFF);
    frame[2] = (uint8_t)((sum >> 8) & 0xFF);
    g_poll.expect_cmd = cmd;
    g_poll.got = 0;
    g_poll.deadline = CFAbsoluteTimeGetCurrent() + CTRL_TIMEOUT_SEC;
    IOReturn r = IOHIDDeviceSetReport(s->dev, kIOHIDReportTypeOutput, 0x05, frame, 64);
    if (r != kIOReturnSuccess) {
        static int fail_logs = 0;
        if (fail_logs++ < 5) log_line("poll send failed cmd=0x%02x IOReturn=0x%08x", cmd, (unsigned)r);
        g_poll.active = 0;
    }
}

static void hm_poll_tick(void) {
    if (g_paused) { g_poll.active = 0; return; }
    if (!first_opened_slot()) { g_poll.active = 0; return; }
    double now = CFAbsoluteTimeGetCurrent();
    if (!g_poll.active) {
        if (now - g_last_poll < POLL_INTERVAL_SEC) return;
        g_last_poll = now;
        g_poll.active = 1;
        g_poll.step = 1;
        hm_poll_send(0xAA, 0, 0);
        return;
    }
    if (!g_poll.got) {
        if (now > g_poll.deadline) {
            static int timeout_logs = 0;
            if (timeout_logs++ < 5) log_line("poll timeout step=%d", g_poll.step);
            if (g_poll.step == 1 && g_poll.valid) {
                g_poll.valid = 0;
                g_event_seq++;
                log_line("poll: no response, mark disconnected");
            }
            g_poll.active = 0;
        }
        return;
    }
    g_poll.got = 0;
    if (g_poll.step == 1) {
        if (g_poll.response[8] != 0xFF) {
            if (g_poll.valid) {
                g_poll.valid = 0;
                g_event_seq++;
                log_line("poll: mouse asleep / link down");
            }
            g_poll.active = 0;
            return;
        }
        g_poll.step = 2;
        hm_poll_send(0x05, 0x38, 0x0000);
    } else if (g_poll.step == 2) {
        uint8_t idx = g_poll.response[8];
        if (idx >= 5) { g_poll.active = 0; return; }
        g_poll.profile_idx = idx;
        g_poll.step = 3;
        hm_poll_send(0x05, 0x38, (uint16_t)((uint16_t)idx << 7));
    } else if (g_poll.step == 3) {
        uint8_t *profile = g_poll.response + 8;
        int rate_idx = profile[11];
        int stage = (profile[12] <= 3) ? (int)profile[12] + 1 : -1;
        int dpi[4];
        int enabled[4];
        for (int i = 0; i < 4; i++) {
            int off = 14 + i * 9;
            enabled[i] = profile[off] != 0;
            uint16_t raw = (uint16_t)profile[off + 2] | ((uint16_t)profile[off + 3] << 8);
            dpi[i] = ((int)raw + 1) * 50;
        }
        int changed = !g_poll.valid || g_poll.active_stage != stage || g_poll.rate_idx != rate_idx;
        for (int i = 0; i < 4; i++) {
            if (g_poll.dpi_x[i] != dpi[i] || g_poll.enabled[i] != enabled[i]) changed = 1;
        }
        if (changed) {
            log_line("poll state: rate_idx=%d stage=%d", rate_idx, stage);
            g_poll.valid = 1;
            g_poll.active_stage = stage;
            g_poll.rate_idx = rate_idx;
            memcpy(g_poll.dpi_x, dpi, sizeof dpi);
            memcpy(g_poll.enabled, enabled, sizeof enabled);
            g_event_seq++;
        }
        g_poll.active = 0;
    } else {
        g_poll.active = 0;
    }
}

static Slot *find_slot(IOHIDDeviceRef dev) {
    for (int i = 0; i < MAX_SLOTS; i++) {
        if (g_slots[i].dev == dev) return &g_slots[i];
    }
    return NULL;
}

static void release_slot(Slot *s) {
    if (!s || !s->dev || !s->opened) return;
    IOHIDDeviceUnscheduleFromRunLoop(s->dev, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
    IOHIDDeviceRegisterInputReportCallback(s->dev, s->buf, REPORT_BUF_SIZE, NULL, NULL);
    IOHIDDeviceClose(s->dev, kIOHIDOptionsTypeNone);
    s->opened = 0;
    log_line("released pid=0x%04x", s->pid);
}

static void release_all(void) {
    for (int i = 0; i < MAX_SLOTS; i++) release_slot(&g_slots[i]);
}

static void try_seize(Slot *s) {
    if (!s || !s->dev || s->opened || g_paused) return;
    if (!s->buf) s->buf = calloc(1, REPORT_BUF_SIZE);
    if (!s->buf) return;

    IOReturn r = IOHIDDeviceOpen(s->dev, kIOHIDOptionsTypeSeizeDevice);
    if (r == kIOReturnSuccess) {
        s->opened = 1;
        s->failCount = 0;
        IOHIDDeviceRegisterInputReportCallback(s->dev, s->buf, REPORT_BUF_SIZE, input_report_cb, s);
        IOHIDDeviceScheduleWithRunLoop(s->dev, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
        log_line("seized composite HID interface pid=0x%04x", s->pid);
    } else if (r != kIOReturnExclusiveAccess) {
        if (s->failCount++ % 60 == 0) {
            log_line("seize failed pid=0x%04x: IOReturn=0x%08x", s->pid,
                     (unsigned)r);
        }
    }
}

static void seize_all(void) {
    for (int i = 0; i < MAX_SLOTS; i++) try_seize(&g_slots[i]);
}

static int opened_count(void) {
    int n = 0;
    for (int i = 0; i < MAX_SLOTS; i++) if (g_slots[i].dev && g_slots[i].opened) n++;
    return n;
}

static int device_count(void) {
    int n = 0;
    for (int i = 0; i < MAX_SLOTS; i++) if (g_slots[i].dev) n++;
    return n;
}

static void device_matched_cb(void *context, IOReturn result, void *sender, IOHIDDeviceRef device) {
    (void)context; (void)result; (void)sender;
    if (find_slot(device)) return;

    CFTypeRef pidRef = IOHIDDeviceGetProperty(device, CFSTR(kIOHIDProductIDKey));
    if (!pidRef) return;
    int pid = 0;
    CFNumberGetValue((CFNumberRef)pidRef, kCFNumberIntType, &pid);
    /* Handle only the NearLink dongle (0x10DB / 0x10DD) composite interface */
    if (pid != 0x10DB && pid != 0x10DD) return;

    for (int i = 0; i < MAX_SLOTS; i++) {
        if (!g_slots[i].dev) {
            CFRetain(device);
            g_slots[i].dev = device;
            g_slots[i].pid = pid;
            g_slots[i].opened = 0;
            g_slots[i].buf = NULL;
            log_line("found composite HID interface pid=0x%04x", pid);
            try_seize(&g_slots[i]);
            g_poll.active = 0;
            g_poll.valid = 0;
            g_last_poll = 0;
            g_event_seq++;
            return;
        }
    }
    log_line("no free slot for pid=0x%04x", pid);
}

static void device_removed_cb(void *context, IOReturn result, void *sender, IOHIDDeviceRef device) {
    (void)context; (void)result; (void)sender;
    Slot *s = find_slot(device);
    if (!s) return;
    release_slot(s);
    free(s->buf);
    CFRelease(s->dev);
    log_line("removed composite HID interface pid=0x%04x", s->pid);
    memset(s, 0, sizeof(*s));
    g_poll.active = 0;
    g_poll.valid = 0;
    g_last_poll = 0;
    g_event_seq++;
}

static int setup_socket(void) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("socket");
        return -1;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    strlcpy(addr.sun_path, SOCK_PATH, sizeof addr.sun_path);

    unlink(SOCK_PATH);
    if (bind(fd, (struct sockaddr *)&addr, sizeof addr) != 0) {
        perror("bind");
        close(fd);
        return -1;
    }
    chmod(SOCK_PATH, 0666);
    if (listen(fd, 16) != 0) {
        perror("listen");
        close(fd);
        return -1;
    }
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    return fd;
}

static void handle_socket_requests(int listen_fd) {
    for (;;) {
        int c = accept(listen_fd, NULL, NULL);
        if (c < 0) break;
        struct timeval tv = {0, 200000};
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        char buf[64];
        memset(buf, 0, sizeof buf);
        ssize_t n = recv(c, buf, sizeof(buf) - 1, 0);
        if (n > 0) {
            /* Trim whitespace */
            char *p = buf;
            while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
            char *e = p + strlen(p);
            while (e > p && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) *--e = 0;

            char reply[128];
            if (strcasecmp(p, "QUIT") == 0) {
                /* Disable the screen-wake guard: remove the LaunchDaemon so it will not start at
                 * boot again, reply and exit immediately; the kernel closes the HID handle and
                 * releases the seizure. */
                log_line("QUIT requested; exiting");
                unlink(GUARD_PLIST_PATH);
                (void)send(c, "OK QUIT\n", 8, 0);
                close(c);
                unlink(SOCK_PATH);
                unlink(PID_PATH);
                _exit(0);
            } else if (strcasecmp(p, "PAUSE") == 0) {
                if (!g_paused) {
                    g_paused = 1;
                    g_paused_until = time(NULL) + PAUSE_TIMEOUT_SECONDS;
                    release_all();
                    log_line("PAUSE requested (auto-resume in %ds)", PAUSE_TIMEOUT_SECONDS);
                }
                snprintf(reply, sizeof reply, "OK PAUSED\n");
            } else if (strcasecmp(p, "RESUME") == 0) {
                if (g_paused) {
                    g_paused = 0;
                    log_line("RESUME requested");
                }
                g_paused_until = 0;
                seize_all();
                snprintf(reply, sizeof reply, "OK RESUME seized=%d\n", opened_count());
            } else if (strcasecmp(p, "STATUS") == 0) {
                snprintf(reply, sizeof reply, "STATUS paused=%d seized=%d devices=%d dirty=%lu poll=3\n",
                         g_paused, opened_count(), device_count(), g_event_seq);
            } else {
                snprintf(reply, sizeof reply, "ERR unknown command\n");
            }
            (void)send(c, reply, strlen(reply), 0);
        }
        close(c);
    }
}

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static void timer_fired(CFRunLoopTimerRef timer, void *info) {
    (void)timer;
    int listen_fd = *(int *)info;
    handle_socket_requests(listen_fd);
    if (g_stop) {
        CFRunLoopStop(CFRunLoopGetCurrent());
        return;
    }
    if (g_paused && g_paused_until && time(NULL) >= g_paused_until) {
        g_paused = 0;
        g_paused_until = 0;
        log_line("PAUSE timeout; re-seizing");
    }
    seize_all(); /* Retry devices that have not been seized yet */
    hm_poll_tick();
}

int hm_seize_daemon_main(void) {
    setbuf(stderr, NULL);
    if (geteuid() != 0) {
        log_line("refusing to run: root required (euid=%d)", (int)geteuid());
        return 1;
    }
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGHUP, on_signal);

    int listen_fd = setup_socket();
    if (listen_fd < 0) {
        log_line("cannot create control socket %s", SOCK_PATH);
        return 1;
    }
    log_line("daemon start (uid=%d, socket=%s)", (int)getuid(), SOCK_PATH);
    {
        int pfd = open(PID_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (pfd >= 0) {
            dprintf(pfd, "%d\n", (int)getpid());
            close(pfd);
        }
    }

    g_manager = IOHIDManagerCreate(kCFAllocatorDefault, 0);
    if (!g_manager) {
        log_line("IOHIDManagerCreate failed");
        return 1;
    }
    const void *keys[4] = {
        CFSTR(kIOHIDVendorIDKey), CFSTR(kIOHIDProductIDKey),
        CFSTR(kIOHIDPrimaryUsagePageKey), CFSTR(kIOHIDPrimaryUsageKey),
    };
    const int vals[4] = {0x12D1, 0x10DB, 0x01, 0x06};
    const void *keys2[4] = {
        CFSTR(kIOHIDVendorIDKey), CFSTR(kIOHIDProductIDKey),
        CFSTR(kIOHIDPrimaryUsagePageKey), CFSTR(kIOHIDPrimaryUsageKey),
    };
    const int vals2[4] = {0x12D1, 0x10DD, 0x01, 0x06};
    CFIndex nv = 4;
    CFNumberRef nums[4];
    CFNumberRef nums2[4];
    for (int i = 0; i < 4; i++) {
        nums[i] = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &vals[i]);
        nums2[i] = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &vals2[i]);
    }
    CFDictionaryRef m1 = CFDictionaryCreate(kCFAllocatorDefault, keys, (const void **)nums, nv, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDictionaryRef m2 = CFDictionaryCreate(kCFAllocatorDefault, keys2, (const void **)nums2, nv, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const void *arr[2] = {m1, m2};
    CFArrayRef matching = CFArrayCreate(kCFAllocatorDefault, arr, 2, &kCFTypeArrayCallBacks);
    for (int i = 0; i < 4; i++) { CFRelease(nums[i]); CFRelease(nums2[i]); }
    CFRelease(m1); CFRelease(m2);

    IOHIDManagerSetDeviceMatchingMultiple(g_manager, matching);
    CFRelease(matching);
    IOHIDManagerRegisterDeviceMatchingCallback(g_manager, device_matched_cb, NULL);
    IOHIDManagerRegisterDeviceRemovalCallback(g_manager, device_removed_cb, NULL);
    IOHIDManagerScheduleWithRunLoop(g_manager, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
    IOReturn or = IOHIDManagerOpen(g_manager, 0);
    if (or != kIOReturnSuccess) {
        log_line("IOHIDManagerOpen failed: 0x%08x", (unsigned)or);
    }

    CFRunLoopTimerContext tctx = {0, &listen_fd, NULL, NULL, NULL};
    /* A 0.2 s timer drives both socket handling and the profile-polling state machine. */
    CFRunLoopTimerRef timer = CFRunLoopTimerCreate(kCFAllocatorDefault, CFAbsoluteTimeGetCurrent() + 0.2, 0.2, 0, 0, timer_fired, &tctx);
    CFRunLoopAddTimer(CFRunLoopGetCurrent(), timer, kCFRunLoopDefaultMode);
    CFRunLoopAddTimer(CFRunLoopGetCurrent(), timer, kCFRunLoopCommonModes);

    CFRunLoopRun();

    release_all();
    for (int i = 0; i < MAX_SLOTS; i++) {
        if (g_slots[i].dev) CFRelease(g_slots[i].dev);
        free(g_slots[i].buf);
    }
    if (timer) CFRelease(timer);
    CFRelease(g_manager);
    close(listen_fd);
    unlink(SOCK_PATH);
    unlink(PID_PATH);
    log_line("daemon exit");
    return 0;
}
