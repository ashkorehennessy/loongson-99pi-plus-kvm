#ifndef KVM_HUB_TRANSCODER_H
#define KVM_HUB_TRANSCODER_H

#include <stddef.h>
#include <stdint.h>

enum kvm_video_chunk_type {
    KVM_VIDEO_CHUNK_INIT  = 0x01,
    KVM_VIDEO_CHUNK_KEY   = 0x02,
    KVM_VIDEO_CHUNK_DELTA = 0x03,
};

typedef void (*kvm_transcoder_chunk_cb)(uint8_t chunk_type,
                                        uint32_t generation,
                                        const uint8_t *data,
                                        size_t length,
                                        void *userdata);

struct kvm_transcoder_config {
    const char *input_url;
    const char *vaapi_device;
    int target_fps;
    int qp;
};

struct kvm_transcoder;

struct kvm_transcoder *kvm_transcoder_create(kvm_transcoder_chunk_cb cb,
                                             void *userdata);
void kvm_transcoder_destroy(struct kvm_transcoder *tc);

int kvm_transcoder_start(struct kvm_transcoder *tc,
                         const struct kvm_transcoder_config *cfg);
void kvm_transcoder_stop(struct kvm_transcoder *tc);
void kvm_transcoder_request_keyframe(struct kvm_transcoder *tc);
int kvm_transcoder_is_running(struct kvm_transcoder *tc);

#endif
