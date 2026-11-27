#define _DEFAULT_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#include <libwebsockets.h>

#include "kvm_protocol.h"
#include "transcoder.h"

#define HUB_DEFAULT_PORT         8081
#define HUB_DEFAULT_EDGE_PORT    8081
#define HUB_DEFAULT_STREAM_PORT  8080
#define HUB_DEFAULT_AUDIO_PORT   8082
#define HUB_DEFAULT_VAAPI_DEV    "/dev/dri/renderD128"
#define HUB_DEFAULT_IDLE_SEC     30
#define HUB_STATUS_PATH          "/tmp/kvm-hub-status.json"

#define EDGE_TX_QUEUE_CAP        128
#define VIDEO_RING_SIZE          32
#define AUDIO_RING_SIZE          32
#define AUDIO_PACKET_MAX         8204
#define VIDEO_WIRE_HDR           5

struct video_preset {
    uint8_t id;
    uint16_t width;
    uint16_t height;
    uint8_t fps;
    int qp;
    const char *label;
};

static const struct video_preset k_presets[] = {
    { 1, 1280,  720, 30, 28, "720p30" },
    { 2, 1920, 1080, 20, 26, "1080p20" },
    { 3, 1920, 1080, 30, 22, "1080p30" },
    { 4, 1280,  720, 60, 26, "720p60" },
    { 5, 1920, 1080, 60, 24, "1080p60" },
};

struct queued_frame {
    uint8_t data[KVM_PROTO_MAX_FRAME];
    size_t len;
};

struct video_slot {
    uint64_t seq;
    uint32_t gen;
    uint8_t type;
    uint8_t *data;
    size_t len;
};

struct audio_slot {
    uint64_t seq;
    size_t len;
    uint8_t data[AUDIO_PACKET_MAX];
};

struct hub_state;

struct ctrl_client {
    struct ctrl_client *next;
    struct lws *wsi;
    int controller;
    uint64_t last_rx_ms;
    struct queued_frame tx[16];
    size_t tx_head;
    size_t tx_count;
    unsigned char write_buf[LWS_PRE + KVM_PROTO_MAX_FRAME];
};

struct video_client {
    struct lws *wsi;
    uint64_t next_seq;
    uint32_t sent_init_gen;
    int need_keyframe;
    unsigned char *write_buf;
    size_t write_cap;
};

struct audio_client {
    struct lws *wsi;
    uint64_t next_seq;
    unsigned char write_buf[LWS_PRE + AUDIO_PACKET_MAX];
};

struct hub_state {
    int listen_port;
    char edge_host[128];
    int edge_port;
    int edge_stream_port;
    int edge_audio_port;
    char hub_url[64];
    char secret[48];
    char vaapi_device[128];
    unsigned int idle_timeout_sec;
    uint8_t active_profile;

    struct lws_context *context;
    struct kvm_transcoder *transcoder;
    lws_sorted_usec_list_t housekeep_sul;

    /* Edge control WS client */
    struct lws *edge_wsi;
    int edge_connecting;
    int edge_connected;
    int edge_registered;
    uint8_t edge_reg_seq;
    uint64_t edge_last_rx_ms;
    uint64_t edge_last_ping_ms;
    uint64_t edge_next_connect_ms;
    uint8_t tx_seq;
    struct queued_frame edge_tx[EDGE_TX_QUEUE_CAP];
    size_t edge_tx_head;
    size_t edge_tx_count;
    unsigned char edge_write_buf[LWS_PRE + KVM_PROTO_MAX_FRAME];

    /* Pending ACKs from edge that belong to browser (power/text paste) */
    uint8_t browser_ack_seqs[16];
    size_t browser_ack_count;

    /* Downstream control clients */
    struct ctrl_client *ctrl_clients;
    struct ctrl_client *controller;
    unsigned int ctrl_count;

    /* Downstream video clients & ring */
    unsigned int video_count;
    pthread_mutex_t video_lock;
    uint8_t *video_init_data;
    size_t video_init_len;
    uint32_t video_init_gen;
    uint64_t video_latest_seq;
    struct video_slot video_ring[VIDEO_RING_SIZE];
    int edge_video_started;
    uint64_t edge_video_stop_at_ms;
    uint64_t last_profile_change_ms;

    /* Audio proxy */
    unsigned int audio_count;
    struct lws *edge_audio_wsi;
    int edge_audio_connecting;
    uint64_t edge_audio_next_connect_ms;
    pthread_mutex_t audio_lock;
    uint64_t audio_latest_seq;
    struct audio_slot audio_ring[AUDIO_RING_SIZE];
};

static struct hub_state *g_hub;
static volatile sig_atomic_t g_running = 1;

static int cb_ctrl_server(struct lws *wsi, enum lws_callback_reasons reason,
                          void *user, void *in, size_t len);
static int cb_video_server(struct lws *wsi, enum lws_callback_reasons reason,
                           void *user, void *in, size_t len);
static int cb_audio_server(struct lws *wsi, enum lws_callback_reasons reason,
                           void *user, void *in, size_t len);
static int cb_edge_control(struct lws *wsi, enum lws_callback_reasons reason,
                           void *user, void *in, size_t len);
static int cb_edge_audio(struct lws *wsi, enum lws_callback_reasons reason,
                         void *user, void *in, size_t len);

