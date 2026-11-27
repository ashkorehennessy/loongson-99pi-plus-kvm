#define _DEFAULT_SOURCE

#include <errno.h>
#include <getopt.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>

#include <alsa/asoundlib.h>
#include <libwebsockets.h>

#define AUDIO_DEFAULT_DEVICE   "hw:CARD=U0x345f0x2109,DEV=0"
#define AUDIO_DEFAULT_PORT     8082
#define AUDIO_DEFAULT_RATE     48000
#define AUDIO_HEADER_SIZE      12
#define AUDIO_PAYLOAD_MAX      8192
#define AUDIO_PACKET_MAX       (AUDIO_HEADER_SIZE + AUDIO_PAYLOAD_MAX)
#define AUDIO_RING_SIZE        32
#define KVM_MODE_STATUS_PATH   "/tmp/kvm-mode.json"

struct audio_packet {
    uint64_t sequence;
    size_t length;
    unsigned char data[AUDIO_PACKET_MAX];
};

struct audio_state {
    const char *device;
    int port;
    unsigned int requested_rate;
    unsigned int output_channels;
    unsigned int clients;
    uint64_t latest_sequence;
    struct audio_packet ring[AUDIO_RING_SIZE];
    pthread_mutex_t lock;
    pthread_cond_t clients_changed;
    pthread_t capture_thread;
    struct lws_context *context;
};

struct client_session {
    uint64_t next_sequence;
    unsigned char tx[LWS_PRE + AUDIO_PACKET_MAX];
};

static struct audio_state *g_state;
static volatile sig_atomic_t g_running = 1;

static int callback_audio(struct lws *wsi, enum lws_callback_reasons reason,
                          void *user, void *in, size_t length);

static struct lws_protocols protocols[] = {
    {
        .name = "kvm-audio-v1",
        .callback = callback_audio,
        .per_session_data_size = sizeof(struct client_session),
        .rx_buffer_size = 64,
    },
    { .name = NULL }
};

static void handle_signal(int signal_number)
{
    (void)signal_number;
    g_running = 0;
    if (g_state && g_state->context)
        lws_cancel_service(g_state->context);
}

static int install_signal_handlers(void)
{
    struct sigaction action;

    memset(&action, 0, sizeof(action));
    sigemptyset(&action.sa_mask);
    action.sa_handler = handle_signal;
    return sigaction(SIGINT, &action, NULL) < 0 ||
           sigaction(SIGTERM, &action, NULL) < 0 ? -1 : 0;
}

static void put_le32(unsigned char *out, uint32_t value)
{
    out[0] = value & 0xff;
    out[1] = (value >> 8) & 0xff;
    out[2] = (value >> 16) & 0xff;
    out[3] = (value >> 24) & 0xff;
}

static int open_pcm(struct audio_state *state, snd_pcm_t **pcm,
                    unsigned int *actual_rate,
                    unsigned int *actual_channels)
{
    snd_pcm_hw_params_t *params;
    unsigned int channels = 2;
    unsigned int rate = state->requested_rate;
    int direction = 0;
    int error;

    error = snd_pcm_open(pcm, state->device, SND_PCM_STREAM_CAPTURE, 0);
    if (error < 0) {
        syslog(LOG_WARNING, "cannot open ALSA capture %s: %s",
               state->device, snd_strerror(error));
        return -1;
    }

    snd_pcm_hw_params_alloca(&params);
    error = snd_pcm_hw_params_any(*pcm, params);
    if (error >= 0)
        error = snd_pcm_hw_params_set_access(
            *pcm, params, SND_PCM_ACCESS_RW_INTERLEAVED);
    if (error >= 0)
        error = snd_pcm_hw_params_set_format(
            *pcm, params, SND_PCM_FORMAT_S16_LE);
    if (error >= 0)
        error = snd_pcm_hw_params_set_channels_near(*pcm, params, &channels);
    if (error >= 0)
        error = snd_pcm_hw_params_set_rate_near(
            *pcm, params, &rate, &direction);
    if (error >= 0)
        error = snd_pcm_hw_params(*pcm, params);
    if (error < 0 || channels < 1 || channels > 2 || rate < 8000) {
        syslog(LOG_WARNING, "cannot configure ALSA capture %s: %s",
               state->device,
               error < 0 ? snd_strerror(error) : "unsupported parameters");
        snd_pcm_close(*pcm);
        *pcm = NULL;
        return -1;
    }
    if ((error = snd_pcm_prepare(*pcm)) < 0) {
        syslog(LOG_WARNING, "cannot prepare ALSA capture %s: %s",
               state->device, snd_strerror(error));
        snd_pcm_close(*pcm);
        *pcm = NULL;
        return -1;
    }

    *actual_rate = rate;
    *actual_channels = channels;
    return 0;
}

