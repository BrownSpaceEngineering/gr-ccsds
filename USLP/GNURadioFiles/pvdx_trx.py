#!/usr/bin/env python3
"""PVDX UHF radio for the ground stack: one HackRF, switched between RX and TX.

Radio settings come from the working flowgraphs in Files/ (2GFSK.grc for TX,
GFSKrecieveside.grc for RX): 2 MS/s, 50 ksym/s, h = 0.5, BT = 0.5, the same
filter, demodulator and HackRF gains.

UDP interface with gr-ccsds/stack (radio_udp.h):
  port 5000 in:  one datagram = one whole burst (preamble, SFD, frame), sent as is
  port 5001 out: one datagram = the octets after each detected preamble + SFD

The radio receives until bursts arrive, transmits them as one batch, then goes
back to receiving. --loopback runs the TX samples straight into the RX chain
with no hardware, to test modulation and framing.

Station ID: the radio sends --callsign (default AC1VL, the station's) in Morse
code (CW, a keyed carrier on the same frequency) when it starts, at least every
--id-interval seconds while it transmits, and when it stops (Ctrl-C). On the
HackRF it also refuses any burst whose frame doesn't carry that callsign (the
SPP secondary header's, stack/pvdx_profile.h), so another program sending to
the burst port can't put a different callsign on the air.
"""

import argparse
import gc
import math
import socket
import time

import numpy as np
import pmt
from gnuradio import blocks, channels, digital, gr
from gnuradio.filter import dc_blocker_cc, firdes, freq_xlating_fir_filter_ccc

SYMBOL_RATE = 50e3  # AT86RF215_FSK_SRATE_50
H = 0.5             # AT86RF215_MIDX_1


def randomized_header_prefix(tfvn=0b1100, scid=0x0001, nbits=12):
    """First bits of every randomized USLP frame: TFVN and the top of the SCID (stack/pvdx_profile.h), XORed with
    the start of the CCSDS x^17 + x^14 + 1 sequence (stack/phy.h)."""
    state, out = 0b11000111000111000, ""
    for c in (format(tfvn, "04b") + format(scid, "016b"))[:nbits]:
        x0 = state & 1
        out += str(int(c) ^ x0)
        state = (state >> 1) | ((x0 ^ ((state >> 14) & 1)) << 16)
    return out


# FEC (stack/phy.cpp fecEncode): the satellite's AT86RF215 codes everything after the SFD with IEEE 802.15.4g's NRNSC
# rate-1/2 K=4 code, outputs of 1 + D^2 + D^3 then 1 + D + D^2 + D^3, both inverted
FEC_G0, FEC_G1 = 0b1101, 0b1111


def fec_encode_bits(bits):
    """Coded bits for input bits (a str of '0'/'1'), starting from state 0, without the tail."""
    state, out = 0, ""
    for c in bits:
        w = int(c) | (state << 1)
        out += str(1 - bin(FEC_G0 & w).count("1") % 2) + str(1 - bin(FEC_G1 & w).count("1") % 2)
        state = w & 7
    return out


def fec_unencode(coded):
    """The input octets of error-free coded octets (a burst the stack built): each input bit is its pair's second bit,
    inverted, XOR the three before it."""
    bits = "".join(format(b, "08b") for b in coded)
    state, out = 0, []
    for i in range(0, len(bits) - 1, 2):
        u = (1 - int(bits[i + 1])) ^ (bin(state & 7).count("1") % 2)
        out.append(u)
        state = (state << 1) | u
    whole = len(out) // 8 * 8
    return bytes(int("".join(map(str, out[k:k + 8])), 2) for k in range(0, whole, 8))


# SFD 0x7209 sent LSB first (90 4E), see stack/phy.h, then the 12 frame bits that never change, coded (24 bits). The preamble isn't
# used: from the flatsat it often arrives garbled (16 of its 63 bits wrong in a recording where the SFD and frame
# were clean), and a code that included its last 16 bits found 5 of 54 frames there instead of 47.
# 40 bits keep false syncs in noise rare (28 gave about one every 12 s at a 2-bit threshold).
HEADER_PREFIX = randomized_header_prefix()
CODED_PREFIX = fec_encode_bits(HEADER_PREFIX)
ACCESS_CODE = format(0x90, "08b") + format(0x4E, "08b") + CODED_PREFIX