enum {
    PROTO_CTRL_SERVER = 0,
    PROTO_VIDEO_SERVER = 1,
    PROTO_AUDIO_SERVER = 2,
    PROTO_EDGE_CONTROL = 3,
    PROTO_EDGE_AUDIO = 4,
};

static struct lws_protocols protocols[] = {
    {
        .name = "kvm-v1",
        .callback = cb_ctrl_server,
        .per_session_data_size = sizeof(struct ctrl_client),
        .rx_buffer_size = KVM_PROTO_MAX_FRAME,
    },
    {
        .name = "kvm-video-v1",
        .callback = cb_video_server,
        .per_session_data_size = sizeof(struct video_client),
        .rx_buffer_size = 64,
    },
    {
        .name = "kvm-audio-v1",
        .callback = cb_audio_server,
        .per_session_data_size = sizeof(struct audio_client),
        .rx_buffer_size = 64,
    },
    {
        .name = "edge-control",
        .callback = cb_edge_control,
        .per_session_data_size = 0,
        .rx_buffer_size = KVM_PROTO_MAX_FRAME,
    },
    {
        .name = "edge-audio",
        .callback = cb_edge_audio,
        .per_session_data_size = 0,
        .rx_buffer_size = AUDIO_PACKET_MAX,
    },
    { .name = NULL }
};

static void handle_signal(int sig)
{
    (void)sig;
    g_running = 0;
    if (g_hub && g_hub->context)
        lws_cancel_service(g_hub->context);
}

static uint64_t monotonic_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0)
        return 0;
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static void put_le32(uint8_t *out, uint32_t v)
{
    out[0] = (uint8_t)(v & 0xff);
    out[1] = (uint8_t)((v >> 8) & 0xff);
    out[2] = (uint8_t)((v >> 16) & 0xff);
    out[3] = (uint8_t)((v >> 24) & 0xff);
}

static const struct video_preset *get_preset(uint8_t id)
{
    for (size_t i = 0; i < sizeof(k_presets) / sizeof(k_presets[0]); i++) {
        if (k_presets[i].id == id)
            return &k_presets[i];
    }
    return &k_presets[1]; /* default 1080p20 */
}

static void write_hub_status(void)
{
    char tmp_path[PATH_MAX];
    char buf[512];
    const struct video_preset *p = get_preset(g_hub->active_profile);
    int fd;
    size_t len;
    ssize_t written;

    snprintf(buf, sizeof(buf),
             "{\"edge_host\":\"%s\",\"edge_connected\":%s,"
             "\"edge_registered\":%s,\"transcoding\":%s,"
             "\"profile\":%u,\"preset\":\"%s\","
             "\"clients\":%u,\"viewers\":%u}\n",
             g_hub->edge_host,
             g_hub->edge_connected ? "true" : "false",
             g_hub->edge_registered ? "true" : "false",
             kvm_transcoder_is_running(g_hub->transcoder) ? "true" : "false",
             (unsigned int)p->id, p->label,
             g_hub->ctrl_count, g_hub->video_count);
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", HUB_STATUS_PATH);

    fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0)
        return;
    len = strlen(buf);
    written = write(fd, buf, len);
    close(fd);
    if (written == (ssize_t)len)
        rename(tmp_path, HUB_STATUS_PATH);
    else
        unlink(tmp_path);
}

static void queue_ctrl_frame(struct ctrl_client *c, const uint8_t *frame, size_t len)
{
    size_t slot;

    if (!c || len > KVM_PROTO_MAX_FRAME)
        return;
    if (c->tx_count >= 16) {
        c->tx_head = (c->tx_head + 1) % 16;
        c->tx_count--;
    }
    slot = (c->tx_head + c->tx_count) % 16;
    memcpy(c->tx[slot].data, frame, len);
    c->tx[slot].len = len;
    c->tx_count++;
    lws_callback_on_writable(c->wsi);
}

static void queue_ctrl_ack(struct ctrl_client *c, uint8_t seq, uint8_t status)
{
    uint8_t payload[2] = { seq, status };
    uint8_t frame[KVM_PROTO_MAX_FRAME];
    size_t len = kvm_proto_build(frame, KVM_MSG_ACK, ++g_hub->tx_seq,
                                 payload, sizeof(payload));
    queue_ctrl_frame(c, frame, len);
}

static void queue_edge_raw(const uint8_t *frame, size_t len)
{
    size_t slot;

    if (!g_hub->edge_wsi || !g_hub->edge_connected || len > KVM_PROTO_MAX_FRAME)
        return;
    if (g_hub->edge_tx_count >= EDGE_TX_QUEUE_CAP) {
        g_hub->edge_tx_head = (g_hub->edge_tx_head + 1) % EDGE_TX_QUEUE_CAP;
        g_hub->edge_tx_count--;
    }
    slot = (g_hub->edge_tx_head + g_hub->edge_tx_count) % EDGE_TX_QUEUE_CAP;
    memcpy(g_hub->edge_tx[slot].data, frame, len);
    g_hub->edge_tx[slot].len = len;
    g_hub->edge_tx_count++;
    lws_callback_on_writable(g_hub->edge_wsi);
}

static uint8_t queue_edge_msg(uint8_t type, const uint8_t *payload, size_t plen)
{
    uint8_t frame[KVM_PROTO_MAX_FRAME];
    uint8_t seq = ++g_hub->tx_seq;
    size_t len = kvm_proto_build(frame, type, seq, payload, plen);
    if (len)
        queue_edge_raw(frame, len);
    return seq;
}

