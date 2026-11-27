#define _DEFAULT_SOURCE

#include "transcoder.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/hwcontext.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>

#define MAX_JPEG_FRAME_BYTES (4 * 1024 * 1024)
#define HTTP_RBUF_SIZE       65536

struct byte_accum {
    uint8_t *data;
    size_t len;
    size_t cap;
};

struct http_mjpeg_reader {
    int fd;
    uint8_t buf[HTTP_RBUF_SIZE];
    size_t pos;
    size_t len;
};

struct kvm_transcoder {
    kvm_transcoder_chunk_cb cb;
    void *userdata;
    pthread_mutex_t lock;
    pthread_t thread;
    int thread_running;
    atomic_int stop_flag;
    atomic_int force_keyframe;
    atomic_uint_fast32_t generation;
    char input_url[256];
    char vaapi_device[128];
    int target_fps;
    int qp;
};

struct encoder_pipeline {
    AVBufferRef *hw_dev_ctx;
    AVFilterGraph *filter_graph;
    AVFilterContext *src_ctx;
    AVFilterContext *sink_ctx;
    AVCodecContext *enc_ctx;
    AVFormatContext *ofmt_ctx;
    AVIOContext *pb;
    struct byte_accum accum;
    int width;
    int height;
    int in_pix_fmt;
    int fps;
    int qp;
    int64_t last_pts;
    uint32_t generation;
};

static int64_t now_monotonic_us(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0)
        return 0;
    return (int64_t)ts.tv_sec * 1000000LL + (int64_t)ts.tv_nsec / 1000LL;
}

static int parse_http_url(const char *url, char *host, size_t host_sz,
                          int *port, char *path, size_t path_sz)
{
    const char *p = url;
    const char *slash;
    const char *colon;
    size_t hlen;

    if (strncmp(p, "http://", 7) == 0)
        p += 7;
    slash = strchr(p, '/');
    if (slash) {
        snprintf(path, path_sz, "%s", slash);
        hlen = (size_t)(slash - p);
    } else {
        snprintf(path, path_sz, "/");
        hlen = strlen(p);
    }
    if (hlen == 0 || hlen >= host_sz)
        return -1;

    colon = memchr(p, ':', hlen);
    if (colon) {
        size_t n = (size_t)(colon - p);
        if (n == 0 || n >= host_sz)
            return -1;
        memcpy(host, p, n);
        host[n] = '\0';
        *port = atoi(colon + 1);
    } else {
        memcpy(host, p, hlen);
        host[hlen] = '\0';
        *port = 80;
    }
    return (*port > 0 && *port <= 65535) ? 0 : -1;
}

static int mjpeg_open(struct http_mjpeg_reader *r, const char *url,
                      atomic_int *stop_flag)
{
    char host[128], path[128], port_str[16], req[384];
    struct addrinfo hints, *res = NULL, *it;
    int port = 80;
    int fd = -1;
    int one = 1;

    memset(r, 0, sizeof(*r));
    r->fd = -1;

    if (parse_http_url(url, host, sizeof(host), &port, path, sizeof(path)) < 0)
        return -1;
    snprintf(port_str, sizeof(port_str), "%d", port);

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, port_str, &hints, &res) != 0)
        return -1;

    for (it = res; it; it = it->ai_next) {
        int flags;
        fd = socket(it->ai_family, it->ai_socktype | SOCK_CLOEXEC, it->ai_protocol);
        if (fd < 0)
            continue;
        flags = fcntl(fd, F_GETFL, 0);
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        if (connect(fd, it->ai_addr, it->ai_addrlen) < 0) {
            if (errno != EINPROGRESS) {
                close(fd);
                fd = -1;
                continue;
            }
            struct pollfd pfd = { .fd = fd, .events = POLLOUT };
            int pr = 0;
            for (int i = 0; i < 40 && !atomic_load(stop_flag); i++) {
                pr = poll(&pfd, 1, 50);
                if (pr != 0)
                    break;
            }
            if (pr <= 0) {
                close(fd);
                fd = -1;
                continue;
            }
            int soerr = 0;
            socklen_t slen = sizeof(soerr);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &slen) < 0 || soerr != 0) {
                close(fd);
                fd = -1;
                continue;
            }
        }
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        break;
    }
    freeaddrinfo(res);
    if (fd < 0)
        return -1;

    snprintf(req, sizeof(req),
             "GET %s HTTP/1.1\r\n"
             "Host: %s:%d\r\n"
             "Connection: keep-alive\r\n\r\n",
             path, host, port);
    size_t req_len = strlen(req), off = 0;
    while (off < req_len && !atomic_load(stop_flag)) {
        ssize_t w = send(fd, req + off, req_len - off, MSG_NOSIGNAL);
        if (w > 0) {
            off += (size_t)w;
            continue;
        }
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pfd = { .fd = fd, .events = POLLOUT };
            if (poll(&pfd, 1, 100) > 0)
                continue;
        }
        close(fd);
        return -1;
    }

    r->fd = fd;
    return 0;
}

