#define _DEFAULT_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <linux/limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include <libwebsockets.h>

#include "kvm_protocol.h"

#define KVM_DEFAULT_SERIAL "/dev/ttyS0"
#define KVM_DEFAULT_PORT   8081
#define KVM_DEFAULT_POWER_SHORT_MS 400
#define KVM_DEFAULT_POWER_LONG_MS  5000
#define KVM_TEXT_QUEUE_CAPACITY    2048
#define KVM_TEXT_HALF_INTERVAL_US  15000
#define KVM_MODE_STATUS_PATH       "/tmp/kvm-mode.json"
#define KVM_CASCADE_VIDEO_ENV_PATH "/tmp/kvm-video-cascade.env"

#define CH9329_HEAD0       0x57
#define CH9329_HEAD1       0xAB
#define CH9329_BROADCAST   0xFF
#define CH9329_CMD_KEY     0x02
#define CH9329_CMD_MOUSE_ABS 0x04
#define CH9329_CMD_MOUSE_REL 0x05

enum serial_backend {
    SERIAL_BACKEND_CH9329,
    SERIAL_BACKEND_ESP32,
};

struct daemon_state;

struct client_session {
    struct client_session *next;
    struct daemon_state *state;
    struct lws *wsi;
    int controller;
    int is_hub;
    int close_after_write;
    char peer_ip[64];
    uint64_t last_rx_ms;
    unsigned char tx[LWS_PRE + KVM_PROTO_MAX_FRAME];
    size_t tx_len;
};

struct uart_parser {
    uint8_t frame[KVM_PROTO_MAX_FRAME];
    size_t length;
    size_t expected;
};

struct queued_key {
    uint8_t modifiers;
    uint8_t usage;
};

struct daemon_state {
    int serial_fd;
    int websocket_port;
    int blind_serial;
    enum serial_backend backend;
    struct lws_context *context;
    struct client_session *clients;
    struct client_session *controller;
    struct client_session *hub;
    const char *cascade_secret;
    const char *cascade_allow_ip;
    char hub_url[64];
    char hub_ip[64];
    struct uart_parser parser;
    uint8_t tx_seq;
    uint8_t keyboard_report[8];
    uint16_t mouse_x;
    uint16_t mouse_y;
    uint8_t mouse_buttons;
    uint64_t last_profile_change_ms;
    int power_gpio;
    int power_gpio_fd;
    int power_gpio_exported;
    int power_active_low;
    unsigned int power_short_ms;
    unsigned int power_long_ms;
    uint64_t power_busy_until_ms;
    unsigned int video_idle_seconds;
    volatile sig_atomic_t video_idle_pid;
    struct queued_key text_queue[KVM_TEXT_QUEUE_CAPACITY];
    size_t text_queue_head;
    size_t text_queue_count;
    uint8_t text_current_usage;
    int text_key_down;
    int text_active;
    lws_sorted_usec_list_t text_sul;
    lws_sorted_usec_list_t watchdog_sul;
};

static struct daemon_state *g_state;
static volatile sig_atomic_t g_running = 1;

static void handle_signal(int signal_number)
{
    (void)signal_number;
    g_running = 0;

    /* Newer libwebsockets ignores lws_service()'s timeout and may be asleep
     * in its poll loop. Wake it so procd can stop us without SIGKILL. */
    if (g_state && g_state->context)
        lws_cancel_service(g_state->context);
}

static void handle_sigchld(int signal_number)
{
    int saved_errno = errno;
    pid_t child;

    (void)signal_number;
    while ((child = waitpid(-1, NULL, WNOHANG)) > 0) {
        if (g_state && g_state->video_idle_pid == child)
            g_state->video_idle_pid = 0;
    }
    errno = saved_errno;
}

static int install_signal_handlers(void)
{
    struct sigaction action;
    struct sigaction child_action;

    memset(&action, 0, sizeof(action));
    sigemptyset(&action.sa_mask);
    action.sa_handler = handle_signal;

    if (sigaction(SIGINT, &action, NULL) < 0 ||
        sigaction(SIGTERM, &action, NULL) < 0)
        return -1;

    memset(&child_action, 0, sizeof(child_action));
    sigemptyset(&child_action.sa_mask);
    child_action.sa_handler = handle_sigchld;
    child_action.sa_flags = SA_RESTART | SA_NOCLDSTOP;
    if (sigaction(SIGCHLD, &child_action, NULL) < 0)
        return -1;

    return 0;
}

static int open_serial(const char *path)
{
    struct termios tio;
    int fd;

    fd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) {
        syslog(LOG_ERR, "cannot open serial %s: %s", path, strerror(errno));
        return -1;
    }

    if (tcgetattr(fd, &tio) < 0) {
        syslog(LOG_ERR, "cannot read serial attributes: %s", strerror(errno));
        close(fd);
        return -1;
    }

    cfmakeraw(&tio);
    cfsetispeed(&tio, B115200);
    cfsetospeed(&tio, B115200);
    tio.c_cflag = (tio.c_cflag & ~CSIZE) | CS8;
    tio.c_cflag |= CLOCAL | CREAD;
    tio.c_cflag &= ~(PARENB | CSTOPB | CRTSCTS);
    tio.c_cc[VMIN] = 0;
    tio.c_cc[VTIME] = 0;

    if (tcsetattr(fd, TCSANOW, &tio) < 0) {
        syslog(LOG_ERR, "cannot configure serial %s: %s", path, strerror(errno));
        close(fd);
        return -1;
    }

    tcflush(fd, TCIOFLUSH);
    return fd;
}

static int serial_write_all(int fd, const uint8_t *data, size_t length)
{
    size_t offset = 0;

    while (offset < length) {
        ssize_t written = write(fd, data + offset, length - offset);

        if (written > 0) {
            offset += (size_t)written;
            continue;
        }
        if (written < 0 && errno == EINTR)
            continue;
        if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pfd = { .fd = fd, .events = POLLOUT };
            if (poll(&pfd, 1, 100) > 0)
                continue;
        }
        return -1;
    }

    return 0;
}