static void remember_browser_ack(uint8_t seq)
{
    if (g_hub->browser_ack_count < 16)
        g_hub->browser_ack_seqs[g_hub->browser_ack_count++] = seq;
}

static int consume_browser_ack(uint8_t seq)
{
    for (size_t i = 0; i < g_hub->browser_ack_count; i++) {
        if (g_hub->browser_ack_seqs[i] == seq) {
            memmove(g_hub->browser_ack_seqs + i,
                    g_hub->browser_ack_seqs + i + 1,
                    g_hub->browser_ack_count - i - 1);
            g_hub->browser_ack_count--;
            return 1;
        }
    }
    return 0;
}

static void send_edge_register(void)
{
    uint8_t payload[KVM_PROTO_MAX_PAYLOAD];
    size_t url_len = strlen(g_hub->hub_url);
    size_t secret_len = strlen(g_hub->secret);

    if (url_len > 48)
        url_len = 48;
    if (2 + url_len + secret_len > KVM_PROTO_MAX_PAYLOAD)
        secret_len = KVM_PROTO_MAX_PAYLOAD - 2 - url_len;

    payload[0] = 0;
    payload[1] = (uint8_t)url_len;
    if (url_len)
        memcpy(payload + 2, g_hub->hub_url, url_len);
    if (secret_len)
        memcpy(payload + 2 + url_len, g_hub->secret, secret_len);

    g_hub->edge_reg_seq = queue_edge_msg(KVM_MSG_HUB_REGISTER,
                                         payload, 2 + url_len + secret_len);
}

static void send_edge_video_start(const struct video_preset *p)
{
    uint8_t payload[6];

    if (!g_hub->edge_registered)
        return;
    payload[0] = KVM_HUB_VIDEO_START;
    kvm_proto_put_le16(payload + 1, p->width);
    kvm_proto_put_le16(payload + 3, p->height);
    payload[5] = p->fps;
    queue_edge_msg(KVM_MSG_HUB_VIDEO, payload, sizeof(payload));
    g_hub->edge_video_started = 1;
}

static void send_edge_video_stop(void)
{
    uint8_t payload[6] = { KVM_HUB_VIDEO_STOP, 0, 0, 0, 0, 0 };

    if (!g_hub->edge_registered || !g_hub->edge_video_started)
        return;
    queue_edge_msg(KVM_MSG_HUB_VIDEO, payload, sizeof(payload));
    g_hub->edge_video_started = 0;
}

static void start_local_transcoder(const struct video_preset *p)
{
    struct kvm_transcoder_config cfg;
    char url[256];

    snprintf(url, sizeof(url), "http://%s:%d/stream",
             g_hub->edge_host, g_hub->edge_stream_port);
    cfg.input_url = url;
    cfg.vaapi_device = g_hub->vaapi_device;
    cfg.target_fps = p->fps;
    cfg.qp = p->qp;

    kvm_transcoder_start(g_hub->transcoder, &cfg);
    write_hub_status();
}

static void ensure_video_active(int force_restart)
{
    const struct video_preset *p = get_preset(g_hub->active_profile);

    g_hub->edge_video_stop_at_ms = 0;
    if (force_restart || !g_hub->edge_video_started)
        send_edge_video_start(p);
    if (force_restart || !kvm_transcoder_is_running(g_hub->transcoder))
        start_local_transcoder(p);
}

static void maybe_idle_video(void)
{
    if (g_hub->ctrl_count > 0 || g_hub->video_count > 0)
        return;

    kvm_transcoder_stop(g_hub->transcoder);
    if (g_hub->edge_video_started) {
        if (g_hub->idle_timeout_sec == 0)
            send_edge_video_stop();
        else
            g_hub->edge_video_stop_at_ms =
                monotonic_ms() + (uint64_t)g_hub->idle_timeout_sec * 1000ULL;
    }
    write_hub_status();
}

static void on_video_chunk(uint8_t chunk_type, uint32_t generation,
                           const uint8_t *data, size_t len, void *userdata)
{
    struct hub_state *hub = userdata;
    uint8_t *copy;

    (void)hub;
    if (!data || !len)
        return;

    copy = malloc(len);
    if (!copy)
        return;
    memcpy(copy, data, len);

    pthread_mutex_lock(&g_hub->video_lock);
    if (chunk_type == KVM_VIDEO_CHUNK_INIT) {
        free(g_hub->video_init_data);
        g_hub->video_init_data = copy;
        g_hub->video_init_len = len;
        g_hub->video_init_gen = generation;
    } else {
        struct video_slot *slot;
        g_hub->video_latest_seq++;
        slot = &g_hub->video_ring[g_hub->video_latest_seq % VIDEO_RING_SIZE];
        free(slot->data);
        slot->seq = g_hub->video_latest_seq;
        slot->gen = generation;
        slot->type = chunk_type;
        slot->data = copy;
        slot->len = len;
    }
    pthread_mutex_unlock(&g_hub->video_lock);

    if (g_hub->context)
        lws_cancel_service(g_hub->context);
}