STATION_CALLSIGN = "AC1VL"  # Every transmission identifies with it (stack/pvdx_profile.h has it space padded)
SFD_OCTETS = bytes([0x90, 0x4E])


def derandomize(data):
    """Undoes the CCSDS x^17 + x^14 + 1 randomizer (stack/phy.h) over a whole frame, first bit first."""
    state, out = 0b11000111000111000, bytearray()
    for byte in data:
        value = 0
        for bit in range(7, -1, -1):
            x0 = state & 1
            value |= (((byte >> bit) & 1) ^ x0) << bit
            state = (state >> 1) | ((x0 ^ ((state >> 14) & 1)) << 16)
        out.append(value)
    return bytes(out)


def carries_callsign(burst, callsign):
    """True if the frame after the burst's first SFD has `callsign` (6 octets, space padded) in it, as every packet
    from the ground stack does in its SPP secondary header."""
    sfd = burst.find(SFD_OCTETS)
    field = callsign.upper().ljust(6)[:6].encode()
    return sfd >= 0 and field in derandomize(fec_unencode(burst[sfd + len(SFD_OCTETS):]))


MORSE = {
    "A": ".-", "B": "-...", "C": "-.-.", "D": "-..", "E": ".", "F": "..-.", "G": "--.", "H": "....", "I": "..",
    "J": ".---", "K": "-.-", "L": ".-..", "M": "--", "N": "-.", "O": "---", "P": ".--.", "Q": "--.-", "R": ".-.",
    "S": "...", "T": "-", "U": "..-", "V": "...-", "W": ".--", "X": "-..-", "Y": "-.--", "Z": "--..",
    "0": "-----", "1": ".----", "2": "..---", "3": "...--", "4": "....-", "5": ".....", "6": "-....", "7": "--...",
    "8": "---..", "9": "----.", "/": "-..-.",
}


def morse_keying(text):
    """On/off keying in dot units: dot 1 on, dash 3 on, 1 off inside a letter, 3 between letters, 7 between words."""
    units = []
    for w, word in enumerate(text.upper().split()):
        if w:
            units += [0] * 4  # 3 after the letter + 4 = 7 between words
        for c, char in enumerate(word):
            if c:
                units += [0] * 2  # 1 after the element + 2 = 3 between letters
            for e, element in enumerate(MORSE[char]):
                if e:
                    units.append(0)
                units += [1] * (1 if element == "." else 3)
    return units


def cw_id(text, samp_rate, wpm):
    """The callsign in Morse as complex samples: a carrier at the center frequency, keyed with 5 ms ramps
    so the keying does not spread outside the channel. Starts and ends with 7 units of silence."""
    # The envelope is shaped at ENV_RATE and interpolated up: convolving at the TX rate (millions of samples against a
    # 5 ms window of tens of thousands of taps) takes hours
    env_rate = 20e3
    unit = int(round(1.2 / wpm * env_rate))  # PARIS timing: one dot lasts 1.2 / wpm seconds
    keying = np.repeat(np.array([0] * 7 + morse_keying(text) + [0] * 7, dtype=np.float32), unit)
    ramp = int(0.005 * env_rate)
    window = np.hanning(2 * ramp + 1).astype(np.float32)
    shaped = np.convolve(keying, window / window.sum(), mode="same")
    n = int(round(len(shaped) * samp_rate / env_rate))
    envelope = np.interp(np.arange(n) * (env_rate / samp_rate), np.arange(len(shaped)), shaped)
    return (0.9 * envelope).astype(np.complex64)


TIMING = False  # --timing: print wall-clock times of TX, RX restarts and SFDs, to line up with the ground's log


def tlog(what):
    if TIMING:
        print(f"T {time.time():.3f} {what}", flush=True)


def sensitivity(samp_rate):
    return 2 * math.pi * (H * SYMBOL_RATE / 2) / samp_rate