static int ch9329_send(uint8_t command, const uint8_t *payload,
                       size_t payload_len)
{
    uint8_t frame[6 + 64];
    uint8_t sum = 0;
    size_t length;

    if (payload_len > 64)
        return -1;

    frame[0] = CH9329_HEAD0;
    frame[1] = CH9329_HEAD1;
    frame[2] = CH9329_BROADCAST;
    frame[3] = command;
    frame[4] = (uint8_t)payload_len;
    if (payload_len)
        memcpy(frame + 5, payload, payload_len);

    length = 5 + payload_len;
    for (size_t i = 0; i < length; i++)
        sum = (uint8_t)(sum + frame[i]);
    frame[length++] = sum;

    return serial_write_all(g_state->serial_fd, frame, length);
}

static int ch9329_send_keyboard(void)
{
    return ch9329_send(CH9329_CMD_KEY, g_state->keyboard_report,
                       sizeof(g_state->keyboard_report));
}

static uint16_t ch9329_absolute(uint16_t coordinate)
{
    if (coordinate > 32767)
        coordinate = 32767;
    return (uint16_t)(((uint32_t)coordinate * 4095U + 16383U) / 32767U);
}

static int ch9329_send_absolute(uint16_t x, uint16_t y, int8_t wheel,
                                uint8_t buttons)
{
    uint8_t report[7];

    x = ch9329_absolute(x);
    y = ch9329_absolute(y);
    report[0] = 0x02;
    report[1] = buttons & 0x07;
    report[2] = (uint8_t)x;
    report[3] = (uint8_t)(x >> 8);
    report[4] = (uint8_t)y;
    report[5] = (uint8_t)(y >> 8);
    report[6] = (uint8_t)wheel;
    return ch9329_send(CH9329_CMD_MOUSE_ABS, report, sizeof(report));
}

static int ch9329_update_key(const uint8_t *payload)
{
    uint8_t action = payload[0];
    uint8_t usage = payload[2];
    size_t empty = 0;

    g_state->keyboard_report[0] = payload[1];
    if (usage) {
        for (size_t i = 2; i < sizeof(g_state->keyboard_report); i++) {
            if (g_state->keyboard_report[i] == usage) {
                if (action == KVM_KEY_RELEASE) {
                    memmove(g_state->keyboard_report + i,
                            g_state->keyboard_report + i + 1,
                            sizeof(g_state->keyboard_report) - i - 1);
                    g_state->keyboard_report[7] = 0;
                }
                return ch9329_send_keyboard();
            }
            if (!g_state->keyboard_report[i] && !empty)
                empty = i;
        }

        if (action == KVM_KEY_PRESS && empty)
            g_state->keyboard_report[empty] = usage;
    }

    return ch9329_send_keyboard();
}

static int clamp_i8(int value)
{
    if (value > 127)
        return 127;
    if (value < -127)
        return -127;
    return value;
}

static int ch9329_send_relative_report(int8_t dx, int8_t dy, int8_t wheel,
                                       uint8_t buttons)
{
    uint8_t report[5] = {
        0x01, buttons & 0x07, (uint8_t)dx, (uint8_t)dy, (uint8_t)wheel,
    };

    return ch9329_send(CH9329_CMD_MOUSE_REL, report, sizeof(report));
}

static int ch9329_send_relative(const uint8_t *payload)
{
    int dx = (int16_t)kvm_proto_le16(payload);
    int dy = (int16_t)kvm_proto_le16(payload + 2);
    int8_t wheel = (int8_t)payload[4];
    uint8_t buttons = payload[5] & 0x07;
    int first = 1;

    do {
        int step_x = clamp_i8(dx);
        int step_y = clamp_i8(dy);

        if (ch9329_send_relative_report((int8_t)step_x, (int8_t)step_y,
                                        first ? wheel : 0, buttons) < 0)
            return -1;
        dx -= step_x;
        dy -= step_y;
        first = 0;
    } while (dx || dy);

    g_state->mouse_buttons = buttons;
    return 0;
}

static int ch9329_handle_command(const uint8_t *frame)
{
    const uint8_t *payload = kvm_proto_payload(frame);

    switch (kvm_proto_type(frame)) {
    case KVM_MSG_KEY:
        return ch9329_update_key(payload);
    case KVM_MSG_MOUSE:
        return ch9329_send_relative(payload);
    case KVM_MSG_MOUSE_ABS:
    {
        uint8_t old_buttons = g_state->mouse_buttons;
        int8_t wheel = (int8_t)payload[4];

        g_state->mouse_x = kvm_proto_le16(payload);
        g_state->mouse_y = kvm_proto_le16(payload + 2);
        g_state->mouse_buttons = payload[5] & 0x07;
        /* Keep the absolute report position-only. Hosts which ignore its
         * button bits commonly ignore its wheel field as well. */
        if (ch9329_send_absolute(g_state->mouse_x, g_state->mouse_y,
                                 0,
                                 g_state->mouse_buttons) < 0)
            return -1;

        /* Some hosts use CH9329 absolute reports for positioning but ignore
         * their button and wheel fields. Send button edges and wheel motion
         * through the conventional relative mouse report. */
        if (old_buttons != g_state->mouse_buttons || wheel)
            return ch9329_send_relative_report(0, 0, wheel,
                                                g_state->mouse_buttons);
        return 0;
    }
    case KVM_MSG_RELEASE_ALL:
        memset(g_state->keyboard_report, 0,
               sizeof(g_state->keyboard_report));
        g_state->mouse_buttons = 0;
        if (ch9329_send_keyboard() < 0)
            return -1;
        if (ch9329_send_absolute(g_state->mouse_x, g_state->mouse_y, 0, 0) < 0)
            return -1;
        return ch9329_send_relative_report(0, 0, 0, 0);
    default:
        return 0;
    }
}

static int device_send_command(const uint8_t *frame, size_t length)
{
    if (g_state->backend == SERIAL_BACKEND_CH9329)
        return ch9329_handle_command(frame);
    return serial_write_all(g_state->serial_fd, frame, length);
}

static uint64_t monotonic_ms(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0)
        return 0;
    return (uint64_t)ts.tv_sec * 1000ULL +
           (uint64_t)ts.tv_nsec / 1000000ULL;
}

static int write_text_file(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    size_t length = strlen(text);
    ssize_t written;

    if (fd < 0)
        return -1;
    do {
        written = write(fd, text, length);
    } while (written < 0 && errno == EINTR);
    close(fd);
    return written == (ssize_t)length ? 0 : -1;
}