static void connect_edge_control(void)
{
    struct lws_client_connect_info ccinfo;

    if (g_hub->edge_wsi || g_hub->edge_connecting)
        return;

    memset(&ccinfo, 0, sizeof(ccinfo));
    ccinfo.context = g_hub->context;
    ccinfo.address = g_hub->edge_host;
    ccinfo.port = g_hub->edge_port;
    ccinfo.path = "/";
    ccinfo.host = g_hub->edge_host;
    ccinfo.origin = g_hub->edge_host;
    ccinfo.protocol = "kvm-v1";
    ccinfo.local_protocol_name = "edge-control";

    g_hub->edge_connecting = 1;
    g_hub->edge_wsi = lws_client_connect_via_info(&ccinfo);
    if (!g_hub->edge_wsi) {
        g_hub->edge_connecting = 0;
        g_hub->edge_next_connect_ms = monotonic_ms() + 2000;
    }
}

static void connect_edge_audio(void)
{
    struct lws_client_connect_info ccinfo;

    if (g_hub->audio_count == 0 || g_hub->edge_audio_wsi ||
        g_hub->edge_audio_connecting)
        return;

    memset(&ccinfo, 0, sizeof(ccinfo));
    ccinfo.context = g_hub->context;
    ccinfo.address = g_hub->edge_host;
    ccinfo.port = g_hub->edge_audio_port;
    ccinfo.path = "/";
    ccinfo.host = g_hub->edge_host;
    ccinfo.origin = g_hub->edge_host;
    ccinfo.protocol = "kvm-audio-v1";
    ccinfo.local_protocol_name = "edge-audio";

    g_hub->edge_audio_connecting = 1;
    g_hub->edge_audio_wsi = lws_client_connect_via_info(&ccinfo);
    if (!g_hub->edge_audio_wsi) {
        g_hub->edge_audio_connecting = 0;
        g_hub->edge_audio_next_connect_ms = monotonic_ms() + 1500;
    }
}

static int valid_browser_command(const uint8_t *frame)
{
    uint8_t type = kvm_proto_type(frame);
    uint16_t plen = kvm_proto_payload_length(frame);

    switch (type) {
    case KVM_MSG_KEY:
        return plen == 3;
    case KVM_MSG_MOUSE:
    case KVM_MSG_MOUSE_ABS:
        return plen == 6;
    case KVM_MSG_RELEASE_ALL:
    case KVM_MSG_HELLO:
    case KVM_MSG_PING:
    case KVM_MSG_TEXT_CANCEL:
        return plen == 0;
    case KVM_MSG_VIDEO_PROFILE:
        return plen == 1 && kvm_proto_payload(frame)[0] >= 1 &&
               kvm_proto_payload(frame)[0] <= 5;
    case KVM_MSG_POWER:
        return plen == 1 &&
               (kvm_proto_payload(frame)[0] == KVM_POWER_SHORT_PRESS ||
                kvm_proto_payload(frame)[0] == KVM_POWER_LONG_PRESS);
    case KVM_MSG_TEXT_KEYS:
        return plen >= 2 && !(plen % 2);
    default:
        return 0;
    }
}

static int cb_ctrl_server(struct lws *wsi, enum lws_callback_reasons reason,
                          void *user, void *in, size_t len)
{
    struct ctrl_client *c = user;

    switch (reason) {
    case LWS_CALLBACK_ESTABLISHED:
        memset(c, 0, sizeof(*c));
        c->wsi = wsi;
        c->last_rx_ms = monotonic_ms();
        if (g_hub->controller && g_hub->controller != c) {
            g_hub->controller->controller = 0;
            if (g_hub->edge_registered)
                queue_edge_msg(KVM_MSG_RELEASE_ALL, NULL, 0);
        }
        c->controller = 1;
        c->next = g_hub->ctrl_clients;
        g_hub->ctrl_clients = c;
        g_hub->controller = c;
        g_hub->ctrl_count++;
        ensure_video_active(0);
        write_hub_status();
        return 0;

    case LWS_CALLBACK_RECEIVE: {
        uint8_t type;
        uint8_t seq;

        if (!c->controller || !in || len > KVM_PROTO_MAX_FRAME)
            return 0;
        if (!lws_is_final_fragment(wsi) || lws_remaining_packet_payload(wsi))
            return 0;
        if (!kvm_proto_validate(in, len) || !valid_browser_command(in))
            return 0;

        c->last_rx_ms = monotonic_ms();
        type = kvm_proto_type(in);
        seq = kvm_proto_seq(in);

        if (type == KVM_MSG_HELLO || type == KVM_MSG_PING) {
            queue_ctrl_ack(c, seq, g_hub->edge_registered ? 0 : 1);
            return 0;
        }

        if (type == KVM_MSG_VIDEO_PROFILE) {
            uint64_t now = monotonic_ms();
            uint8_t profile = kvm_proto_payload(in)[0];

            if (g_hub->last_profile_change_ms &&
                now - g_hub->last_profile_change_ms < 2000) {
                queue_ctrl_ack(c, seq, 1);
                return 0;
            }
            g_hub->last_profile_change_ms = now;
            g_hub->active_profile = profile;
            ensure_video_active(1);
            queue_ctrl_ack(c, seq, 0);
            syslog(LOG_INFO, "switched cascade video profile to %u (%s)",
                   profile, get_preset(profile)->label);
            return 0;
        }

        if (!g_hub->edge_registered) {
            if (type == KVM_MSG_POWER || type == KVM_MSG_TEXT_KEYS ||
                type == KVM_MSG_TEXT_CANCEL)
                queue_ctrl_ack(c, seq, 1);
            return 0;
        }

        if (type == KVM_MSG_POWER || type == KVM_MSG_TEXT_KEYS ||
            type == KVM_MSG_TEXT_CANCEL)
            remember_browser_ack(seq);

        queue_edge_raw(in, len);
        return 0;
    }

    case LWS_CALLBACK_SERVER_WRITEABLE:
        if (c->tx_count > 0) {
            struct queued_frame *f = &c->tx[c->tx_head];
            int written;

            memcpy(c->write_buf + LWS_PRE, f->data, f->len);
            written = lws_write(wsi, c->write_buf + LWS_PRE, f->len,
                                LWS_WRITE_BINARY);
            if (written < 0 || (size_t)written != f->len)
                return -1;
            c->tx_head = (c->tx_head + 1) % 16;
            c->tx_count--;
            if (c->tx_count > 0)
                lws_callback_on_writable(wsi);
        }
        return 0;

    case LWS_CALLBACK_CLOSED: {
        struct ctrl_client **cursor = &g_hub->ctrl_clients;
        while (*cursor) {
            if (*cursor == c) {
                *cursor = c->next;
                break;
            }
            cursor = &(*cursor)->next;
        }
        if (g_hub->ctrl_count > 0)
            g_hub->ctrl_count--;
        if (g_hub->controller == c) {
            g_hub->controller = g_hub->ctrl_clients;
            if (g_hub->controller) {
                g_hub->controller->controller = 1;
                g_hub->controller->last_rx_ms = monotonic_ms();
            } else if (g_hub->edge_registered) {
                queue_edge_msg(KVM_MSG_RELEASE_ALL, NULL, 0);
            }
        }
        maybe_idle_video();
        write_hub_status();
        return 0;
    }

    default:
        return 0;
    }
}

