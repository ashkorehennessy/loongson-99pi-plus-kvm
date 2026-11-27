#ifndef LOONGSON_KVM_PROTOCOL_H
#define LOONGSON_KVM_PROTOCOL_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define KVM_PROTO_MAGIC0       0xA5
#define KVM_PROTO_MAGIC1       0x5A
#define KVM_PROTO_VERSION      0x01
#define KVM_PROTO_MAX_PAYLOAD  64
#define KVM_PROTO_MAX_FRAME    (9 + KVM_PROTO_MAX_PAYLOAD)

enum kvm_message_type {
    KVM_MSG_KEY            = 0x01,
    KVM_MSG_MOUSE          = 0x02,
    KVM_MSG_RELEASE_ALL    = 0x03,
    KVM_MSG_MOUSE_ABS      = 0x04,
    KVM_MSG_HELLO          = 0x10,
    KVM_MSG_PING           = 0x11,
    KVM_MSG_VIDEO_PROFILE  = 0x12,
    KVM_MSG_POWER          = 0x13,
    KVM_MSG_TEXT_KEYS      = 0x14,
    KVM_MSG_TEXT_CANCEL    = 0x15,
    KVM_MSG_HUB_REGISTER   = 0x20,
    KVM_MSG_HUB_VIDEO      = 0x21,
    KVM_MSG_HUB_UNREGISTER = 0x22,
    KVM_MSG_ACK            = 0x80,
    KVM_MSG_ERROR          = 0x81,
    KVM_MSG_MODE_LOCKED    = 0x82,
};

enum kvm_hub_video_action {
    KVM_HUB_VIDEO_STOP  = 0x00,
    KVM_HUB_VIDEO_START = 0x01,
};

enum kvm_power_action {
    KVM_POWER_SHORT_PRESS = 0x01,
    KVM_POWER_LONG_PRESS  = 0x02,
};

enum kvm_key_action {
    KVM_KEY_PRESS   = 0x01,
    KVM_KEY_RELEASE = 0x02,
};

static inline uint16_t kvm_proto_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline void kvm_proto_put_le16(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
}

static inline uint16_t kvm_proto_crc16(const uint8_t *data, size_t length)
{
    uint16_t crc = 0xFFFF;

    while (length--) {
        crc ^= (uint16_t)*data++ << 8;
        for (unsigned int bit = 0; bit < 8; bit++)
            crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021)
                                  : (uint16_t)(crc << 1);
    }

    return crc;
}

/*
 * Frame layout:
 *   A5 5A VER TYPE SEQ LEN_L LEN_H PAYLOAD... CRC_L CRC_H
 * CRC covers VER through the end of PAYLOAD, not the magic bytes.
 */
static inline size_t kvm_proto_build(uint8_t *frame, uint8_t type, uint8_t seq,
                                     const uint8_t *payload, size_t payload_len)
{
    uint16_t crc;

    if (!frame || payload_len > KVM_PROTO_MAX_PAYLOAD)
        return 0;

    frame[0] = KVM_PROTO_MAGIC0;
    frame[1] = KVM_PROTO_MAGIC1;
    frame[2] = KVM_PROTO_VERSION;
    frame[3] = type;
    frame[4] = seq;
    kvm_proto_put_le16(frame + 5, (uint16_t)payload_len);

    if (payload_len && payload)
        memcpy(frame + 7, payload, payload_len);

    crc = kvm_proto_crc16(frame + 2, 5 + payload_len);
    kvm_proto_put_le16(frame + 7 + payload_len, crc);
    return 9 + payload_len;
}

static inline size_t kvm_proto_frame_length(const uint8_t *frame)
{
    if (!frame || frame[0] != KVM_PROTO_MAGIC0 || frame[1] != KVM_PROTO_MAGIC1)
        return 0;

    return 9 + (size_t)kvm_proto_le16(frame + 5);
}

static inline int kvm_proto_validate(const uint8_t *frame, size_t length)
{
    size_t payload_len;
    uint16_t expected_crc;
    uint16_t actual_crc;

    if (!frame || length < 9 || length > KVM_PROTO_MAX_FRAME)
        return 0;
    if (frame[0] != KVM_PROTO_MAGIC0 || frame[1] != KVM_PROTO_MAGIC1)
        return 0;
    if (frame[2] != KVM_PROTO_VERSION)
        return 0;

    payload_len = kvm_proto_le16(frame + 5);
    if (payload_len > KVM_PROTO_MAX_PAYLOAD || length != 9 + payload_len)
        return 0;

    expected_crc = kvm_proto_le16(frame + 7 + payload_len);
    actual_crc = kvm_proto_crc16(frame + 2, 5 + payload_len);
    return expected_crc == actual_crc;
}

static inline uint8_t kvm_proto_type(const uint8_t *frame)
{
    return frame[3];
}

static inline uint8_t kvm_proto_seq(const uint8_t *frame)
{
    return frame[4];
}

static inline uint16_t kvm_proto_payload_length(const uint8_t *frame)
{
    return kvm_proto_le16(frame + 5);
}

static inline const uint8_t *kvm_proto_payload(const uint8_t *frame)
{
    return frame + 7;
}

#endif