static int power_gpio_set(int active)
{
    const char value = active ? '1' : '0';
    ssize_t written;

    if (!g_state || g_state->power_gpio_fd < 0) {
        errno = ENODEV;
        return -1;
    }
    if (lseek(g_state->power_gpio_fd, 0, SEEK_SET) < 0)
        return -1;
    do {
        written = write(g_state->power_gpio_fd, &value, 1);
    } while (written < 0 && errno == EINTR);
    return written == 1 ? 0 : -1;
}

static void close_child_fds_except(int keep_fd)
{
    long maximum = sysconf(_SC_OPEN_MAX);

    if (maximum < 0 || maximum > 4096)
        maximum = 4096;
    for (int fd = 3; fd < maximum; fd++) {
        if (fd != keep_fd)
            close(fd);
    }
}

static int power_gpio_init(void)
{
    char path[PATH_MAX];
    char number[24];
    const char *initial_direction;
    int export_fd;
    ssize_t written;

    if (g_state->power_gpio < 0)
        return 0;

    snprintf(number, sizeof(number), "%d", g_state->power_gpio);
    export_fd = open("/sys/class/gpio/export", O_WRONLY | O_CLOEXEC);
    if (export_fd < 0)
        return -1;
    written = write(export_fd, number, strlen(number));
    if (written == (ssize_t)strlen(number))
        g_state->power_gpio_exported = 1;
    else if (written < 0 && errno != EBUSY) {
        close(export_fd);
        return -1;
    }
    close(export_fd);

    snprintf(path, sizeof(path), "/sys/class/gpio/gpio%d/direction",
             g_state->power_gpio);
    for (int retry = 0; retry < 20 && access(path, F_OK) < 0; retry++)
        usleep(10000);

    snprintf(path, sizeof(path), "/sys/class/gpio/gpio%d/active_low",
             g_state->power_gpio);
    if (write_text_file(path, g_state->power_active_low ? "1" : "0") < 0)
        return -1;

    /* Set the inactive raw level atomically with output direction to avoid a
     * power-button pulse while the daemon starts. */
    initial_direction = g_state->power_active_low ? "high" : "low";
    snprintf(path, sizeof(path), "/sys/class/gpio/gpio%d/direction",
             g_state->power_gpio);
    if (write_text_file(path, initial_direction) < 0)
        return -1;

    snprintf(path, sizeof(path), "/sys/class/gpio/gpio%d/value",
             g_state->power_gpio);
    g_state->power_gpio_fd = open(path, O_WRONLY | O_CLOEXEC);
    if (g_state->power_gpio_fd < 0)
        return -1;
    return power_gpio_set(0);
}

static void power_gpio_close(void)
{
    char number[24];

    if (!g_state)
        return;
    if (g_state->power_gpio_fd >= 0) {
        power_gpio_set(0);
        close(g_state->power_gpio_fd);
        g_state->power_gpio_fd = -1;
    }
    if (g_state->power_gpio_exported) {
        snprintf(number, sizeof(number), "%d", g_state->power_gpio);
        write_text_file("/sys/class/gpio/unexport", number);
        g_state->power_gpio_exported = 0;
    }
}

static int schedule_power_action(uint8_t action)
{
    uint64_t now = monotonic_ms();
    unsigned int duration_ms;
    pid_t child;

    if (g_state->power_gpio_fd < 0)
        return -1;
    if (action == KVM_POWER_SHORT_PRESS)
        duration_ms = g_state->power_short_ms;
    else if (action == KVM_POWER_LONG_PRESS)
        duration_ms = g_state->power_long_ms;
    else
        return -1;
    if (now && g_state->power_busy_until_ms &&
        now < g_state->power_busy_until_ms)
        return -1;

    if (power_gpio_set(1) < 0) {
        syslog(LOG_WARNING, "cannot activate power GPIO %d: %s",
               g_state->power_gpio, strerror(errno));
        return -1;
    }
    child = fork();
    if (child < 0) {
        power_gpio_set(0);
        syslog(LOG_WARNING, "cannot schedule power pulse: %s",
               strerror(errno));
        return -1;
    }
    if (child == 0) {
        close_child_fds_except(g_state->power_gpio_fd);
        usleep(duration_ms * 1000U);
        power_gpio_set(0);
        _exit(0);
    }

    g_state->power_busy_until_ms = now + duration_ms + 250;
    syslog(LOG_NOTICE, "%s power button press on GPIO %d (%u ms)",
           action == KVM_POWER_SHORT_PRESS ? "short" : "long",
           g_state->power_gpio, duration_ms);
    return 0;
}

static void run_video_action(const char *action)
{
    pid_t child = fork();

    if (child < 0) {
        syslog(LOG_WARNING, "cannot run kvm-video %s: %s", action,
               strerror(errno));
        return;
    }
    if (child == 0) {
        close_child_fds_except(-1);
        /* If an idle-stop helper has just reached its deadline, give procd a
         * moment to finish that stop before requesting start. */
        if (!strcmp(action, "start"))
            usleep(200000);
        execl("/etc/init.d/kvm-video", "kvm-video", action, (char *)NULL);
        _exit(127);
    }
}

static void cancel_video_idle_stop(void)
{
    pid_t child = (pid_t)g_state->video_idle_pid;

    g_state->video_idle_pid = 0;
    if (child > 0)
        kill(child, SIGTERM);
}

