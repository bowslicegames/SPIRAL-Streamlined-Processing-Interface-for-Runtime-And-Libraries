#!/usr/bin/env python3
"""Host-side 802.11 test radio peer for the Spiral PCI ivshmem driver.

QEMU has no 802.11 NIC.  It can expose a shared-memory PCI BAR, and this
process maps the same file QEMU uses as its memory backend.  The guest writes a
real 802.11 frame into the TX slot; this peer parses it, answers probe/auth/
association/data frames, and writes a real 802.11 frame back.

This is a test radio, not a hardware Wi-Fi driver.
"""
import mmap
import os
import signal
import struct
import sys
import time
import zlib

SIZE = 0x100000
MAGIC = 0x49464957
VERSION = 1
OFF_MAGIC = 0
OFF_VERSION = 4
OFF_HOST_SEQ = 8
OFF_GUEST_SEQ = 12
OFF_TX_LEN = 16
OFF_RX_LEN = 18
OFF_READY = 20
OFF_RADIO = 21
OFF_HOST_MAC = 22
OFF_CHANNEL = 28
OFF_TX = 64
OFF_RX = OFF_TX + 1600
FRAME_MAX = 1600
HDR = 24
FCS = 4

HOST_MAC = bytes([0x02, 0x11, 0x22, 0x33, 0x44, 0xAA])
BROADCAST = b"\xff" * 6
RATES = bytes([0x82, 0x84, 0x8B, 0x96])

APS = [
    ("Spiral-Lab", bytes([0x02, 0x11, 0x22, 0x33, 0x44, 0x01]), 1, True, "spiral123"),
    ("Spiral-Guest", bytes([0x02, 0x11, 0x22, 0x33, 0x44, 0x02]), 6, False, None),
    ("Cafe-5G", bytes([0x02, 0x11, 0x22, 0x33, 0x44, 0x03]), 36, True, "coffee123"),
    ("Lab-IoT", bytes([0x02, 0x11, 0x22, 0x33, 0x44, 0x04]), 11, True, "iot-lab"),
]
AP_BY_SSID = {a[0]: a for a in APS}

stop = False


def stopping(_signum, _frame):
    global stop
    stop = True


def ie(kind, body):
    if isinstance(body, str):
        body = body.encode()
    if len(body) > 255:
        body = body[:255]
    return bytes([kind, len(body)]) + body


def find_ie(ies, kind):
    off = 0
    while off + 2 <= len(ies):
        t = ies[off]
        n = ies[off + 1]
        if off + 2 + n > len(ies):
            return None
        if t == kind:
            return ies[off + 2:off + 2 + n]
        off += 2 + n
    return None


def build(ftype, subtype, dst, src, bssid, seq, body=b"", fcs=True):
    fc = ((subtype & 0xF) << 4) | ((ftype & 3) << 2)
    frame = (
        struct.pack("<H", fc)
        + b"\x00\x00"
        + dst
        + src
        + bssid
        + struct.pack("<H", (seq & 0xFFF) << 4)
        + body
    )
    if fcs:
        frame += struct.pack("<I", zlib.crc32(frame) & 0xFFFFFFFF)
    return frame


def parse(frame):
    if len(frame) < HDR + FCS:
        return None
    stored = struct.unpack_from("<I", frame, len(frame) - FCS)[0]
    if (zlib.crc32(frame[:-FCS]) & 0xFFFFFFFF) != stored:
        return None
    fc = struct.unpack_from("<H", frame, 0)[0]
    if fc & 3:
        return None
    ftype = (fc >> 2) & 3
    subtype = (fc >> 4) & 0xF
    seq = struct.unpack_from("<H", frame, 22)[0] >> 4
    return {
        "type": ftype,
        "subtype": subtype,
        "dst": frame[4:10],
        "src": frame[10:16],
        "bssid": frame[16:22],
        "seq": seq,
        "body": frame[HDR:-FCS],
    }


def capability_body(ssid, channel, secure):
    body = struct.pack("<QHH", 0, 100, 0x0411)
    body += ie(0, ssid)
    body += ie(1, RATES)
    body += ie(3, bytes([channel]))
    if secure:
        body += ie(48, b"")
    return body