static size_t make_packet(unsigned char *out, const int16_t *input,
                          size_t input_bytes, unsigned int rate,
                          unsigned int input_channels,
                          unsigned int output_channels)
{
    size_t frames = input_bytes / (sizeof(int16_t) * input_channels);
    size_t payload_bytes;
    size_t i;

    if (output_channels == 1 && input_channels == 2) {
        int16_t *mono = (int16_t *)(out + AUDIO_HEADER_SIZE);
        for (i = 0; i < frames; i++) {
            int32_t left = input[i * 2];
            int32_t right = input[i * 2 + 1];
            mono[i] = (int16_t)((left + right) / 2);
        }
        payload_bytes = frames * sizeof(int16_t);
    } else {
        output_channels = input_channels;
        payload_bytes = frames * input_channels * sizeof(int16_t);
        memcpy(out + AUDIO_HEADER_SIZE, input, payload_bytes);
    }

    memcpy(out, "KVA1", 4);
    put_le32(out + 4, rate);
    out[8] = (unsigned char)output_channels;
    out[9] = 16;
    out[10] = 0;
    out[11] = 0;
    return AUDIO_HEADER_SIZE + payload_bytes;
}

static int have_clients(struct audio_state *state)
{
    int result;

    pthread_mutex_lock(&state->lock);
    result = state->clients > 0;
    pthread_mutex_unlock(&state->lock);
    return result;
}

static void publish_packet(struct audio_state *state,
                           const int16_t *input, size_t input_bytes,
                           unsigned int rate, unsigned int input_channels)
{
    struct audio_packet *packet;

    pthread_mutex_lock(&state->lock);
    state->latest_sequence++;
    packet = &state->ring[state->latest_sequence % AUDIO_RING_SIZE];
    packet->sequence = state->latest_sequence;
    packet->length = make_packet(packet->data, input, input_bytes, rate,
                                 input_channels, state->output_channels);
    pthread_mutex_unlock(&state->lock);
    lws_cancel_service(state->context);
}

static void *capture_audio(void *argument)
{
    struct audio_state *state = argument;
    int16_t input[AUDIO_PAYLOAD_MAX / sizeof(int16_t)];

    while (g_running) {
        unsigned int rate;
        unsigned int channels;
        snd_pcm_t *pcm = NULL;

        pthread_mutex_lock(&state->lock);
        while (g_running && state->clients == 0)
            pthread_cond_wait(&state->clients_changed, &state->lock);
        pthread_mutex_unlock(&state->lock);
        if (!g_running)
            break;

        if (open_pcm(state, &pcm, &rate, &channels) < 0) {
            usleep(1000000);
            continue;
        }

        syslog(LOG_INFO, "capturing %u Hz, %u-channel PCM from %s",
               rate, channels, state->device);
        while (g_running && have_clients(state)) {
            snd_pcm_sframes_t frames;
            size_t capacity = sizeof(input) /
                              (sizeof(int16_t) * channels);

            frames = snd_pcm_readi(pcm, input, capacity);
            if (frames > 0) {
                publish_packet(state, input,
                               (size_t)frames * channels * sizeof(int16_t),
                               rate, channels);
            } else if (frames < 0) {
                int recovered = snd_pcm_recover(pcm, (int)frames, 1);
                if (recovered < 0) {
                    syslog(LOG_WARNING, "ALSA capture failed: %s",
                           snd_strerror(recovered));
                    break;
                }
            }
        }
        snd_pcm_drop(pcm);
        snd_pcm_close(pcm);
        syslog(LOG_INFO, "audio capture idle");
    }
    return NULL;
}

static int audio_client_allowed(struct lws *wsi)
{
    FILE *fp = fopen(KVM_MODE_STATUS_PATH, "r");
    char buf[384];
    size_t n;
    char *ip_key;
    char *start;
    char *end;
    char raw[64];
    const char *peer;

    if (!fp)
        return 1;
    n = fread(buf, 1, sizeof(buf) - 1, fp);
    fclose(fp);
    buf[n] = '\0';

    if (!strstr(buf, "\"mode\":\"cascade\""))
        return 1;

    ip_key = strstr(buf, "\"hub_ip\":\"");
    if (!ip_key)
        return 0;
    start = ip_key + 10;
    end = strchr(start, '"');
    if (!end || end == start)
        return 0;

    memset(raw, 0, sizeof(raw));
    lws_get_peer_simple(wsi, raw, sizeof(raw));
    peer = strncmp(raw, "::ffff:", 7) == 0 ? raw + 7 : raw;
    return strlen(peer) == (size_t)(end - start) &&
           memcmp(peer, start, (size_t)(end - start)) == 0;
}