static void mjpeg_close(struct http_mjpeg_reader *r)
{
    if (r->fd >= 0) {
        close(r->fd);
        r->fd = -1;
    }
    r->pos = 0;
    r->len = 0;
}

static int mjpeg_fill(struct http_mjpeg_reader *r, atomic_int *stop_flag)
{
    int waited_ms = 0;

    r->pos = 0;
    r->len = 0;
    while (!atomic_load(stop_flag) && waited_ms < 4000) {
        struct pollfd pfd = { .fd = r->fd, .events = POLLIN };
        int pr = poll(&pfd, 1, 100);
        if (pr < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (pr == 0) {
            waited_ms += 100;
            continue;
        }
        ssize_t n = recv(r->fd, r->buf, sizeof(r->buf), 0);
        if (n > 0) {
            r->len = (size_t)n;
            return 0;
        }
        if (n == 0)
            return -1;
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
            return -1;
    }
    return -1;
}

static int mjpeg_read_line(struct http_mjpeg_reader *r, char *line,
                           size_t line_sz, atomic_int *stop_flag)
{
    size_t out = 0;

    while (!atomic_load(stop_flag)) {
        if (r->pos >= r->len) {
            if (mjpeg_fill(r, stop_flag) < 0)
                return -1;
        }
        uint8_t c = r->buf[r->pos++];
        if (c == '\n') {
            if (out > 0 && line[out - 1] == '\r')
                out--;
            line[out] = '\0';
            return (int)out;
        }
        if (out + 1 < line_sz)
            line[out++] = (char)c;
    }
    return -1;
}

static int mjpeg_read_exact(struct http_mjpeg_reader *r, uint8_t *dst,
                            size_t count, atomic_int *stop_flag)
{
    size_t got = 0;

    while (got < count && !atomic_load(stop_flag)) {
        if (r->pos < r->len) {
            size_t avail = r->len - r->pos;
            size_t take = avail < (count - got) ? avail : (count - got);
            memcpy(dst + got, r->buf + r->pos, take);
            r->pos += take;
            got += take;
            continue;
        }
        if (mjpeg_fill(r, stop_flag) < 0)
            return -1;
    }
    return got == count ? 0 : -1;
}

/* Read the next complete JPEG frame immediately when its Content-Length bytes
 * arrive, without waiting for the subsequent multipart boundary. */
static int mjpeg_read_frame(struct http_mjpeg_reader *r, uint8_t **buf,
                            size_t *cap, size_t *out_len,
                            atomic_int *stop_flag)
{
    char line[256];
    size_t content_len = 0;

    while (!atomic_load(stop_flag)) {
        int n = mjpeg_read_line(r, line, sizeof(line), stop_flag);
        if (n < 0)
            return -1;
        if (n == 0) {
            if (content_len > 0)
                break;
            continue;
        }
        if (strncasecmp(line, "Content-Length:", 15) == 0) {
            long val = strtol(line + 15, NULL, 10);
            if (val > 0 && val <= MAX_JPEG_FRAME_BYTES)
                content_len = (size_t)val;
        }
    }

    if (content_len == 0 || atomic_load(stop_flag))
        return -1;

    if (content_len + AV_INPUT_BUFFER_PADDING_SIZE > *cap) {
        size_t next = content_len + AV_INPUT_BUFFER_PADDING_SIZE + 65536;
        uint8_t *grown = realloc(*buf, next);
        if (!grown)
            return -1;
        *buf = grown;
        *cap = next;
    }

    if (mjpeg_read_exact(r, *buf, content_len, stop_flag) < 0)
        return -1;
    memset(*buf + content_len, 0, AV_INPUT_BUFFER_PADDING_SIZE);
    *out_len = content_len;
    return 0;
}

static int accum_write(void *opaque, uint8_t *buf, int buf_size)
{
    struct byte_accum *acc = opaque;
    size_t needed;

    if (buf_size <= 0)
        return 0;
    needed = acc->len + (size_t)buf_size;
    if (needed > acc->cap) {
        size_t next_cap = acc->cap ? acc->cap * 2 : 65536;
        uint8_t *grown;
        while (next_cap < needed)
            next_cap *= 2;
        grown = realloc(acc->data, next_cap);
        if (!grown)
            return AVERROR(ENOMEM);
        acc->data = grown;
        acc->cap = next_cap;
    }
    memcpy(acc->data + acc->len, buf, (size_t)buf_size);
    acc->len += (size_t)buf_size;
    return buf_size;
}

static enum AVPixelFormat get_vaapi_format(AVCodecContext *ctx,
                                           const enum AVPixelFormat *pix_fmts)
{
    const enum AVPixelFormat *p;

    (void)ctx;
    for (p = pix_fmts; *p != AV_PIX_FMT_NONE; p++) {
        if (*p == AV_PIX_FMT_VAAPI)
            return *p;
    }
    return pix_fmts[0];
}

static void pipeline_close(struct encoder_pipeline *pl)
{
    if (!pl)
        return;
    if (pl->ofmt_ctx) {
        if (pl->pb) {
            av_freep(&pl->pb->buffer);
            avio_context_free(&pl->pb);
        }
        avformat_free_context(pl->ofmt_ctx);
        pl->ofmt_ctx = NULL;
    }
    avcodec_free_context(&pl->enc_ctx);
    avfilter_graph_free(&pl->filter_graph);
    pl->src_ctx = NULL;
    pl->sink_ctx = NULL;
    free(pl->accum.data);
    pl->accum.data = NULL;
    pl->accum.len = 0;
    pl->accum.cap = 0;
    pl->width = 0;
    pl->height = 0;
    pl->in_pix_fmt = AV_PIX_FMT_NONE;
}

static int pipeline_init(struct encoder_pipeline *pl,
                         struct kvm_transcoder *tc,
                         AVFrame *sample_frame)
{
    const AVFilter *buffersrc = avfilter_get_by_name("buffer");
    const AVFilter *buffersink = avfilter_get_by_name("buffersink");
    AVFilterInOut *inputs = NULL;
    AVFilterInOut *outputs = NULL;
    AVBufferSrcParameters *par = NULL;
    const AVCodec *enc = NULL;
    AVDictionary *enc_opts = NULL;
    AVDictionary *mux_opts = NULL;
    AVStream *stream = NULL;
    uint8_t *avio_buf = NULL;
    char args[256];
    char filter_desc[128];
    char errbuf[128];
    int ret;

    pipeline_close(pl);
    pl->width = sample_frame->width;
    pl->height = sample_frame->height;
    pl->in_pix_fmt = sample_frame->format;
    pl->fps = tc->target_fps > 0 ? tc->target_fps : 30;
    pl->qp = tc->qp > 0 ? tc->qp : 24;
    pl->last_pts = -1;
    pl->generation = atomic_fetch_add(&tc->generation, 1) + 1;

    pl->filter_graph = avfilter_graph_alloc();
    if (!pl->filter_graph)
        return AVERROR(ENOMEM);

    snprintf(args, sizeof(args),
             "video_size=%dx%d:pix_fmt=%d:time_base=1/90000:pixel_aspect=1/1",
             pl->width, pl->height, pl->in_pix_fmt);
    ret = avfilter_graph_create_filter(&pl->src_ctx, buffersrc, "in",
                                       args, NULL, pl->filter_graph);
    if (ret < 0)
        goto fail;

    if (sample_frame->format == AV_PIX_FMT_VAAPI && sample_frame->hw_frames_ctx) {
        par = av_buffersrc_parameters_alloc();
        if (!par) {
            ret = AVERROR(ENOMEM);
            goto fail;
        }
        par->format = AV_PIX_FMT_VAAPI;
        par->width = pl->width;
        par->height = pl->height;
        par->time_base = (AVRational){1, 90000};
        par->hw_frames_ctx = sample_frame->hw_frames_ctx;
        ret = av_buffersrc_parameters_set(pl->src_ctx, par);
        av_freep(&par);
        if (ret < 0)
            goto fail;
        snprintf(filter_desc, sizeof(filter_desc), "scale_vaapi=format=nv12");
    } else {
        snprintf(filter_desc, sizeof(filter_desc), "format=nv12,hwupload");
    }

    ret = avfilter_graph_create_filter(&pl->sink_ctx, buffersink, "out",
                                       NULL, NULL, pl->filter_graph);
    if (ret < 0)
        goto fail;

    outputs = avfilter_inout_alloc();
    inputs = avfilter_inout_alloc();
    if (!outputs || !inputs) {
        ret = AVERROR(ENOMEM);
        goto fail;
    }

    outputs->name = av_strdup("in");
    outputs->filter_ctx = pl->src_ctx;
    outputs->pad_idx = 0;
    outputs->next = NULL;

    inputs->name = av_strdup("out");
    inputs->filter_ctx = pl->sink_ctx;
    inputs->pad_idx = 0;
    inputs->next = NULL;

    ret = avfilter_graph_parse_ptr(pl->filter_graph, filter_desc,
                                   &inputs, &outputs, NULL);
    avfilter_inout_free(&inputs);
    avfilter_inout_free(&outputs);
    if (ret < 0)
        goto fail;

    for (unsigned int i = 0; i < pl->filter_graph->nb_filters; i++) {
        AVFilterContext *f = pl->filter_graph->filters[i];
        if (!f->hw_device_ctx)
            f->hw_device_ctx = av_buffer_ref(pl->hw_dev_ctx);
    }

    ret = avfilter_graph_config(pl->filter_graph, NULL);
    if (ret < 0)
        goto fail;

    enc = avcodec_find_encoder_by_name("h264_vaapi");
    if (!enc) {
        syslog(LOG_ERR, "h264_vaapi encoder not available");
        ret = AVERROR_ENCODER_NOT_FOUND;
        goto fail;
    }

    pl->enc_ctx = avcodec_alloc_context3(enc);
    if (!pl->enc_ctx) {
        ret = AVERROR(ENOMEM);
        goto fail;
    }

    pl->enc_ctx->width = pl->width;
    pl->enc_ctx->height = pl->height;
    pl->enc_ctx->time_base = (AVRational){1, 90000};
    pl->enc_ctx->framerate = (AVRational){pl->fps, 1};
    pl->enc_ctx->sample_aspect_ratio = (AVRational){1, 1};
    pl->enc_ctx->pix_fmt = AV_PIX_FMT_VAAPI;
    pl->enc_ctx->gop_size = pl->fps * 2;
    pl->enc_ctx->max_b_frames = 0;
    pl->enc_ctx->refs = 1;
    pl->enc_ctx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER | AV_CODEC_FLAG_LOW_DELAY;
    pl->enc_ctx->hw_device_ctx = av_buffer_ref(pl->hw_dev_ctx);
    pl->enc_ctx->hw_frames_ctx = av_buffer_ref(
        av_buffersink_get_hw_frames_ctx(pl->sink_ctx));
    if (!pl->enc_ctx->hw_frames_ctx) {
        syslog(LOG_ERR, "filter sink did not provide VAAPI hw_frames_ctx");
        ret = AVERROR(EINVAL);
        goto fail;
    }

    /* Constrained Baseline guarantees max_num_reorder_frames=0 so browsers
     * render each frame immediately without a 4-6 frame reorder buffer. */
    av_dict_set(&enc_opts, "profile", "constrained_baseline", 0);
    av_dict_set(&enc_opts, "rc_mode", "CQP", 0);
    av_dict_set_int(&enc_opts, "qp", pl->qp, 0);
    av_dict_set_int(&enc_opts, "async_depth", 1, 0);

    ret = avcodec_open2(pl->enc_ctx, enc, &enc_opts);
    av_dict_free(&enc_opts);
    if (ret < 0)
        goto fail;

    ret = avformat_alloc_output_context2(&pl->ofmt_ctx, NULL, "mp4", NULL);
    if (ret < 0 || !pl->ofmt_ctx)
        goto fail;

    avio_buf = av_malloc(32768);
    if (!avio_buf) {
        ret = AVERROR(ENOMEM);
        goto fail;
    }
    pl->pb = avio_alloc_context(avio_buf, 32768, 1, &pl->accum,
                                NULL, accum_write, NULL);
    if (!pl->pb) {
        av_free(avio_buf);
        ret = AVERROR(ENOMEM);
        goto fail;
    }
    pl->ofmt_ctx->pb = pl->pb;
    pl->ofmt_ctx->flags |= AVFMT_FLAG_CUSTOM_IO | AVFMT_FLAG_FLUSH_PACKETS;

    stream = avformat_new_stream(pl->ofmt_ctx, NULL);
    if (!stream) {
        ret = AVERROR(ENOMEM);
        goto fail;
    }
    ret = avcodec_parameters_from_context(stream->codecpar, pl->enc_ctx);
    if (ret < 0)
        goto fail;
    stream->time_base = (AVRational){1, 90000};

    /* frag_custom + explicit av_write_frame(NULL) emits each frame's moof+mdat
     * immediately with zero 1-frame muxer lookahead delay. */
    av_dict_set(&mux_opts, "movflags",
                "+empty_moov+default_base_moof+frag_custom+omit_tfhd_offset",
                0);
    pl->accum.len = 0;
    ret = avformat_write_header(pl->ofmt_ctx, &mux_opts);
    av_dict_free(&mux_opts);
    if (ret < 0)
        goto fail;
    avio_flush(pl->pb);

    syslog(LOG_INFO,
           "VAAPI low-latency pipeline ready: %dx%d (%s -> nv12 -> h264_vaapi CB CQP=%d async=1, %dfps, init=%zuB, gen=%u)",
           pl->width, pl->height, av_get_pix_fmt_name(pl->in_pix_fmt),
           pl->qp, pl->fps, pl->accum.len, pl->generation);

    if (pl->accum.len > 0 && tc->cb) {
        tc->cb(KVM_VIDEO_CHUNK_INIT, pl->generation,
               pl->accum.data, pl->accum.len, tc->userdata);
    }
    atomic_store(&tc->force_keyframe, 1);
    return 0;

fail:
    avfilter_inout_free(&inputs);
    avfilter_inout_free(&outputs);
    av_dict_free(&enc_opts);
    av_dict_free(&mux_opts);
    av_strerror(ret, errbuf, sizeof(errbuf));
    syslog(LOG_WARNING, "VAAPI pipeline init failed: %s", errbuf);
    pipeline_close(pl);
    return ret;
}

static int run_session(struct kvm_transcoder *tc, AVBufferRef *hw_dev_ctx)
{
    struct http_mjpeg_reader *reader = NULL;
    AVCodecContext *dec_ctx = NULL;
    const AVCodec *dec = NULL;
    AVPacket *in_pkt = NULL;
    AVPacket *out_pkt = NULL;
    AVFrame *dec_frame = NULL;
    AVFrame *filt_frame = NULL;
    struct encoder_pipeline pl;
    uint8_t *jpeg_buf = NULL;
    size_t jpeg_cap = 0;
    int64_t start_us = 0;
    int ret = 0;

    memset(&pl, 0, sizeof(pl));
    pl.hw_dev_ctx = hw_dev_ctx;
    pl.in_pix_fmt = AV_PIX_FMT_NONE;

    reader = calloc(1, sizeof(*reader));
    if (!reader)
        return AVERROR(ENOMEM);
    reader->fd = -1;

    if (mjpeg_open(reader, tc->input_url, &tc->stop_flag) < 0) {
        free(reader);
        return -1;
    }

    dec = avcodec_find_decoder(AV_CODEC_ID_MJPEG);
    if (!dec) {
        ret = AVERROR_DECODER_NOT_FOUND;
        goto cleanup;
    }
    dec_ctx = avcodec_alloc_context3(dec);
    if (!dec_ctx) {
        ret = AVERROR(ENOMEM);
        goto cleanup;
    }
    dec_ctx->hw_device_ctx = av_buffer_ref(hw_dev_ctx);
    dec_ctx->get_format = get_vaapi_format;
    dec_ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;

    ret = avcodec_open2(dec_ctx, dec, NULL);
    if (ret < 0)
        goto cleanup;

    in_pkt = av_packet_alloc();
    out_pkt = av_packet_alloc();
    dec_frame = av_frame_alloc();
    filt_frame = av_frame_alloc();
    if (!in_pkt || !out_pkt || !dec_frame || !filt_frame) {
        ret = AVERROR(ENOMEM);
        goto cleanup;
    }

    start_us = now_monotonic_us();

    while (!atomic_load(&tc->stop_flag)) {
        size_t jpeg_len = 0;
        int64_t now_us;
        int64_t frame_pts;
        int64_t frame_dur;

        if (mjpeg_read_frame(reader, &jpeg_buf, &jpeg_cap, &jpeg_len,
                             &tc->stop_flag) < 0)
            break;

        av_packet_unref(in_pkt);
        in_pkt->data = jpeg_buf;
        in_pkt->size = (int)jpeg_len;

        ret = avcodec_send_packet(dec_ctx, in_pkt);
        in_pkt->data = NULL;
        in_pkt->size = 0;
        if (ret < 0)
            continue;

        while (!atomic_load(&tc->stop_flag)) {
            ret = avcodec_receive_frame(dec_ctx, dec_frame);
            if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF)
                break;
            if (ret < 0)
                break;

            if (dec_frame->width != pl.width ||
                dec_frame->height != pl.height ||
                dec_frame->format != pl.in_pix_fmt) {
                if (pipeline_init(&pl, tc, dec_frame) < 0) {
                    av_frame_unref(dec_frame);
                    ret = -1;
                    goto cleanup;
                }
                start_us = now_monotonic_us();
            }

            now_us = now_monotonic_us();
            frame_pts = ((now_us - start_us) * 90LL) / 1000LL;
            if (pl.last_pts < 0) {
                frame_pts = 0;
                frame_dur = 90000 / (pl.fps > 0 ? pl.fps : 30);
            } else {
                if (frame_pts <= pl.last_pts)
                    frame_pts = pl.last_pts + 1;
                frame_dur = frame_pts - pl.last_pts;
                if (frame_dur > 45000)
                    frame_dur = 90000 / (pl.fps > 0 ? pl.fps : 30);
            }
            pl.last_pts = frame_pts;
            dec_frame->pts = frame_pts;

            if (av_buffersrc_add_frame_flags(pl.src_ctx, dec_frame,
                                             AV_BUFFERSRC_FLAG_KEEP_REF) < 0) {
                av_frame_unref(dec_frame);
                continue;
            }
            av_frame_unref(dec_frame);

            while (av_buffersink_get_frame(pl.sink_ctx, filt_frame) >= 0) {
                filt_frame->pts = frame_pts;
                if (atomic_exchange(&tc->force_keyframe, 0))
                    filt_frame->pict_type = AV_PICTURE_TYPE_I;
                else
                    filt_frame->pict_type = AV_PICTURE_TYPE_NONE;

                ret = avcodec_send_frame(pl.enc_ctx, filt_frame);
                av_frame_unref(filt_frame);
                if (ret < 0)
                    continue;

                while (avcodec_receive_packet(pl.enc_ctx, out_pkt) >= 0) {
                    int is_key = (out_pkt->flags & AV_PKT_FLAG_KEY) != 0;

                    out_pkt->stream_index = 0;
                    if (out_pkt->pts == AV_NOPTS_VALUE)
                        out_pkt->pts = frame_pts;
                    out_pkt->dts = out_pkt->pts;
                    out_pkt->duration = frame_dur;

                    av_packet_rescale_ts(out_pkt,
                                         pl.enc_ctx->time_base,
                                         pl.ofmt_ctx->streams[0]->time_base);

                    pl.accum.len = 0;
                    if (av_write_frame(pl.ofmt_ctx, out_pkt) >= 0) {
                        /* Force immediate flush of this single-frame fragment. */
                        av_write_frame(pl.ofmt_ctx, NULL);
                        avio_flush(pl.pb);
                        if (pl.accum.len > 0 && tc->cb) {
                            tc->cb(is_key ? KVM_VIDEO_CHUNK_KEY
                                          : KVM_VIDEO_CHUNK_DELTA,
                                   pl.generation,
                                   pl.accum.data, pl.accum.len,
                                   tc->userdata);
                        }
                    }
                    av_packet_unref(out_pkt);
                }
            }
        }
    }

cleanup:
    pipeline_close(&pl);
    free(jpeg_buf);
    av_frame_free(&filt_frame);
    av_frame_free(&dec_frame);
    av_packet_free(&out_pkt);
    av_packet_free(&in_pkt);
    avcodec_free_context(&dec_ctx);
    if (reader) {
        mjpeg_close(reader);
        free(reader);
    }
    return ret;
}