static int ensure_video_buf(struct video_client *vc, size_t payload_len)
{
    size_t needed = LWS_PRE + VIDEO_WIRE_HDR + payload_len;
    unsigned char *grown;

    if (needed <= vc->write_cap)
        return 0;
    grown = realloc(vc->write_buf, needed + 4096);
    if (!grown)
        return -1;
    vc->write_buf = grown;
    vc->write_cap = needed + 4096;
    return 0;
}

static int cb_video_server(struct lws *wsi, enum lws_callback_reasons reason,
                           void *user, void *in, size_t len)
{
    struct video_client *vc = user;

    (void)in;
    (void)len;

    switch (reason) {
    case LWS_CALLBACK_ESTABLISHED:
        memset(vc, 0, sizeof(*vc));
        vc->wsi = wsi;
        vc->need_keyframe = 1;
        pthread_mutex_lock(&g_hub->video_lock);
        vc->next_seq = g_hub->video_latest_seq + 1;
        pthread_mutex_unlock(&g_hub->video_lock);
        g_hub->video_count++;
        ensure_video_active(0);
        kvm_transcoder_request_keyframe(g_hub->transcoder);
        lws_callback_on_writable(wsi);
        write_hub_status();
        return 0;

    case LWS_CALLBACK_SERVER_WRITEABLE: {
        uint8_t chunk_type = 0;
        uint32_t chunk_gen = 0;
        size_t payload_len = 0;
        int more = 0;

        pthread_mutex_lock(&g_hub->video_lock);
        if (g_hub->video_init_data && g_hub->video_init_len > 0 &&
            vc->sent_init_gen != g_hub->video_init_gen) {
            if (ensure_video_buf(vc, g_hub->video_init_len) == 0) {
                chunk_type = KVM_VIDEO_CHUNK_INIT;
                chunk_gen = g_hub->video_init_gen;
                payload_len = g_hub->video_init_len;
                memcpy(vc->write_buf + LWS_PRE + VIDEO_WIRE_HDR,
                       g_hub->video_init_data, payload_len);
                vc->sent_init_gen = g_hub->video_init_gen;
                vc->need_keyframe = 1;
                vc->next_seq = g_hub->video_latest_seq + 1;
                kvm_transcoder_request_keyframe(g_hub->transcoder);
            }
        } else if (g_hub->video_init_gen != 0 &&
                   vc->next_seq <= g_hub->video_latest_seq) {
            uint64_t oldest = g_hub->video_latest_seq >= VIDEO_RING_SIZE
                            ? g_hub->video_latest_seq - VIDEO_RING_SIZE + 1 : 1;
            if (vc->next_seq < oldest ||
                g_hub->video_latest_seq - vc->next_seq > 12) {
                vc->next_seq = g_hub->video_latest_seq;
                vc->need_keyframe = 1;
                kvm_transcoder_request_keyframe(g_hub->transcoder);
            }
            while (vc->next_seq <= g_hub->video_latest_seq) {
                struct video_slot *slot =
                    &g_hub->video_ring[vc->next_seq % VIDEO_RING_SIZE];
                vc->next_seq++;
                if (slot->seq != vc->next_seq - 1 || !slot->data ||
                    slot->gen != vc->sent_init_gen)
                    continue;
                if (vc->need_keyframe) {
                    if (slot->type != KVM_VIDEO_CHUNK_KEY)
                        continue;
                    vc->need_keyframe = 0;
                }
                if (ensure_video_buf(vc, slot->len) == 0) {
                    chunk_type = slot->type;
                    chunk_gen = slot->gen;
                    payload_len = slot->len;
                    memcpy(vc->write_buf + LWS_PRE + VIDEO_WIRE_HDR,
                           slot->data, payload_len);
                }
                break;
            }
            more = vc->next_seq <= g_hub->video_latest_seq;
        }
        pthread_mutex_unlock(&g_hub->video_lock);

        if (chunk_type && payload_len > 0) {
            int written;
            size_t total = VIDEO_WIRE_HDR + payload_len;

            vc->write_buf[LWS_PRE] = chunk_type;
            put_le32(vc->write_buf + LWS_PRE + 1, chunk_gen);
            written = lws_write(wsi, vc->write_buf + LWS_PRE, total,
                                LWS_WRITE_BINARY);
            if (written < 0 || (size_t)written != total)
                return -1;
            if (more)
                lws_callback_on_writable(wsi);
        }
        return 0;
    }

    case LWS_CALLBACK_EVENT_WAIT_CANCELLED:
        lws_callback_on_writable_all_protocol(g_hub->context,
                                              &protocols[PROTO_VIDEO_SERVER]);
        return 0;

    case LWS_CALLBACK_CLOSED:
        free(vc->write_buf);
        vc->write_buf = NULL;
        if (g_hub->video_count > 0)
            g_hub->video_count--;
        maybe_idle_video();
        write_hub_status();
        return 0;

    default:
        return 0;
    }
}

