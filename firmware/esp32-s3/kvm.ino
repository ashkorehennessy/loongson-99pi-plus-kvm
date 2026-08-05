#if ARDUINO_USB_MODE
#error "请将 USB Mode 设置为 USB-OTG (TinyUSB)"
#endif

#include "USB.h"
#include "USBHIDKeyboard.h"
#include "USBHIDMouse.h"
#include "kvm_protocol.h"

USBHIDKeyboard Keyboard;
USBHIDAbsoluteMouse Mouse;

// ESP32-S3 UART1 link to the 99Pi.
// HardwareSerial.begin() takes RX first and TX second.
HardwareSerial Link(1);
constexpr int LINK_TX = 17;
constexpr int LINK_RX = 18;

static uint8_t rxFrame[KVM_PROTO_MAX_FRAME];
static size_t rxLength = 0;
static size_t rxExpected = 0;
static uint8_t currentModifiers = 0;
static uint8_t txSequence = 0;
static uint32_t lastValidFrameMs = 0;
static int32_t hostMouseX = 16384;
static int32_t hostMouseY = 16384;

static void releaseAllHid() {
  Keyboard.releaseAll();
  Mouse.buttons(0);
  currentModifiers = 0;
}

static void syncModifiers(uint8_t modifiers) {
  for (uint8_t bit = 0; bit < 8; ++bit) {
    const bool wasPressed = (currentModifiers & (1U << bit)) != 0;
    const bool shouldPress = (modifiers & (1U << bit)) != 0;
    const uint8_t usage = static_cast<uint8_t>(0xE0 + bit);

    if (wasPressed == shouldPress)
      continue;
    if (shouldPress)
      Keyboard.pressRaw(usage);
    else
      Keyboard.releaseRaw(usage);
  }
  currentModifiers = modifiers;
}

static void sendAck(uint8_t sequence, uint8_t status) {
  uint8_t payload[2] = { sequence, status };
  uint8_t frame[KVM_PROTO_MAX_FRAME];
  const size_t length = kvm_proto_build(
      frame, KVM_MSG_ACK, ++txSequence, payload, sizeof(payload));
  Link.write(frame, length);
}

static int32_t clampMouseCoordinate(int32_t value) {
  return value < 0 ? 0 : (value > 32767 ? 32767 : value);
}

static void moveAbsoluteMouse(uint16_t x, uint16_t y, int8_t wheel,
                              uint8_t buttons) {
  hostMouseX = x;
  hostMouseY = y;
  // Move first, then change the button state at the new coordinate. This
  // prevents a click from briefly landing at the previous cursor position.
  Mouse.move(static_cast<int16_t>(hostMouseX),
             static_cast<int16_t>(hostMouseY), wheel);
  Mouse.buttons(buttons);
}

static void moveRelativeMouse(int16_t dx, int16_t dy, int8_t wheel,
                              uint8_t buttons) {
  hostMouseX = clampMouseCoordinate(hostMouseX + dx);
  hostMouseY = clampMouseCoordinate(hostMouseY + dy);
  moveAbsoluteMouse(static_cast<uint16_t>(hostMouseX),
                    static_cast<uint16_t>(hostMouseY), wheel, buttons);
}

static void handleFrame(const uint8_t *frame, size_t length) {
  if (!kvm_proto_validate(frame, length))
    return;

  const uint8_t type = kvm_proto_type(frame);
  const uint8_t sequence = kvm_proto_seq(frame);
  const uint8_t *payload = kvm_proto_payload(frame);
  const uint16_t payloadLength = kvm_proto_payload_length(frame);
  uint8_t status = 0;

  lastValidFrameMs = millis();

  switch (type) {
    case KVM_MSG_KEY:
      if (payloadLength != 3) {
        status = 1;
        break;
      }
      if (payload[0] == KVM_KEY_PRESS) {
        syncModifiers(payload[1]);
        if (payload[2] != 0)
          Keyboard.pressRaw(payload[2]);
      } else if (payload[0] == KVM_KEY_RELEASE) {
        if (payload[2] != 0)
          Keyboard.releaseRaw(payload[2]);
        syncModifiers(payload[1]);
      }
      else
        status = 2;
      break;

    case KVM_MSG_MOUSE:
      if (payloadLength != 6) {
        status = 1;
        break;
      }
      moveRelativeMouse(static_cast<int16_t>(kvm_proto_le16(payload)),
                        static_cast<int16_t>(kvm_proto_le16(payload + 2)),
                        static_cast<int8_t>(payload[4]), payload[5]);
      break;

    case KVM_MSG_MOUSE_ABS:
      if (payloadLength != 6) {
        status = 1;
        break;
      }
      moveAbsoluteMouse(kvm_proto_le16(payload),
                        kvm_proto_le16(payload + 2),
                        static_cast<int8_t>(payload[4]), payload[5]);
      break;

    case KVM_MSG_RELEASE_ALL:
      if (payloadLength != 0) {
        status = 1;
        break;
      }
      releaseAllHid();
      break;

    case KVM_MSG_HELLO:
    case KVM_MSG_PING:
      if (payloadLength != 0)
        status = 1;
      break;

    default:
      status = 3;
      break;
  }

  // Do not ACK normal frames. The UART is shared with the 99Pi console, and
  // sending one ACK for every key press/release can fill the S3 TX queue and
  // prevent loop() from consuming new input. The daemon acknowledges the
  // browser heartbeat locally; only malformed/unsupported frames need an
  // error response from the S3.
  if (status != 0)
    sendAck(sequence, status);
}

static void resetParser() {
  rxLength = 0;
  rxExpected = 0;
}

static void feedLinkByte(uint8_t value) {
  if (rxLength == 0) {
    if (value == KVM_PROTO_MAGIC0)
      rxFrame[rxLength++] = value;
    return;
  }

  if (rxLength == 1 && value != KVM_PROTO_MAGIC1) {
    resetParser();
    if (value == KVM_PROTO_MAGIC0)
      rxFrame[rxLength++] = value;
    return;
  }

  if (rxLength >= sizeof(rxFrame)) {
    resetParser();
    return;
  }

  rxFrame[rxLength++] = value;

  if (rxLength == 7) {
    const size_t payloadLength = kvm_proto_le16(rxFrame + 5);
    if (payloadLength > KVM_PROTO_MAX_PAYLOAD) {
      resetParser();
      return;
    }
    rxExpected = 9 + payloadLength;
  }

  if (rxExpected && rxLength == rxExpected) {
    handleFrame(rxFrame, rxLength);
    resetParser();
  }
}

void setup() {
  Link.begin(115200, SERIAL_8N1, LINK_RX, LINK_TX);

  Keyboard.begin();
  Mouse.begin();
  USB.begin();
  lastValidFrameMs = millis();
  releaseAllHid();
}

void loop() {
  while (Link.available() > 0) {
    feedLinkByte(static_cast<uint8_t>(Link.read()));
  }

  // If the UART link disappears, never leave a key or mouse button held.
  if (millis() - lastValidFrameMs > 3000) {
    releaseAllHid();
    lastValidFrameMs = millis();
  }
}