static int callback_audio(struct lws *wsi, enum lws_callback_reasons reason,
                          void *user, void *in, size_t length)
{
    struct client_session *client = user;
    struct audio_state *state = g_state;

    (void)in;
    (void)length;

    switch (reason) {
    case LWS_CALLBACK_ESTABLISHED:
        if (!audio_client_allowed(wsi)) {
            syslog(LOG_INFO, "rejected direct audio listener while cascade hub is active");
            return -1;
        }
        pthread_mutex_lock(&state->lock);
        client->next_sequence = state->latest_sequence + 1;
        state->clients++;
        pthread_cond_signal(&state->clients_changed);
        pthread_mutex_unlock(&state->lock);
        syslog(LOG_INFO, "audio listener connected (%u total)", state->clients);
        return 0;

    case LWS_CALLBACK_SERVER_WRITEABLE: {
        struct audio_packet *packet;
        uint64_t oldest;
        size_t packet_length = 0;

        pthread_mutex_lock(&state->lock);
        oldest = state->latest_sequence >= AUDIO_RING_SIZE
               ? state->latest_sequence - AUDIO_RING_SIZE + 1 : 1;
        if (client->next_sequence < oldest)
            client->next_sequence = oldest;
        if (client->next_sequence <= state->latest_sequence) {
            packet = &state->ring[client->next_sequence % AUDIO_RING_SIZE];
            if (packet->sequence == client->next_sequence) {
                packet_length = packet->length;
                memcpy(client->tx + LWS_PRE, packet->data, packet_length);
                client->next_sequence++;
            }
        }
        pthread_mutex_unlock(&state->lock);

        if (packet_length) {
            int written = lws_write(wsi, client->tx + LWS_PRE,
                                    packet_length, LWS_WRITE_BINARY);
            if (written < 0 || (size_t)written != packet_length)
                return -1;
            pthread_mutex_lock(&state->lock);
            if (client->next_sequence <= state->latest_sequence)
                lws_callback_on_writable(wsi);
            pthread_mutex_unlock(&state->lock);
        }
        return 0;
    }

    case LWS_CALLBACK_EVENT_WAIT_CANCELLED:
        lws_callback_on_writable_all_protocol(state->context, &protocols[0]);
        return 0;

    case LWS_CALLBACK_CLOSED:
        pthread_mutex_lock(&state->lock);
        if (state->clients)
            state->clients--;
        pthread_cond_signal(&state->clients_changed);
        pthread_mutex_unlock(&state->lock);
        syslog(LOG_INFO, "audio listener disconnected (%u total)",
               state->clients);
        return 0;

    default:
        return 0;
    }
}

static void print_usage(const char *program)
{
    fprintf(stderr,
            "Usage: %s [-d ALSA-device] [-p port] [-r rate] [-c 1|2]\n",
            program);
}

int main(int argc, char **argv)
{
    struct audio_state state;
    struct lws_context_creation_info info;
    int option;
    int thread_started = 0;

    memset(&state, 0, sizeof(state));
    state.device = AUDIO_DEFAULT_DEVICE;
    state.port = AUDIO_DEFAULT_PORT;
    state.requested_rate = AUDIO_DEFAULT_RATE;
    state.output_channels = 1;

    while ((option = getopt(argc, argv, "d:p:r:c:h")) != -1) {
        switch (option) {
        case 'd': state.device = optarg; break;
        case 'p': state.port = atoi(optarg); break;
        case 'r': state.requested_rate = (unsigned int)atoi(optarg); break;
        case 'c': state.output_channels = (unsigned int)atoi(optarg); break;
        case 'h':
        default:
            print_usage(argv[0]);
            return option == 'h' ? 0 : 2;
        }
    }
    if (state.port < 1 || state.port > 65535 ||
        state.requested_rate < 8000 || state.requested_rate > 192000 ||
        (state.output_channels != 1 && state.output_channels != 2)) {
        print_usage(argv[0]);
        return 2;
    }

    openlog("kvm-audio", LOG_PID, LOG_DAEMON);
    if (install_signal_handlers() < 0) {
        syslog(LOG_ERR, "cannot install signal handlers: %s", strerror(errno));
        return 1;
    }
    pthread_mutex_init(&state.lock, NULL);
    pthread_cond_init(&state.clients_changed, NULL);
    g_state = &state;

    memset(&info, 0, sizeof(info));
    info.port = state.port;
    info.protocols = protocols;
    info.options = LWS_SERVER_OPTION_DISABLE_IPV6;
    lws_set_log_level(LLL_ERR | LLL_WARN, NULL);
    state.context = lws_create_context(&info);
    if (!state.context) {
        syslog(LOG_ERR, "cannot create audio websocket context");
        goto cleanup;
    }
    if (pthread_create(&state.capture_thread, NULL, capture_audio, &state)) {
        syslog(LOG_ERR, "cannot create audio capture thread");
        goto cleanup;
    }
    thread_started = 1;
    syslog(LOG_INFO, "listening on websocket port %d; capture is idle",
           state.port);

    while (g_running && lws_service(state.context, 0) >= 0)
        ;

cleanup:
    g_running = 0;
    pthread_mutex_lock(&state.lock);
    pthread_cond_broadcast(&state.clients_changed);
    pthread_mutex_unlock(&state.lock);
    if (thread_started)
        pthread_join(state.capture_thread, NULL);
    if (state.context)
        lws_context_destroy(state.context);
    pthread_cond_destroy(&state.clients_changed);
    pthread_mutex_destroy(&state.lock);
    closelog();
    return state.context && thread_started ? 0 : 1;
}