static void schedule_video_idle_stop(void)
{
    pid_t child;
    struct timespec delay;

    if (!g_state->video_idle_seconds)
        return;
    cancel_video_idle_stop();

    child = fork();
    if (child < 0) {
        syslog(LOG_WARNING, "cannot schedule video idle stop: %s",
               strerror(errno));
        return;
    }
    if (child == 0) {
        signal(SIGINT, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        close_child_fds_except(-1);
        delay.tv_sec = g_state->video_idle_seconds;
        delay.tv_nsec = 0;
        while (nanosleep(&delay, &delay) < 0 && errno == EINTR)
            ;
        execl("/etc/init.d/kvm-video", "kvm-video", "stop",
              (char *)NULL);
        _exit(127);
    }

    g_state->video_idle_pid = child;
    syslog(LOG_INFO, "video will stop after %u idle seconds",
           g_state->video_idle_seconds);
}

static void wake_video(void)
{
    cancel_video_idle_stop();
    run_video_action("start");
}

static void send_release_all(void)
{
    uint8_t frame[KVM_PROTO_MAX_FRAME];
    size_t length;

    length = kvm_proto_build(frame, KVM_MSG_RELEASE_ALL,
                             ++g_state->tx_seq, NULL, 0);
    if (length && device_send_command(frame, length) < 0)
        syslog(LOG_WARNING, "failed to send release-all: %s", strerror(errno));
}

static int send_key_action(uint8_t action, uint8_t modifiers, uint8_t usage)
{
    uint8_t payload[3] = { action, modifiers, usage };
    uint8_t frame[KVM_PROTO_MAX_FRAME];
    size_t length;

    length = kvm_proto_build(frame, KVM_MSG_KEY, ++g_state->tx_seq,
                             payload, sizeof(payload));
    if (!length)
        return -1;
    return device_send_command(frame, length);
}

static void cancel_text_input(int release_keys)
{
    int had_input;

    if (!g_state)
        return;
    had_input = g_state->text_active || g_state->text_key_down ||
                g_state->text_queue_count;
    lws_sul_cancel(&g_state->text_sul);
    g_state->text_queue_head = 0;
    g_state->text_queue_count = 0;
    g_state->text_current_usage = 0;
    g_state->text_key_down = 0;
    g_state->text_active = 0;
    if (release_keys && had_input)
        send_release_all();
}

static void text_input_tick(lws_sorted_usec_list_t *sul)
{
    struct queued_key key;
    size_t index;
    int result;

    (void)sul;
    if (!g_state || !g_state->text_active)
        return;

    if (g_state->text_key_down) {
        result = send_key_action(KVM_KEY_RELEASE, 0,
                                 g_state->text_current_usage);
        g_state->text_key_down = 0;
        g_state->text_current_usage = 0;
    } else if (g_state->text_queue_count) {
        index = g_state->text_queue_head;
        key = g_state->text_queue[index];
        g_state->text_queue_head =
            (index + 1) % KVM_TEXT_QUEUE_CAPACITY;
        g_state->text_queue_count--;
        result = send_key_action(KVM_KEY_PRESS, key.modifiers, key.usage);
        g_state->text_current_usage = key.usage;
        g_state->text_key_down = 1;
    } else {
        g_state->text_active = 0;
        syslog(LOG_INFO, "text input completed");
        return;
    }

    if (result < 0) {
        syslog(LOG_WARNING, "text input serial write failed: %s",
               strerror(errno));
        cancel_text_input(1);
        return;
    }
    lws_sul_schedule(g_state->context, 0, &g_state->text_sul,
                     text_input_tick, KVM_TEXT_HALF_INTERVAL_US);
}

static int queue_text_keys(const uint8_t *payload, size_t payload_len)
{
    size_t key_count = payload_len / 2;
    int was_idle = !g_state->text_active;

    if (!key_count || payload_len % 2 ||
        key_count > KVM_TEXT_QUEUE_CAPACITY - g_state->text_queue_count)
        return -1;

    for (size_t i = 0; i < key_count; i++) {
        uint8_t modifiers = payload[i * 2];
        uint8_t usage = payload[i * 2 + 1];

        if ((modifiers & ~0x0f) || !usage)
            return -1;
    }
    for (size_t i = 0; i < key_count; i++) {
        size_t index = (g_state->text_queue_head +
                        g_state->text_queue_count) % KVM_TEXT_QUEUE_CAPACITY;

        uint8_t modifiers = payload[i * 2];
        uint8_t usage = payload[i * 2 + 1];
        g_state->text_queue[index].modifiers = modifiers;
        g_state->text_queue[index].usage = usage;
        g_state->text_queue_count++;
    }

    if (was_idle) {
        send_release_all();
        g_state->text_active = 1;
        lws_sul_schedule(g_state->context, 0, &g_state->text_sul,
                         text_input_tick, 1);
    }
    return 0;
}

static void normalize_peer_ip(struct lws *wsi, char *out, size_t out_size)
{
    char raw[64];
    const char *src;

    memset(raw, 0, sizeof(raw));
    lws_get_peer_simple(wsi, raw, sizeof(raw));
    src = strncmp(raw, "::ffff:", 7) == 0 ? raw + 7 : raw;
    snprintf(out, out_size, "%s", src);
}

static void json_escape_copy(char *dst, size_t dst_size, const char *src)
{
    size_t j = 0;

    if (!dst_size)
        return;
    for (size_t i = 0; src && src[i] && j + 2 < dst_size; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c < 0x20 || c == 0x7f)
            continue;
        if (c == '"' || c == '\\') {
            if (j + 3 >= dst_size)
                break;
            dst[j++] = '\\';
        }
        dst[j++] = (char)c;
    }
    dst[j] = '\0';
}

static void write_mode_status(const char *mode, const char *hub_url,
                              const char *hub_ip)
{
    char tmp_path[PATH_MAX];
    char safe_url[160];
    char safe_ip[128];
    char content[384];
    int fd;
    size_t len;
    ssize_t written;

    json_escape_copy(safe_url, sizeof(safe_url), hub_url ? hub_url : "");
    json_escape_copy(safe_ip, sizeof(safe_ip), hub_ip ? hub_ip : "");
    snprintf(content, sizeof(content),
             "{\"mode\":\"%s\",\"hub_url\":\"%s\",\"hub_ip\":\"%s\"}\n",
             mode, safe_url, safe_ip);
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", KVM_MODE_STATUS_PATH);

    fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0)
        return;
    len = strlen(content);
    written = write(fd, content, len);
    close(fd);
    if (written == (ssize_t)len)
        rename(tmp_path, KVM_MODE_STATUS_PATH);
    else
        unlink(tmp_path);
}

static int write_cascade_video_env(uint16_t width, uint16_t height, uint8_t fps)
{
    char tmp_path[PATH_MAX];
    char content[128];
    int fd;
    size_t len;
    ssize_t written;

    snprintf(content, sizeof(content),
             "CASCADE_RESOLUTION=%ux%u\nCASCADE_FPS=%u\n",
             (unsigned int)width, (unsigned int)height, (unsigned int)fps);
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", KVM_CASCADE_VIDEO_ENV_PATH);

    fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0)
        return -1;
    len = strlen(content);
    written = write(fd, content, len);
    close(fd);
    if (written != (ssize_t)len) {
        unlink(tmp_path);
        return -1;
    }
    if (rename(tmp_path, KVM_CASCADE_VIDEO_ENV_PATH) < 0) {
        unlink(tmp_path);
        return -1;
    }
    return 0;
}