# A capture is sent as soon as it holds the whole coded frame, whose length is in the USLP primary header (octets 4-5,
# frame length - 1) once that is decoded, rather than after all of --capture: a short frame such as the satellite's
# SYN_ACK would otherwise wait 192 ms for 1200 coded octets, and the ground's reply would land after the satellite has
# given up on it (its SYN_RECV timeout is 1 s). If the header doesn't decode (bit errors), the whole --capture is sent.
HEADER_INFO_OCTETS = 7  # The USLP primary header up to the frame length
FEC_TAIL_BITS = 3
EARLY_MARGIN_BITS = 64  # Coded bits past the frame's end, for the ground's Viterbi decoder to settle


def coded_frame_bits(cap):
    """Coded bits of the whole frame a capture starts with, from its decoded header, or None if it doesn't decode."""
    if len(cap) < 2 * 8 * HEADER_INFO_OCTETS:
        return None
    bits = cap[:2 * 8 * HEADER_INFO_OCTETS]
    coded = bytes(int("".join(map(str, bits[k:k + 8])), 2) for k in range(0, len(bits), 8))
    head = derandomize(fec_unencode(coded))
    if len(head) < 6 or head[0] >> 4 != 0b1100:  # TFVN, stack/pvdx_profile.h
        return None
    length = ((head[4] << 8) | head[5]) + 1
    return 2 * (8 * length + FEC_TAIL_BITS) + EARLY_MARGIN_BITS


class Capture(list):
    """The bits of one capture in progress, and how many it needs (all of --capture until the header has decoded)."""

    def __init__(self, bits, want):
        super().__init__(bits)
        self.want = want
        self.sized = False

    def size(self):
        if not self.sized and len(self) >= 2 * 8 * HEADER_INFO_OCTETS:
            self.sized = True
            frame_bits = coded_frame_bits(self)
            if frame_bits is not None:
                self.want = min(self.want, frame_bits)