static int cb_audio_server(struct lws *wsi, enum lws_callback_reasons reason,
                           void *user, void *in, size_t len)
{
    struct audio_client *ac = user;

    (void)in;
    (void)len;

    switch (reason) {
    case LWS_CALLBACK_ESTABLISHED:
        memset(ac, 0, sizeof(*ac));
        ac->wsi = wsi;
        pthread_mutex_lock(&g_hub->audio_lock);
        ac->next_seq = g_hub->audio_latest_seq + 1;
        pthread_mutex_unlock(&g_hub->audio_lock);
        g_hub->audio_count++;
        connect_edge_audio();
        return 0;

    case LWS_CALLBACK_SERVER_WRITEABLE: {
        size_t pkt_len = 0;
        int more = 0;

        pthread_mutex_lock(&g_hub->audio_lock);
        uint64_t oldest = g_hub->audio_latest_seq >= AUDIO_RING_SIZE
                        ? g_hub->audio_latest_seq - AUDIO_RING_SIZE + 1 : 1;
        if (ac->next_seq < oldest)
            ac->next_seq = oldest;
        if (ac->next_seq <= g_hub->audio_latest_seq) {
            struct audio_slot *s =
                &g_hub->audio_ring[ac->next_seq % AUDIO_RING_SIZE];
            if (s->seq == ac->next_seq) {
                pkt_len = s->len;
                memcpy(ac->write_buf + LWS_PRE, s->data, pkt_len);
                ac->next_seq++;
            }
        }
        more = ac->next_seq <= g_hub->audio_latest_seq;
        pthread_mutex_unlock(&g_hub->audio_lock);

        if (pkt_len) {
            int written = lws_write(wsi, ac->write_buf + LWS_PRE, pkt_len,
                                    LWS_WRITE_BINARY);
            if (written < 0 || (size_t)written != pkt_len)
                return -1;
            if (more)
                lws_callback_on_writable(wsi);
        }
        return 0;
    }

    case LWS_CALLBACK_CLOSED:
        if (g_hub->audio_count > 0)
            g_hub->audio_count--;
        if (g_hub->audio_count == 0 && g_hub->edge_audio_wsi)
            lws_set_timeout(g_hub->edge_audio_wsi,
                            PENDING_TIMEOUT_CLOSE_SEND, LWS_TO_KILL_ASYNC);
        return 0;

    default:
        return 0;
    }
}

static int cb_edge_control(struct lws *wsi, enum lws_callback_reasons reason,
                           void *user, void *in, size_t len)
{
    (void)user;

    switch (reason) {
    case LWS_CALLBACK_CLIENT_ESTABLISHED:
        g_hub->edge_connecting = 0;
        g_hub->edge_connected = 1;
        g_hub->edge_registered = 0;
        g_hub->edge_last_rx_ms = monotonic_ms();
        g_hub->edge_last_ping_ms = g_hub->edge_last_rx_ms;
        g_hub->edge_tx_head = 0;
        g_hub->edge_tx_count = 0;
        g_hub->browser_ack_count = 0;
        send_edge_register();
        syslog(LOG_INFO, "connected to edge %s:%d; registering cascade hub",
               g_hub->edge_host, g_hub->edge_port);
        write_hub_status();
        return 0;

    case LWS_CALLBACK_CLIENT_RECEIVE:
        if (!in || len > KVM_PROTO_MAX_FRAME || !kvm_proto_validate(in, len))
            return 0;
        g_hub->edge_last_rx_ms = monotonic_ms();
        if (kvm_proto_type(in) == KVM_MSG_ACK &&
            kvm_proto_payload_length(in) == 2) {
            const uint8_t *pl = kvm_proto_payload(in);
            uint8_t ack_seq = pl[0];
            uint8_t status = pl[1];

            if (!g_hub->edge_registered && ack_seq == g_hub->edge_reg_seq) {
                if (status == 0) {
                    g_hub->edge_registered = 1;
                    syslog(LOG_NOTICE, "cascade takeover active on edge %s",
                           g_hub->edge_host);
                    if (g_hub->ctrl_count > 0 || g_hub->video_count > 0)
                        ensure_video_active(1);
                    write_hub_status();
                } else {
                    syslog(LOG_ERR, "edge %s rejected hub registration (status=%u)",
                           g_hub->edge_host, status);
                    return -1;
                }
                return 0;
            }
            if (consume_browser_ack(ack_seq) && g_hub->controller)
                queue_ctrl_frame(g_hub->controller, in, len);
        }
        return 0;

    case LWS_CALLBACK_CLIENT_WRITEABLE:
        if (g_hub->edge_tx_count > 0) {
            struct queued_frame *f = &g_hub->edge_tx[g_hub->edge_tx_head];
            int written;

            memcpy(g_hub->edge_write_buf + LWS_PRE, f->data, f->len);
            written = lws_write(wsi, g_hub->edge_write_buf + LWS_PRE, f->len,
                                LWS_WRITE_BINARY);
            if (written < 0 || (size_t)written != f->len)
                return -1;
            g_hub->edge_tx_head = (g_hub->edge_tx_head + 1) % EDGE_TX_QUEUE_CAP;
            g_hub->edge_tx_count--;
            if (g_hub->edge_tx_count > 0)
                lws_callback_on_writable(wsi);
        }
        return 0;

    case LWS_CALLBACK_CLIENT_CONNECTION_ERROR:
    case LWS_CALLBACK_CLIENT_CLOSED:
        if (g_hub->edge_wsi == wsi) {
            g_hub->edge_wsi = NULL;
            g_hub->edge_connecting = 0;
            g_hub->edge_connected = 0;
            g_hub->edge_registered = 0;
            g_hub->edge_video_started = 0;
            g_hub->edge_next_connect_ms = monotonic_ms() + 2000;
            syslog(LOG_WARNING, "edge %s:%d disconnected; will retry",
                   g_hub->edge_host, g_hub->edge_port);
            write_hub_status();
        }
        return 0;

    default:
        return 0;
    }
}