static void add_client(struct client_session *client)
{
    client->next = g_state->clients;
    g_state->clients = client;
}

static void remove_client(struct client_session *client)
{
    struct client_session **cursor = &g_state->clients;

    while (*cursor) {
        if (*cursor == client) {
            *cursor = client->next;
            break;
        }
        cursor = &(*cursor)->next;
    }

    if (g_state->controller == client)
        g_state->controller = NULL;
    if (g_state->hub == client)
        g_state->hub = NULL;
}

static void queue_to_client(struct client_session *client,
                            const uint8_t *frame, size_t length)
{
    if (length > KVM_PROTO_MAX_FRAME)
        return;

    memcpy(client->tx + LWS_PRE, frame, length);
    client->tx_len = length;
    lws_callback_on_writable(client->wsi);
}

static void queue_ack(struct client_session *client, uint8_t sequence,
                      uint8_t status)
{
    uint8_t payload[2] = { sequence, status };
    uint8_t frame[KVM_PROTO_MAX_FRAME];
    size_t length = kvm_proto_build(frame, KVM_MSG_ACK, ++g_state->tx_seq,
                                    payload, sizeof(payload));

    queue_to_client(client, frame, length);
}

static void queue_mode_locked(struct client_session *client, int close_after)
{
    uint8_t frame[KVM_PROTO_MAX_FRAME];
    size_t url_len = strlen(g_state->hub_url);
    size_t length;

    if (url_len > KVM_PROTO_MAX_PAYLOAD)
        url_len = KVM_PROTO_MAX_PAYLOAD;
    length = kvm_proto_build(frame, KVM_MSG_MODE_LOCKED, ++g_state->tx_seq,
                             (const uint8_t *)g_state->hub_url, url_len);
    if (close_after)
        client->close_after_write = 1;
    queue_to_client(client, frame, length);
}

static void exit_cascade_mode(const char *reason)
{
    int was_cascade = g_state->hub != NULL || g_state->hub_ip[0] != '\0';

    cancel_text_input(0);
    send_release_all();
    g_state->hub = NULL;
    g_state->controller = NULL;
    g_state->hub_url[0] = '\0';
    g_state->hub_ip[0] = '\0';
    unlink(KVM_CASCADE_VIDEO_ENV_PATH);
    cancel_video_idle_stop();
    run_video_action("stop");
    write_mode_status("standalone", "", "");
    if (was_cascade)
        syslog(LOG_NOTICE, "cascade ended (%s); restored standalone mode",
               reason ? reason : "disconnected");
}

static int handle_hub_register(struct client_session *client,
                               const uint8_t *frame)
{
    const uint8_t *payload = kvm_proto_payload(frame);
    uint16_t payload_len = kvm_proto_payload_length(frame);
    uint8_t url_len;
    const uint8_t *secret;
    size_t secret_len;
    struct client_session *cursor;

    if (payload_len < 2)
        return -1;
    url_len = payload[1];
    if (url_len > sizeof(g_state->hub_url) - 1 ||
        (size_t)(2 + url_len) > payload_len)
        return -1;

    if (g_state->cascade_allow_ip && g_state->cascade_allow_ip[0] &&
        strcmp(client->peer_ip, g_state->cascade_allow_ip) != 0) {
        syslog(LOG_WARNING, "rejected cascade hub from unauthorized IP %s",
               client->peer_ip);
        return -1;
    }

    secret = payload + 2 + url_len;
    secret_len = payload_len - (2 + url_len);
    if (g_state->cascade_secret && g_state->cascade_secret[0]) {
        size_t expected = strlen(g_state->cascade_secret);
        if (secret_len != expected ||
            memcmp(secret, g_state->cascade_secret, expected) != 0) {
            syslog(LOG_WARNING, "rejected cascade hub with invalid secret from %s",
                   client->peer_ip);
            return -1;
        }
    }

    cancel_text_input(0);
    send_release_all();
    cancel_video_idle_stop();

    if (g_state->hub && g_state->hub != client) {
        g_state->hub->is_hub = 0;
        g_state->hub->controller = 0;
        g_state->hub->close_after_write = 1;
        lws_callback_on_writable(g_state->hub->wsi);
    }

    memcpy(g_state->hub_url, payload + 2, url_len);
    g_state->hub_url[url_len] = '\0';
    snprintf(g_state->hub_ip, sizeof(g_state->hub_ip), "%s", client->peer_ip);

    client->is_hub = 1;
    client->controller = 1;
    g_state->hub = client;
    g_state->controller = client;

    /* Lock out any existing direct browser sessions immediately. */
    for (cursor = g_state->clients; cursor; cursor = cursor->next) {
        if (cursor == client)
            continue;
        cursor->controller = 0;
        cursor->is_hub = 0;
        queue_mode_locked(cursor, 1);
    }

    /* Stop any standalone video capture; Hub will start high-res capture on demand. */
    unlink(KVM_CASCADE_VIDEO_ENV_PATH);
    run_video_action("stop");
    write_mode_status("cascade", g_state->hub_url, g_state->hub_ip);
    syslog(LOG_NOTICE, "cascade hub registered from %s (url=%s)",
           g_state->hub_ip, g_state->hub_url);
    return 0;
}

static int handle_hub_video(const uint8_t *payload, uint16_t payload_len)
{
    uint8_t action;

    if (payload_len != 6)
        return -1;
    action = payload[0];
    if (action == KVM_HUB_VIDEO_STOP) {
        unlink(KVM_CASCADE_VIDEO_ENV_PATH);
        run_video_action("stop");
        syslog(LOG_INFO, "cascade hub stopped video capture");
        return 0;
    }
    if (action == KVM_HUB_VIDEO_START) {
        uint16_t width = kvm_proto_le16(payload + 1);
        uint16_t height = kvm_proto_le16(payload + 3);
        uint8_t fps = payload[5];

        if (width < 320 || width > 1920 || height < 240 || height > 1080 ||
            fps < 1 || fps > 60)
            return -1;
        if (write_cascade_video_env(width, height, fps) < 0)
            return -1;
        cancel_video_idle_stop();
        run_video_action("restart");
        syslog(LOG_INFO, "cascade hub started video capture (%ux%u@%u)",
               (unsigned int)width, (unsigned int)height, (unsigned int)fps);
        return 0;
    }
    return -1;
}