class SfdCapture(gr.sync_block):
    """After each "sfd" tag, collects up to `octets` octets (MSB first), or the whole frame if that's shorter, and sends
    them by UDP."""

    def __init__(self, octets, host, port, dump=None):
        gr.sync_block.__init__(self, "sfd_capture", in_sig=[np.uint8], out_sig=None)
        self.dump = dump  # File each capture is appended to as "<unix time> <hex>", or None
        self.nbits = octets * 8
        self.dest = (host, port)
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.active = []  # bit lists of captures in progress
        self.sent = 0
        self.first_after_start = False

    def send(self, bits):
        data = np.packbits(np.array(bits, dtype=np.uint8)).tobytes()
        self.sock.sendto(data, self.dest)
        self.sent += 1
        if self.dump is not None:
            self.dump.write(f"{time.time():.3f} {data.hex()}\n")
            self.dump.flush()

    def work(self, input_items, output_items):
        n = len(input_items[0])
        if self.first_after_start:
            self.first_after_start = False
            tlog("RX first samples")
        tags = self.get_tags_in_window(0, 0, n, pmt.intern("sfd"))
        for _ in tags:
            tlog("SFD")
        if not tags and not self.active:
            return n
        bits = input_items[0] & 1
        start = self.nitems_read(0)
        # Captures already running take bits from the start of this window
        cuts = [(0, cap) for cap in self.active]
        # The access code ends inside the frame, so each capture starts with the frame bits it already matched
        cuts += [(t.offset - start, Capture([int(b) for b in CODED_PREFIX], self.nbits)) for t in tags]
        self.active = []
        for index, cap in cuts:
            pos = index
            if not cap.sized:  # The header first, so the capture knows how long it needs to be
                header = bits[pos:pos + max(0, 2 * 8 * HEADER_INFO_OCTETS - len(cap))].tolist()
                cap.extend(header)
                pos += len(header)
                cap.size()
            cap.extend(bits[pos:pos + max(0, cap.want - len(cap))].tolist())
            if len(cap) >= cap.want:
                self.send(cap[:cap.want // 8 * 8])
            else:
                self.active.append(cap)
        return len(bits)

    def flush(self):
        """Sends partial captures, for example when RX stops to transmit."""
        for cap in self.active:
            if len(cap) >= 16 * 8:
                self.send(cap[: len(cap) // 8 * 8])
        self.active = []


def rx_chain(tb, source, samp_rate, capture, threshold):
    """GFSKrecieveside.grc: filter, decimate to 8 samples per symbol, demodulate, find the SFD."""
    # Tuned on a recording of the board's beacons through 40 dB (weak, centered on the HackRF's DC offset):
    # the 150 kHz filter, the DC offset and gain_mu 0.175 each broke decoding. With a 40 kHz filter, a DC
    # blocker and gain_mu 0.05, 40 of 40 captured beacons decoded with no bit errors.
    decim = int(round(samp_rate / (8 * SYMBOL_RATE)))
    xlate = freq_xlating_fir_filter_ccc(decim, firdes.low_pass(1, samp_rate, 40e3, 15e3), 0, samp_rate)
    dc_block = dc_blocker_cc(512, True)
    demod = digital.gfsk_demod(samples_per_symbol=8, sensitivity=sensitivity(samp_rate), gain_mu=0.05,
                               mu=0.5, omega_relative_limit=0.005, freq_error=0.0)
    tagger = digital.correlate_access_code_tag_bb(ACCESS_CODE, threshold, "sfd")
    tb.connect(source, xlate, dc_block, demod, tagger, capture)


def modulate(octets, samp_rate):
    """2GFSK.grc: GFSK modulator, 40 samples per symbol, BT 0.5. Returns complex samples."""
    tb = gr.top_block()
    src = blocks.vector_source_b(list(octets), False)
    mod = digital.gfsk_mod(samples_per_symbol=int(samp_rate / SYMBOL_RATE), sensitivity=sensitivity(samp_rate),
                           bt=0.5, verbose=False, log=False, do_unpack=True)
    sink = blocks.vector_sink_c()
    tb.connect(src, mod, sink)
    tb.run()
    return np.array(sink.data(), dtype=np.complex64)


def hackrf(kind, args):
    """osmosdr source or sink with the gains of the working flowgraphs."""
    import osmosdr
    dev = osmosdr.source(args=args.device) if kind == "rx" else osmosdr.sink(args=args.device)
    dev.set_sample_rate(args.tx_samp_rate if kind == "tx" else args.samp_rate)
    dev.set_center_freq(args.freq, 0)
    dev.set_freq_corr(args.ppm, 0)
    dev.set_antenna("", 0)
    dev.set_bandwidth(0, 0)
    if kind == "rx":
        dev.set_dc_offset_mode(0, 0)
        dev.set_iq_balance_mode(0, 0)
        dev.set_gain_mode(False, 0)
        dev.set_gain(args.rx_gain, 0)
        dev.set_if_gain(args.rx_if_gain, 0)
        dev.set_bb_gain(args.rx_bb_gain, 0)
    else:
        dev.set_gain(args.tx_gain, 0)
        dev.set_if_gain(args.tx_if_gain, 0)
        dev.set_bb_gain(args.tx_bb_gain, 0)
    return dev


class Radio:
    def __init__(self, args):
        self.args = args
        self.capture = SfdCapture(args.capture, args.stack_host, args.rx_port,
                                  open(args.capture_dump, "a") if args.capture_dump else None)
        self.rx_tb = None
        self.last_id = None  # time.monotonic() of the last CW ID
        self.rx_periods = 0  # --rx-record files written

    def id_samples(self, force=False):
        """CW ID samples if a callsign is set and an ID is due (or force), else no samples. None in loopback, which
        never reaches the air."""
        if not self.args.callsign or self.args.loopback:
            return np.zeros(0, np.complex64)
        if not force and self.last_id is not None and time.monotonic() - self.last_id < self.args.id_interval:
            return np.zeros(0, np.complex64)
        self.last_id = time.monotonic()
        return cw_id(self.args.callsign, self.args.tx_samp_rate, self.args.cw_wpm)

    def send_id(self):
        """Sends only the CW ID, for the start and the end of a session."""
        samples = self.id_samples(force=True)
        if len(samples):
            self.stop_rx()
            self.transmit(samples)
            print(f"pvdx_trx: sent CW ID {self.args.callsign}", flush=True)

    def start_rx(self):
        if self.args.loopback:
            return
        self.rx_tb = gr.top_block()
        source = hackrf("rx", self.args)
        rx_chain(self.rx_tb, source, self.args.samp_rate, self.capture, self.args.threshold)
        if self.args.rx_record:  # Each RX period to its own file, named after when it started
            path = f"{self.args.rx_record}_{self.rx_periods:04d}_{time.time():.3f}.c64"
            self.rx_tb.connect(source, blocks.file_sink(gr.sizeof_gr_complex, path))
            self.rx_periods += 1
        self.capture.first_after_start = True
        self.rx_tb.start()
        tlog("RX started")

    def stop_rx(self):
        if self.rx_tb is not None:
            self.rx_tb.stop()
            self.rx_tb.wait()
            self.rx_tb = None
            gc.collect()  # Releases the HackRF before the TX flowgraph opens it
        self.capture.flush()

    def modulate(self, bursts):
        # Two octets of 0x55 after the batch flush the modulator's Gaussian filter
        return modulate(b"".join(bursts) + b"\x55\x55", self.args.tx_samp_rate)

    def transmit(self, samples):
        if self.args.loopback:
            self.loopback(samples)
            return
        tail = np.zeros(int(0.02 * self.args.tx_samp_rate), dtype=np.complex64)  # Flushes the sink buffers
        tb = gr.top_block()
        tb.connect(blocks.vector_source_c(np.concatenate([samples, tail]), False), hackrf("tx", self.args))
        tb.run()
        del tb
        gc.collect()

    def loopback(self, samples):
        # Silence before the burst, and after it long enough for every capture to fill
        rate = self.args.samp_rate
        after = int((self.args.capture * 8 + 64) / SYMBOL_RATE * rate)
        iq = np.concatenate([np.zeros(int(0.002 * rate), np.complex64), samples, np.zeros(after, np.complex64)])
        tb = gr.top_block()
        noise = 10 ** (-self.args.snr_db / 20)
        channel = channels.channel_model(noise_voltage=noise, frequency_offset=self.args.freq_offset / rate)
        tb.connect(blocks.vector_source_c(iq, False), channel)
        rx_chain(tb, channel, rate, self.capture, self.args.threshold)
        tb.run()
        self.capture.flush()


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--freq", type=float, default=437.765e6, help="Hz (flight UHF_FREQ_HZ)")
    p.add_argument("--samp-rate", type=float, default=2e6)
    # gr-osmosdr sends 5 buffers of silence after each transmission and the HackRF can't receive until then: about
    # 330 ms at 2 MS/s, 80 ms at 8 MS/s. A faster TX rate gets back to RX sooner, before the satellite's reply
    p.add_argument("--tx-samp-rate", type=float, default=None, help="TX sample rate (default: --samp-rate)")
    p.add_argument("--device", default="", help='osmosdr device string, for example "hackrf=0"')
    p.add_argument("--ppm", type=float, default=0)
    # Lowest TX power for open-air tests: HackRF RF amplifier off (0, not 14) and TX VGA at 0 of 0-47 dB.
    # 2GFSK.grc used 10 (which turns the amplifier on) and 20.
    p.add_argument("--tx-gain", type=float, default=0, help="HackRF TX amplifier: 0 off, 14 on")
    p.add_argument("--tx-if-gain", type=float, default=0, help="HackRF TX VGA, 0-47 dB")
    p.add_argument("--tx-bb-gain", type=float, default=20)
    p.add_argument("--rx-gain", type=float, default=0, choices=[0],
                   help="must be 0: gr-osmosdr turns the HackRF's RF amp on at 14, and its input limit is -5 dBm")
    p.add_argument("--rx-if-gain", type=float, default=16)
    p.add_argument("--rx-bb-gain", type=float, default=20)
    p.add_argument("--tx-port", type=int, default=5000, help="bursts from the stack")
    p.add_argument("--rx-port", type=int, default=5001, help="captures to the stack")
    p.add_argument("--stack-host", default="127.0.0.1")
    p.add_argument("--capture", type=int, default=1200,
                   help="octets sent after each SFD: the coded longest downlink frame (stack link.h GROUND_CAPTURE_LENGTH)")
    p.add_argument("--threshold", type=int, default=2, help="access code bit errors allowed")
    p.add_argument("--hang-ms", type=float, default=50, help="wait this long for more bursts before TX")
    p.add_argument("--timing", action="store_true", help="print wall-clock times of TX, RX restarts and SFDs")
    p.add_argument("--loopback", action="store_true", help="no hardware: TX samples go into the RX chain")
    p.add_argument("--rx-record", default="", metavar="PREFIX",
                   help="debugging: save each RX period's samples (complex64, --samp-rate) to PREFIX_<n>_<unix time>.c64")
    p.add_argument("--capture-dump", default="", metavar="FILE",
                   help="debugging: append each capture sent to the stack to FILE as '<unix time> <hex>'")
    p.add_argument("--callsign", default=STATION_CALLSIGN,
                   help="station callsign: sent in Morse at start, end and every --id-interval, and required in every "
                        "burst's frame (default %(default)s)")
    p.add_argument("--id-interval", type=float, default=540, help="seconds between CW IDs while transmitting")
    p.add_argument("--cw-wpm", type=float, default=20, help="Morse speed, words per minute")
    p.add_argument("--snr-db", type=float, default=30, help="loopback noise")
    p.add_argument("--freq-offset", type=float, default=0, help="loopback frequency offset, Hz")
    args = p.parse_args()
    global TIMING
    TIMING = args.timing
    if args.tx_samp_rate is None or args.loopback:
        args.tx_samp_rate = args.samp_rate  # Loopback feeds the TX samples straight into the RX chain
    bad = [c for c in args.callsign.upper() if c not in MORSE and c != " "]
    if bad:
        p.error(f"--callsign: no Morse code for {''.join(bad)!r}")
    if not args.callsign.strip() and not args.loopback:
        p.error("--callsign can't be empty: every transmission must identify the station")

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind(("127.0.0.1", args.tx_port))
    radio = Radio(args)
    radio.send_id()
    radio.start_rx()
    print(f"pvdx_trx: {'loopback' if args.loopback else 'HackRF'} at {args.freq / 1e6:.3f} MHz, "
          f"bursts on UDP {args.tx_port}, captures to {args.stack_host}:{args.rx_port}", flush=True)
    print(f"pvdx_trx: station callsign {args.callsign.upper()}", flush=True)
    try:
        while True:
            sock.settimeout(None)
            bursts = [sock.recv(65536)]
            sock.settimeout(args.hang_ms / 1000)
            try:
                while True:
                    bursts.append(sock.recv(65536))
            except socket.timeout:
                pass
            if not args.loopback:  # Loopback never reaches the air, and its test bursts are random
                refused = [b for b in bursts if not carries_callsign(b, args.callsign)]
                if refused:
                    print(f"pvdx_trx: refused {len(refused)} burst(s) without callsign {args.callsign.upper()} in "
                          f"the frame; not transmitted", flush=True)
                    bursts = [b for b in bursts if carries_callsign(b, args.callsign)]
                if not bursts:
                    continue
            t0 = time.monotonic()
            # Before stopping RX: needs no radio. A due ID goes after the bursts, in the same transmission
            samples = np.concatenate([radio.modulate(bursts), radio.id_samples()])
            tlog(f"TX begin ({len(bursts)} bursts)")
            radio.stop_rx()
            radio.transmit(samples)
            tlog("TX done")
            radio.start_rx()
            print(f"pvdx_trx: sent {len(bursts)} bursts in {time.monotonic() - t0:.2f} s "
                  f"(captures so far: {radio.capture.sent})", flush=True)
    except KeyboardInterrupt:
        pass
    finally:
        radio.stop_rx()
        radio.send_id()


if __name__ == "__main__":
    main()