static void *transcoder_thread(void *arg)
{
    struct kvm_transcoder *tc = arg;
    AVBufferRef *hw_dev_ctx = NULL;
    int ret;

    setenv("LIBVA_DRIVER_NAME", "iHD", 0);
    av_log_set_level(AV_LOG_ERROR);

    ret = av_hwdevice_ctx_create(&hw_dev_ctx, AV_HWDEVICE_TYPE_VAAPI,
                                 tc->vaapi_device, NULL, 0);
    if (ret < 0) {
        char errbuf[128];
        av_strerror(ret, errbuf, sizeof(errbuf));
        syslog(LOG_ERR, "failed to open VAAPI device %s: %s",
               tc->vaapi_device, errbuf);
        return NULL;
    }

    syslog(LOG_INFO, "transcoder started (%s -> %s, fps=%d, qp=%d)",
           tc->input_url, tc->vaapi_device, tc->target_fps, tc->qp);

    while (!atomic_load(&tc->stop_flag)) {
        run_session(tc, hw_dev_ctx);
        for (int i = 0; i < 6 && !atomic_load(&tc->stop_flag); i++)
            usleep(50000);
    }

    av_buffer_unref(&hw_dev_ctx);
    syslog(LOG_INFO, "transcoder stopped");
    return NULL;
}

