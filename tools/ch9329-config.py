#!/usr/bin/env python3
"""Read a CH9329 configuration and change only its UART baud rate."""

import argparse
import os
import select
import struct
import termios
import time
import tty


BAUDS = {
    1200: termios.B1200,
    2400: termios.B2400,
    4800: termios.B4800,
    9600: termios.B9600,
    19200: termios.B19200,
    38400: termios.B38400,
    57600: termios.B57600,
    115200: termios.B115200,
}


def packet(address, command, payload=b""):
    frame = bytearray((0x57, 0xAB, address, command, len(payload)))
    frame.extend(payload)
    frame.append(sum(frame) & 0xFF)
    return bytes(frame)


def read_packet(fd, wanted_command, timeout=1.0):
    buffer = bytearray()
    deadline = time.monotonic() + timeout

    while time.monotonic() < deadline:
        readable, _, _ = select.select([fd], [], [], deadline - time.monotonic())
        if not readable:
            break
        try:
            chunk = os.read(fd, 256)
        except BlockingIOError:
            continue
        if not chunk:
            continue
        buffer.extend(chunk)

        while len(buffer) >= 6:
            marker = buffer.find(b"\x57\xAB")
            if marker < 0:
                buffer.clear()
                break
            if marker:
                del buffer[:marker]
            if len(buffer) < 5:
                break
            length = 6 + buffer[4]
            if len(buffer) < length:
                break
            frame = bytes(buffer[:length])
            del buffer[:length]
            if (sum(frame[:-1]) & 0xFF) != frame[-1]:
                continue
            if frame[3] == wanted_command:
                return frame

    raise TimeoutError(f"no CH9329 response 0x{wanted_command:02x}")


def configure_port(fd, baud):
    tty.setraw(fd)
    attrs = termios.tcgetattr(fd)
    attrs[4] = BAUDS[baud]
    attrs[5] = BAUDS[baud]
    attrs[2] |= termios.CLOCAL | termios.CREAD
    attrs[2] &= ~(termios.PARENB | termios.CSTOPB)
    if hasattr(termios, "CRTSCTS"):
        attrs[2] &= ~termios.CRTSCTS
    termios.tcsetattr(fd, termios.TCSANOW, attrs)
    termios.tcflush(fd, termios.TCIOFLUSH)


def transact(fd, command, payload=b""):
    os.write(fd, packet(0x00, command, payload))
    termios.tcdrain(fd)
    return read_packet(fd, command | 0x80)


def main():
    parser = argparse.ArgumentParser(
        description="Set CH9329 UART baud while preserving its other parameters"
    )
    parser.add_argument("device", help="CH340 serial device, for example /dev/ttyUSB0")
    parser.add_argument("--current-baud", type=int, default=9600, choices=BAUDS)
    parser.add_argument("--baud", type=int, default=115200, choices=BAUDS)
    args = parser.parse_args()

    fd = os.open(args.device, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    try:
        configure_port(fd, args.current_baud)
        response = transact(fd, 0x08)
        payload = bytearray(response[5:-1])
        if len(payload) != 50:
            raise RuntimeError(f"unexpected configuration length: {len(payload)}")

        old_baud = struct.unpack(">I", payload[3:7])[0]
        print(
            f"current: work_mode=0x{payload[0]:02x} "
            f"serial_mode=0x{payload[1]:02x} address=0x{payload[2]:02x} "
            f"baud={old_baud}"
        )

        # SET_PARA_CFG only accepts software mode values. Hardware jumpers
        # still select the actual mode at the next power-up.
        payload[0] = 0x00
        payload[1] = 0x00
        payload[3:7] = struct.pack(">I", args.baud)

        response = transact(fd, 0x09, payload)
        status = response[5] if response[4] else 0xFF
        if status != 0:
            raise RuntimeError(f"CH9329 rejected configuration: status 0x{status:02x}")
        print(
            f"saved baud={args.baud}; unplug and reconnect the CH9329 USB "
            "for the new setting to take effect"
        )
    finally:
        os.close(fd)


if __name__ == "__main__":
    main()