static int valid_client_command(const uint8_t *frame)
{
    uint8_t type = kvm_proto_type(frame);
    uint16_t payload_len = kvm_proto_payload_length(frame);

    switch (type) {
    case KVM_MSG_KEY:
        return payload_len == 3;
    case KVM_MSG_MOUSE:
        return payload_len == 6;
    case KVM_MSG_MOUSE_ABS:
        return payload_len == 6;
    case KVM_MSG_RELEASE_ALL:
    case KVM_MSG_HELLO:
    case KVM_MSG_PING:
    case KVM_MSG_HUB_UNREGISTER:
        return payload_len == 0;
    case KVM_MSG_VIDEO_PROFILE:
        return payload_len == 1;
    case KVM_MSG_POWER:
        return payload_len == 1 &&
               (kvm_proto_payload(frame)[0] == KVM_POWER_SHORT_PRESS ||
                kvm_proto_payload(frame)[0] == KVM_POWER_LONG_PRESS);
    case KVM_MSG_TEXT_KEYS:
        return payload_len >= 2 && !(payload_len % 2);
    case KVM_MSG_TEXT_CANCEL:
        return payload_len == 0;
    case KVM_MSG_HUB_REGISTER:
        return payload_len >= 2;
    case KVM_MSG_HUB_VIDEO:
        return payload_len == 6;
    default:
        return 0;
    }
}

static void broadcast_uart_frame(const uint8_t *frame, size_t length)
{
    struct client_session *client;

    for (client = g_state->clients; client; client = client->next)
        queue_to_client(client, frame, length);
}

static void parser_reset(struct uart_parser *parser)
{
    parser->length = 0;
    parser->expected = 0;
}

static void parser_feed(struct uart_parser *parser, uint8_t byte)
{
    if (parser->length == 0) {
        if (byte == KVM_PROTO_MAGIC0)
            parser->frame[parser->length++] = byte;
        return;
    }

    if (parser->length == 1 && byte != KVM_PROTO_MAGIC1) {
        parser_reset(parser);
        if (byte == KVM_PROTO_MAGIC0)
            parser->frame[parser->length++] = byte;
        return;
    }

    if (parser->length >= sizeof(parser->frame)) {
        parser_reset(parser);
        return;
    }

    parser->frame[parser->length++] = byte;

    if (parser->length == 7) {
        size_t payload_len = kvm_proto_le16(parser->frame + 5);
        if (payload_len > KVM_PROTO_MAX_PAYLOAD) {
            parser_reset(parser);
            return;
        }
        parser->expected = 9 + payload_len;
    }

    if (parser->expected && parser->length == parser->expected) {
        if (kvm_proto_validate(parser->frame, parser->length))
            broadcast_uart_frame(parser->frame, parser->length);
        parser_reset(parser);
    }
}

static void pump_serial(void)
{
    uint8_t buffer[256];
    ssize_t count;

    do {
        count = read(g_state->serial_fd, buffer, sizeof(buffer));
        if (count > 0) {
            for (ssize_t i = 0; i < count; i++)
                parser_feed(&g_state->parser, buffer[i]);
        }
    } while (count > 0);
}

static void discard_serial_input(void)
{
    uint8_t buffer[256];

    /* Blind mode deliberately does not parse UART data. Drain it anyway so
     * ACKs from older ESP32 firmware and console output cannot fill the tty
     * receive buffer. */
    while (read(g_state->serial_fd, buffer, sizeof(buffer)) > 0)
        ;
}

static void watchdog_controller(void)
{
    struct client_session *client;
    struct client_session *candidate;
    uint64_t now;

    now = monotonic_ms();
    if (!now)
        return;

    if (g_state->hub) {
        client = g_state->hub;
        if (client->last_rx_ms && now - client->last_rx_ms > 5000) {
            struct lws *hub_wsi = client->wsi;

            client->is_hub = 0;
            client->controller = 0;
            client->close_after_write = 1;
            exit_cascade_mode("heartbeat timeout");
            lws_callback_on_writable(hub_wsi);
        }
        return;
    }

    client = g_state->controller;
    if (!client)
        return;

    if (!client->last_rx_ms || now - client->last_rx_ms <= 5000)
        return;

    syslog(LOG_WARNING, "controller heartbeat expired; releasing control");
    cancel_text_input(0);
    send_release_all();
    client->controller = 0;
    g_state->controller = NULL;

    /* A second browser tab may have been connected as view-only. Let it
     * take over after the original tab has gone stale. */
    for (candidate = g_state->clients; candidate; candidate = candidate->next) {
        if (candidate == client || candidate->close_after_write)
            continue;
        candidate->controller = 1;
        candidate->last_rx_ms = now;
        g_state->controller = candidate;
        syslog(LOG_INFO, "transferred control to another client");
        break;
    }
    if (!g_state->controller)
        schedule_video_idle_stop();
}

static void watchdog_tick(lws_sorted_usec_list_t *sul)
{
    (void)sul;
    if (!g_running || !g_state || !g_state->context)
        return;
    watchdog_controller();
    lws_sul_schedule(g_state->context, 0, &g_state->watchdog_sul,
                     watchdog_tick, 1000 * LWS_US_PER_MS);
}

static int schedule_video_profile(uint8_t profile)
{
    uint64_t now = monotonic_ms();
    pid_t child;
    char argument[2];

    if (profile < 1 || profile > 3)
        return -1;
    if (now && g_state->last_profile_change_ms &&
        now - g_state->last_profile_change_ms < 3000)
        return -1;

    child = fork();
    if (child < 0) {
        syslog(LOG_WARNING, "cannot start video profile helper: %s",
               strerror(errno));
        return -1;
    }
    if (child == 0) {
        close_child_fds_except(-1);
        argument[0] = (char)('0' + profile);
        argument[1] = '\0';
        execl("/usr/sbin/kvm-video-profile", "kvm-video-profile",
              argument, (char *)NULL);
        _exit(127);
    }

    g_state->last_profile_change_ms = now;
    syslog(LOG_INFO, "switching to video profile %u", profile);
    return 0;
}