def association_body(ssid, channel, secure):
    body = struct.pack("<HHH", 0x0411, 0, 1)
    body += ie(0, ssid)
    body += ie(1, RATES)
    body += ie(3, bytes([channel]))
    if secure:
        body += ie(48, b"")
    return body


def handle(frame):
    f = parse(frame)
    if not f:
        return None
    if f["type"] == 0:
        if f["subtype"] == 4:  # probe request
            ssid = find_ie(f["body"], 0) or b""
            name = ssid.decode("utf-8", "replace")
            ap = AP_BY_SSID.get(name) or APS[0]
            return build(
                0,
                5,
                f["src"],
                ap[1],
                ap[1],
                f["seq"],
                capability_body(ap[0], ap[2], ap[3]),
            )
        if f["subtype"] == 0x0B:  # authentication
            bssid = f["bssid"]
            if bssid == BROADCAST:
                bssid = HOST_MAC
            return build(
                0,
                0x0B,
                f["src"],
                bssid,
                bssid,
                f["seq"],
                struct.pack("<HHH", 0, 2, 0),
            )
        if f["subtype"] == 0:  # association request
            bssid = f["bssid"]
            if bssid == BROADCAST:
                bssid = HOST_MAC
            return build(
                0,
                1,
                f["src"],
                bssid,
                bssid,
                f["seq"],
                association_body("Spiral-Lab", 1, True),
            )
        if f["subtype"] == 0x0C:  # deauthentication
            bssid = f["bssid"]
            if bssid == BROADCAST:
                bssid = HOST_MAC
            return build(
                0,
                0x0C,
                f["src"],
                bssid,
                bssid,
                f["seq"],
                struct.pack("<H", 3),
            )
        return None
    if f["type"] == 2:
        # Echo the LLC/SNAP payload back with the addresses reversed; this is
        # enough for the guest to verify a complete data-frame round trip.
        return build(
            2,
            0,
            f["src"],
            f["bssid"] if f["bssid"] != BROADCAST else HOST_MAC,
            f["bssid"] if f["bssid"] != BROADCAST else HOST_MAC,
            f["seq"],
            f["body"],
        )
    return None


def main():
    path = sys.argv[1] if len(sys.argv) > 1 else "/tmp/spiral-wifi.shm"
    signal.signal(signal.SIGTERM, stopping)
    signal.signal(signal.SIGINT, stopping)
    with open(path, "a+b") as f:
        f.truncate(SIZE)
        f.flush()
        mm = mmap.mmap(f.fileno(), SIZE, access=mmap.ACCESS_WRITE)
        mm[:] = b"\x00" * SIZE
        struct.pack_into("<I", mm, OFF_MAGIC, MAGIC)
        struct.pack_into("<I", mm, OFF_VERSION, VERSION)
        struct.pack_into("<I", mm, OFF_HOST_SEQ, 0)
        struct.pack_into("<I", mm, OFF_GUEST_SEQ, 0)
        struct.pack_into("<H", mm, OFF_TX_LEN, 0)
        struct.pack_into("<H", mm, OFF_RX_LEN, 0)
        mm[OFF_READY] = 0xA5
        mm[OFF_RADIO] = 0x11
        mm[OFF_HOST_MAC:OFF_HOST_MAC + 6] = HOST_MAC
        mm[OFF_CHANNEL] = 1
        mm.flush()
        print("wifi-peer: ready", flush=True)
        last = 0
        while not stop:
            seq = struct.unpack_from("<I", mm, OFF_GUEST_SEQ)[0]
            if seq != last:
                n = struct.unpack_from("<H", mm, OFF_TX_LEN)[0]
                if HDR + FCS <= n <= FRAME_MAX:
                    frame = mm[OFF_TX:OFF_TX + n]
                    reply = handle(frame)
                    if reply is None:
                        reply = b""
                    if len(reply) > FRAME_MAX:
                        reply = b""
                    mm[OFF_RX:OFF_RX + len(reply)] = reply
                    mm[OFF_RX_LEN:OFF_RX_LEN + 2] = struct.pack("<H", len(reply))
                    struct.pack_into("<I", mm, OFF_HOST_SEQ, seq)
                    mm.flush()
                last = seq
            time.sleep(0.001)
        mm.close()


if __name__ == "__main__":
    main()