static int cb_edge_audio(struct lws *wsi, enum lws_callback_reasons reason,
                         void *user, void *in, size_t len)
{
    (void)user;

    switch (reason) {
    case LWS_CALLBACK_CLIENT_ESTABLISHED:
        g_hub->edge_audio_connecting = 0;
        syslog(LOG_INFO, "connected to edge audio %s:%d",
               g_hub->edge_host, g_hub->edge_audio_port);
        return 0;

    case LWS_CALLBACK_CLIENT_RECEIVE:
        if (g_hub->audio_count == 0)
            return -1;
        if (in && len > 0 && len <= AUDIO_PACKET_MAX) {
            struct audio_slot *slot;
            pthread_mutex_lock(&g_hub->audio_lock);
            g_hub->audio_latest_seq++;
            slot = &g_hub->audio_ring[g_hub->audio_latest_seq % AUDIO_RING_SIZE];
            slot->seq = g_hub->audio_latest_seq;
            slot->len = len;
            memcpy(slot->data, in, len);
            pthread_mutex_unlock(&g_hub->audio_lock);
            lws_callback_on_writable_all_protocol(g_hub->context,
                                                  &protocols[PROTO_AUDIO_SERVER]);
        }
        return 0;

    case LWS_CALLBACK_CLIENT_CONNECTION_ERROR:
    case LWS_CALLBACK_CLIENT_CLOSED:
        if (g_hub->edge_audio_wsi == wsi) {
            g_hub->edge_audio_wsi = NULL;
            g_hub->edge_audio_connecting = 0;
            if (g_hub->audio_count > 0)
                g_hub->edge_audio_next_connect_ms = monotonic_ms() + 1500;
        }
        return 0;

    default:
        return 0;
    }
}

static void housekeep(void)
{
    uint64_t now = monotonic_ms();

    if (!now)
        return;

    if (!g_hub->edge_wsi && !g_hub->edge_connecting &&
        now >= g_hub->edge_next_connect_ms) {
        connect_edge_control();
    } else if (g_hub->edge_connected && g_hub->edge_wsi) {
        if (now - g_hub->edge_last_rx_ms > 5000) {
            syslog(LOG_WARNING, "edge %s heartbeat timed out; reconnecting",
                   g_hub->edge_host);
            lws_set_timeout(g_hub->edge_wsi,
                            PENDING_TIMEOUT_CLOSE_SEND, LWS_TO_KILL_ASYNC);
        } else if (now - g_hub->edge_last_ping_ms >= 1000) {
            g_hub->edge_last_ping_ms = now;
            queue_edge_msg(KVM_MSG_PING, NULL, 0);
        }
    }

    if (g_hub->edge_video_stop_at_ms && now >= g_hub->edge_video_stop_at_ms) {
        g_hub->edge_video_stop_at_ms = 0;
        if (g_hub->ctrl_count == 0 && g_hub->video_count == 0) {
            send_edge_video_stop();
            write_hub_status();
        }
    }

    if (g_hub->audio_count > 0 && !g_hub->edge_audio_wsi &&
        !g_hub->edge_audio_connecting &&
        now >= g_hub->edge_audio_next_connect_ms) {
        connect_edge_audio();
    }

    /* Release control if browser controller goes stale */
    if (g_hub->controller &&
        now - g_hub->controller->last_rx_ms > 5000) {
        syslog(LOG_WARNING, "browser controller heartbeat expired");
        g_hub->controller->controller = 0;
        g_hub->controller = NULL;
        if (g_hub->edge_registered)
            queue_edge_msg(KVM_MSG_RELEASE_ALL, NULL, 0);
    }
}

