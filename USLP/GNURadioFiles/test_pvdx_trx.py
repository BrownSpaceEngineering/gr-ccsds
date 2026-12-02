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

# Three bursts in one batch (an uplink turn), then one alone. 512 octets each, like an uplink.
# Random, except for the 12 bits every randomized frame starts with: the access code includes them
sys.path.insert(0, here)
from pvdx_trx import HEADER_PREFIX  # noqa: E402

def frame():
    pl = bytearray(os.urandom(512))
    head = int(HEADER_PREFIX, 2) << 4
    pl[0], pl[1] = head >> 8, (head & 0xF0) | (pl[1] & 0x0F)
    return bytes(pl)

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
    best = min((sum(bin(x ^ y).count("1") for x, y in zip(pl, c[:512])) for c in captures), default=None)
    good = best == 0
    ok &= good
    print(f"burst {i}: {'PASS' if good else 'FAIL'} ({'no capture' if best is None else f'{best} bit errors'})")
print(f"{len(captures)} captures for {len(payloads)} bursts")
print("PVDX TRX LOOPBACK PASSED" if ok else "PVDX TRX LOOPBACK FAILED")
sys.exit(0 if ok else 1)