static int callback_kvm(struct lws *wsi, enum lws_callback_reasons reason,
                        void *user, void *in, size_t length)
{
    struct client_session *client = user;

    switch (reason) {
    case LWS_CALLBACK_ESTABLISHED:
        memset(client, 0, sizeof(*client));
        client->state = g_state;
        client->wsi = wsi;
        client->last_rx_ms = monotonic_ms();
        normalize_peer_ip(wsi, client->peer_ip, sizeof(client->peer_ip));
        add_client(client);
        return 0;

    case LWS_CALLBACK_RECEIVE:
    {
        uint8_t command_type;

        if (client->close_after_write || !in || length > KVM_PROTO_MAX_FRAME)
            return 0;
        if (!lws_is_final_fragment(wsi) || lws_remaining_packet_payload(wsi))
            return 0;
        if (!kvm_proto_validate(in, length) || !valid_client_command(in))
            return 0;

        client->last_rx_ms = monotonic_ms();
        command_type = kvm_proto_type(in);

        if (command_type == KVM_MSG_HUB_REGISTER) {
            int result = handle_hub_register(client, in);
            if (result < 0) {
                client->close_after_write = 1;
                queue_ack(client, kvm_proto_seq(in), 1);
            } else {
                queue_ack(client, kvm_proto_seq(in), 0);
            }
            return 0;
        }

        if (command_type == KVM_MSG_HUB_UNREGISTER) {
            if (!client->is_hub) {
                queue_ack(client, kvm_proto_seq(in), 1);
                return 0;
            }
            client->is_hub = 0;
            client->controller = 0;
            exit_cascade_mode("hub unregistered");
            queue_ack(client, kvm_proto_seq(in), 0);
            return 0;
        }

        if (command_type == KVM_MSG_HUB_VIDEO) {
            int result = client->is_hub
                ? handle_hub_video(kvm_proto_payload(in),
                                   kvm_proto_payload_length(in))
                : -1;
            queue_ack(client, kvm_proto_seq(in), result == 0 ? 0 : 1);
            return 0;
        }

        /* When a cascade hub is active, direct browser sessions are locked out. */
        if (g_state->hub && !client->is_hub) {
            queue_mode_locked(client, 1);
            return 0;
        }

        /* In standalone mode, promote the connecting browser to controller
         * on its first valid frame (normally HELLO) and wake video. */
        if (!client->is_hub && !client->controller) {
            if (g_state->controller && g_state->controller != client) {
                syslog(LOG_INFO, "replacing previous controller connection");
                cancel_text_input(0);
                send_release_all();
                g_state->controller->controller = 0;
            }
            client->controller = 1;
            g_state->controller = client;
            wake_video();
        }

        if (!client->controller)
            return 0;

        /* HELLO is only a browser/daemon handshake. Do not put it on the
         * console UART. */
        if (command_type == KVM_MSG_HELLO) {
            queue_ack(client, kvm_proto_seq(in), 0);
            return 0;
        }

        if (command_type == KVM_MSG_VIDEO_PROFILE) {
            int result = client->is_hub ? -1
                : schedule_video_profile(kvm_proto_payload(in)[0]);
            queue_ack(client, kvm_proto_seq(in), result == 0 ? 0 : 1);
            return 0;
        }

        if (command_type == KVM_MSG_POWER) {
            int result = schedule_power_action(kvm_proto_payload(in)[0]);
            queue_ack(client, kvm_proto_seq(in), result == 0 ? 0 : 1);
            return 0;
        }

        if (command_type == KVM_MSG_TEXT_KEYS) {
            int result = queue_text_keys(kvm_proto_payload(in),
                                         kvm_proto_payload_length(in));
            queue_ack(client, kvm_proto_seq(in), result == 0 ? 0 : 1);
            return 0;
        }

        if (command_type == KVM_MSG_TEXT_CANCEL) {
            cancel_text_input(1);
            queue_ack(client, kvm_proto_seq(in), 0);
            return 0;
        }

        if (command_type == KVM_MSG_KEY ||
            command_type == KVM_MSG_RELEASE_ALL)
            cancel_text_input(command_type == KVM_MSG_KEY);

        /* ESP32 needs a heartbeat for its HID release watchdog. CH9329 has
         * no equivalent watchdog, so resend keyboard state once per second;
         * this repairs a report that may have been corrupted by ttyS0
         * console output interleaving with the daemon's serial write. */
        if (command_type == KVM_MSG_PING) {
            int result;

            if (g_state->backend == SERIAL_BACKEND_CH9329)
                result = g_state->text_active ? 0 : ch9329_send_keyboard();
            else
                result = serial_write_all(g_state->serial_fd, in, length);
            if (result == 0 &&
                g_state->backend == SERIAL_BACKEND_CH9329)
                result = ch9329_send_relative_report(
                    0, 0, 0, g_state->mouse_buttons);
            if (result < 0) {
                syslog(LOG_WARNING, "serial heartbeat failed: %s",
                       strerror(errno));
                queue_ack(client, kvm_proto_seq(in), 1);
            } else {
                queue_ack(client, kvm_proto_seq(in), 0);
            }
            return 0;
        }

        if (device_send_command(in, length) < 0) {
            syslog(LOG_WARNING, "serial write failed: %s", strerror(errno));
            queue_ack(client, kvm_proto_seq(in), 1);
        }
        return 0;
    }

    case LWS_CALLBACK_SERVER_WRITEABLE:
        if (client->tx_len) {
            int written = lws_write(wsi, client->tx + LWS_PRE,
                                    client->tx_len, LWS_WRITE_BINARY);
            if (written < 0 || (size_t)written != client->tx_len)
                return -1;
            client->tx_len = 0;
        }
        if (client->close_after_write)
            return -1;
        return 0;

    case LWS_CALLBACK_CLOSED:
        if (client == g_state->hub) {
            client->is_hub = 0;
            client->controller = 0;
            remove_client(client);
            exit_cascade_mode("hub connection closed");
            return 0;
        }
        if (client->controller) {
            cancel_text_input(0);
            send_release_all();
        }
        remove_client(client);
        if (!g_state->hub && !g_state->controller)
            schedule_video_idle_stop();
        return 0;

    default:
        return 0;
    }
}