struct kvm_transcoder *kvm_transcoder_create(kvm_transcoder_chunk_cb cb,
                                             void *userdata)
{
    struct kvm_transcoder *tc = calloc(1, sizeof(*tc));
    if (!tc)
        return NULL;
    tc->cb = cb;
    tc->userdata = userdata;
    pthread_mutex_init(&tc->lock, NULL);
    return tc;
}

void kvm_transcoder_destroy(struct kvm_transcoder *tc)
{
    if (!tc)
        return;
    kvm_transcoder_stop(tc);
    pthread_mutex_destroy(&tc->lock);
    free(tc);
}

int kvm_transcoder_start(struct kvm_transcoder *tc,
                         const struct kvm_transcoder_config *cfg)
{
    int rc;

    if (!tc || !cfg || !cfg->input_url || !cfg->vaapi_device)
        return -1;

    kvm_transcoder_stop(tc);

    pthread_mutex_lock(&tc->lock);
    snprintf(tc->input_url, sizeof(tc->input_url), "%s", cfg->input_url);
    snprintf(tc->vaapi_device, sizeof(tc->vaapi_device), "%s", cfg->vaapi_device);
    tc->target_fps = cfg->target_fps > 0 ? cfg->target_fps : 30;
    tc->qp = cfg->qp > 0 ? cfg->qp : 24;
    atomic_store(&tc->stop_flag, 0);
    atomic_store(&tc->force_keyframe, 1);

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 1024 * 1024);
    rc = pthread_create(&tc->thread, &attr, transcoder_thread, tc);
    pthread_attr_destroy(&attr);
    if (rc == 0)
        tc->thread_running = 1;
    pthread_mutex_unlock(&tc->lock);
    return rc == 0 ? 0 : -1;
}

void kvm_transcoder_stop(struct kvm_transcoder *tc)
{
    pthread_t th;
    int join_needed = 0;

    if (!tc)
        return;

    pthread_mutex_lock(&tc->lock);
    if (tc->thread_running) {
        atomic_store(&tc->stop_flag, 1);
        th = tc->thread;
        tc->thread_running = 0;
        join_needed = 1;
    }
    pthread_mutex_unlock(&tc->lock);

    if (join_needed)
        pthread_join(th, NULL);
}

void kvm_transcoder_request_keyframe(struct kvm_transcoder *tc)
{
    if (tc)
        atomic_store(&tc->force_keyframe, 1);
}

int kvm_transcoder_is_running(struct kvm_transcoder *tc)
{
    int running;

    if (!tc)
        return 0;
    pthread_mutex_lock(&tc->lock);
    running = tc->thread_running;
    pthread_mutex_unlock(&tc->lock);
    return running;
}
