#!/usr/bin/env python3
"""Loopback test for pvdx_trx.py, no hardware: sends bursts in the PVDX format and
checks that the octets after each SFD come back unchanged.

    python3 test_pvdx_trx.py [--snr-db 20] [--freq-offset 2000]
"""
import argparse
import os
import socket
import subprocess
import sys
import time

TX_PORT, RX_PORT = 5100, 5101
PREAMBLE, SFD = b"\x55" * 8, bytes([0x90, 0x4E])

p = argparse.ArgumentParser()
p.add_argument("--snr-db", default="30")
p.add_argument("--freq-offset", default="0")
a = p.parse_args()

here = os.path.dirname(os.path.abspath(__file__))
radio = subprocess.Popen([sys.executable, os.path.join(here, "pvdx_trx.py"), "--loopback", "--tx-port", str(TX_PORT),
                          "--rx-port", str(RX_PORT), "--snr-db", a.snr_db, "--freq-offset", a.freq_offset])
rx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
rx.bind(("127.0.0.1", RX_PORT))
rx.settimeout(60)
tx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
time.sleep(3)  # GNU Radio import time

# Three bursts in one batch (an uplink turn), then one alone. 512 octets each, like an uplink, coded to 1024.
# Random, except for the 12 bits every randomized frame starts with: the access code includes them
sys.path.insert(0, here)
from pvdx_trx import derandomize, fec_encode_bits  # noqa: E402

FRAME_OCTETS = 512


def frame():
    """A random frame with a USLP header (TFVN 1100, SCID 1, its length), randomized and coded as the radio sends it:
    the access code includes the coded start of the frame, and the capture ends after the length in the header."""
    plain = bytearray(os.urandom(FRAME_OCTETS))
    plain[0], plain[1] = 0xC0, plain[1] & 0x0F
    plain[4], plain[5] = (FRAME_OCTETS - 1) >> 8, (FRAME_OCTETS - 1) & 0xFF
    pl = derandomize(bytes(plain))  # The randomizer is its own inverse
    bits = fec_encode_bits("".join(format(b, "08b") for b in pl) + "000")  # And the tail
    bits += "0" * (-len(bits) % 8)
    return bytes(int(bits[k:k + 8], 2) for k in range(0, len(bits), 8))

payloads = [frame() for _ in range(4)]
for i, pl in enumerate(payloads):
    tx.sendto(PREAMBLE + SFD + pl, ("127.0.0.1", TX_PORT))
    if i == 2:
        time.sleep(1)

captures = []
try:
    while True:
        captures.append(rx.recv(65536))
        rx.settimeout(5)  # Done once the radio has been quiet for 5 s
except socket.timeout:
    pass
radio.terminate()

ok = True
for i, pl in enumerate(payloads):
    best = min((sum(bin(x ^ y).count("1") for x, y in zip(pl, c[:len(pl)])) for c in captures), default=None)
    good = best == 0
    ok &= good
    print(f"burst {i}: {'PASS' if good else 'FAIL'} ({'no capture' if best is None else f'{best} bit errors'})")
print(f"{len(captures)} captures for {len(payloads)} bursts")
# Each capture ends at its frame's end (from the header's length), not after the whole --capture
from pvdx_trx import EARLY_MARGIN_BITS  # noqa: E402
longest = max((len(c) for c in captures), default=0)
early = 0 < longest <= (2 * (8 * FRAME_OCTETS + 3) + EARLY_MARGIN_BITS) // 8
ok &= early
print(f"captures end at the frame: {'PASS' if early else 'FAIL'} (longest {longest} octets)")
print("PVDX TRX LOOPBACK PASSED" if ok else "PVDX TRX LOOPBACK FAILED")
sys.exit(0 if ok else 1)