static struct lws_protocols protocols[] = {
    {
        .name = "kvm-v1",
        .callback = callback_kvm,
        .per_session_data_size = sizeof(struct client_session),
        .rx_buffer_size = KVM_PROTO_MAX_FRAME,
    },
    {
        .name = NULL,
        .callback = NULL,
        .per_session_data_size = 0,
        .rx_buffer_size = 0,
        .id = 0,
        .user = NULL,
        .tx_packet_size = 0,
    },
};

static void print_usage(const char *program)
{
    fprintf(stderr,
            "Usage: %s [-d serial] [-p websocket-port] "
            "[-e ch9329|esp32] [-b] [-g gpio] [-a 0|1] "
            "[-s short-ms] [-l long-ms] [-i video-idle-seconds] "
            "[-k cascade-secret] [-H cascade-allow-ip]\n",
            program);
}

int main(int argc, char **argv)
{
    struct daemon_state state;
    struct lws_context_creation_info info;
    const char *serial_path = KVM_DEFAULT_SERIAL;
    int option;

    memset(&state, 0, sizeof(state));
    state.websocket_port = KVM_DEFAULT_PORT;
    state.backend = SERIAL_BACKEND_CH9329;
    state.power_gpio = -1;
    state.power_gpio_fd = -1;
    state.power_short_ms = KVM_DEFAULT_POWER_SHORT_MS;
    state.power_long_ms = KVM_DEFAULT_POWER_LONG_MS;

    while ((option = getopt(argc, argv, "d:p:e:bg:a:s:l:i:k:H:h")) != -1) {
        switch (option) {
        case 'd':
            serial_path = optarg;
            break;
        case 'p':
            state.websocket_port = atoi(optarg);
            break;
        case 'e':
            if (!strcmp(optarg, "ch9329"))
                state.backend = SERIAL_BACKEND_CH9329;
            else if (!strcmp(optarg, "esp32"))
                state.backend = SERIAL_BACKEND_ESP32;
            else {
                fprintf(stderr, "invalid serial backend: %s\n", optarg);
                return 2;
            }
            break;
        case 'b':
            state.blind_serial = 1;
            break;
        case 'g':
            state.power_gpio = atoi(optarg);
            break;
        case 'a':
            state.power_active_low = atoi(optarg) ? 1 : 0;
            break;
        case 's':
            state.power_short_ms = (unsigned int)atoi(optarg);
            break;
        case 'l':
            state.power_long_ms = (unsigned int)atoi(optarg);
            break;
        case 'i':
            state.video_idle_seconds = (unsigned int)atoi(optarg);
            break;
        case 'k':
            state.cascade_secret = optarg;
            break;
        case 'H':
            state.cascade_allow_ip = optarg;
            break;
        case 'h':
        default:
            print_usage(argv[0]);
            return option == 'h' ? 0 : 2;
        }
    }

    if (state.websocket_port < 1 || state.websocket_port > 65535) {
        fprintf(stderr, "invalid websocket port\n");
        return 2;
    }
    if (state.power_gpio < -1 || state.power_short_ms < 100 ||
        state.power_short_ms > 2000 || state.power_long_ms < 2000 ||
        state.power_long_ms > 10000) {
        fprintf(stderr, "invalid power GPIO configuration\n");
        return 2;
    }
    if (state.video_idle_seconds &&
        (state.video_idle_seconds < 30 || state.video_idle_seconds > 86400)) {
        fprintf(stderr, "video idle timeout must be 30..86400 seconds\n");
        return 2;
    }

    openlog("kvm-daemon", LOG_PID, LOG_DAEMON);
    if (install_signal_handlers() < 0) {
        syslog(LOG_ERR, "cannot install signal handlers: %s", strerror(errno));
        closelog();
        return 1;
    }

    state.serial_fd = open_serial(serial_path);
    if (state.serial_fd < 0)
        return 1;

    g_state = &state;
    if (power_gpio_init() < 0) {
        syslog(LOG_ERR, "cannot initialize power GPIO %d: %s",
               state.power_gpio, strerror(errno));
        power_gpio_close();
        close(state.serial_fd);
        return 1;
    }
    memset(&info, 0, sizeof(info));
    info.port = state.websocket_port;
    info.protocols = protocols;
    info.options = LWS_SERVER_OPTION_DISABLE_IPV6;

    state.context = lws_create_context(&info);
    if (!state.context) {
        syslog(LOG_ERR, "cannot create websocket context");
        power_gpio_close();
        close(state.serial_fd);
        return 1;
    }

    lws_set_log_level(LLL_ERR | LLL_WARN, NULL);
    syslog(LOG_INFO,
           "started on %s and websocket port %d "
           "(backend=%s, blind=%d, power_gpio=%d, video_idle=%u)",
           serial_path, state.websocket_port,
           state.backend == SERIAL_BACKEND_CH9329 ? "ch9329" : "esp32",
           state.blind_serial, state.power_gpio, state.video_idle_seconds);

    unlink(KVM_CASCADE_VIDEO_ENV_PATH);
    write_mode_status("standalone", "", "");
    schedule_video_idle_stop();
    lws_sul_schedule(state.context, 0, &state.watchdog_sul,
                     watchdog_tick, 1000 * LWS_US_PER_MS);

    while (g_running) {
        if (lws_service(state.context, 0) < 0) {
            syslog(LOG_WARNING, "websocket service loop failed");
            break;
        }
        if (state.blind_serial)
            discard_serial_input();
        else
            pump_serial();
        watchdog_controller();
    }

    lws_sul_cancel(&state.watchdog_sul);

    if (state.hub)
        exit_cascade_mode("daemon shutting down");
    else if (state.controller) {
        cancel_text_input(0);
        send_release_all();
        /* At 115200 baud this is enough time for the short release frame to
         * leave the UART, while avoiding an unbounded tcdrain() on a console
         * UART with a missing peer. */
        usleep(20000);
    }
    unlink(KVM_CASCADE_VIDEO_ENV_PATH);
    write_mode_status("standalone", "", "");

    lws_sul_cancel(&state.text_sul);
    lws_context_destroy(state.context);
    cancel_video_idle_stop();
    power_gpio_close();
    close(state.serial_fd);
    closelog();
    return 0;
}