static void housekeep_tick(lws_sorted_usec_list_t *sul)
{
    (void)sul;
    if (!g_running || !g_hub || !g_hub->context)
        return;
    housekeep();
    lws_sul_schedule(g_hub->context, 0, &g_hub->housekeep_sul,
                     housekeep_tick, 250 * LWS_US_PER_MS);
}

static void print_usage(const char *prog)
{
    fprintf(stderr,
            "Usage: %s -e edge-host [-p listen-port] [-c edge-ctrl-port] "
            "[-m edge-stream-port] [-a edge-audio-port] [-u hub-url] "
            "[-k secret] [-v vaapi-dev] [-P profile(1..5)] [-i idle-sec]\n",
            prog);
}

int main(int argc, char **argv)
{
    struct hub_state hub;
    struct lws_context_creation_info info;
    struct sigaction sa;
    int opt;

    memset(&hub, 0, sizeof(hub));
    hub.listen_port = HUB_DEFAULT_PORT;
    hub.edge_port = HUB_DEFAULT_EDGE_PORT;
    hub.edge_stream_port = HUB_DEFAULT_STREAM_PORT;
    hub.edge_audio_port = HUB_DEFAULT_AUDIO_PORT;
    hub.idle_timeout_sec = HUB_DEFAULT_IDLE_SEC;
    hub.active_profile = 2; /* 1080p20 */
    snprintf(hub.edge_host, sizeof(hub.edge_host), "192.168.5.130");
    snprintf(hub.hub_url, sizeof(hub.hub_url), "http://192.168.5.1/kvm/");
    snprintf(hub.vaapi_device, sizeof(hub.vaapi_device), "%s",
             HUB_DEFAULT_VAAPI_DEV);

    while ((opt = getopt(argc, argv, "e:p:c:m:a:u:k:v:P:i:h")) != -1) {
        switch (opt) {
        case 'e': snprintf(hub.edge_host, sizeof(hub.edge_host), "%s", optarg); break;
        case 'p': hub.listen_port = atoi(optarg); break;
        case 'c': hub.edge_port = atoi(optarg); break;
        case 'm': hub.edge_stream_port = atoi(optarg); break;
        case 'a': hub.edge_audio_port = atoi(optarg); break;
        case 'u': snprintf(hub.hub_url, sizeof(hub.hub_url), "%s", optarg); break;
        case 'k': snprintf(hub.secret, sizeof(hub.secret), "%s", optarg); break;
        case 'v': snprintf(hub.vaapi_device, sizeof(hub.vaapi_device), "%s", optarg); break;
        case 'P': hub.active_profile = (uint8_t)atoi(optarg); break;
        case 'i': hub.idle_timeout_sec = (unsigned int)atoi(optarg); break;
        case 'h':
        default:
            print_usage(argv[0]);
            return opt == 'h' ? 0 : 2;
        }
    }

    if (hub.active_profile < 1 || hub.active_profile > 5)
        hub.active_profile = 2;

    openlog("kvm-hub", LOG_PID, LOG_DAEMON);
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    pthread_mutex_init(&hub.video_lock, NULL);
    pthread_mutex_init(&hub.audio_lock, NULL);
    g_hub = &hub;

    hub.transcoder = kvm_transcoder_create(on_video_chunk, &hub);
    if (!hub.transcoder) {
        syslog(LOG_ERR, "cannot create VAAPI transcoder");
        return 1;
    }

    memset(&info, 0, sizeof(info));
    info.port = hub.listen_port;
    info.protocols = protocols;
    info.options = LWS_SERVER_OPTION_DISABLE_IPV6;

    lws_set_log_level(LLL_ERR | LLL_WARN, NULL);
    hub.context = lws_create_context(&info);
    if (!hub.context) {
        syslog(LOG_ERR, "cannot create websocket context on port %d",
               hub.listen_port);
        kvm_transcoder_destroy(hub.transcoder);
        return 1;
    }

    syslog(LOG_INFO, "kvm-hub listening on :%d -> edge %s (ctrl:%d stream:%d audio:%d)",
           hub.listen_port, hub.edge_host, hub.edge_port,
           hub.edge_stream_port, hub.edge_audio_port);
    write_hub_status();
    connect_edge_control();
    lws_sul_schedule(hub.context, 0, &hub.housekeep_sul,
                     housekeep_tick, 250 * LWS_US_PER_MS);

    while (g_running) {
        if (lws_service(hub.context, 0) < 0)
            break;
    }

    lws_sul_cancel(&hub.housekeep_sul);
    kvm_transcoder_stop(hub.transcoder);
    if (hub.edge_registered && hub.edge_wsi) {
        queue_edge_msg(KVM_MSG_RELEASE_ALL, NULL, 0);
        queue_edge_msg(KVM_MSG_HUB_UNREGISTER, NULL, 0);
        for (int i = 0; i < 10 && hub.edge_tx_count > 0; i++) {
            lws_service(hub.context, 0);
            usleep(10000);
        }
    }

    lws_context_destroy(hub.context);
    kvm_transcoder_destroy(hub.transcoder);

    free(hub.video_init_data);
    for (int i = 0; i < VIDEO_RING_SIZE; i++)
        free(hub.video_ring[i].data);
    pthread_mutex_destroy(&hub.video_lock);
    pthread_mutex_destroy(&hub.audio_lock);
    unlink(HUB_STATUS_PATH);
    closelog();
    return 0;
}
