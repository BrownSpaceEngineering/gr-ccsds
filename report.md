# Report: CFDP, SPP, USLP and PUSP wired together for PVDX

## Summary

The ground stack now runs CFDP over SPP over USLP, with PUSP turn control, as one C++ program. The program sends its bursts to a GNU Radio flowgraph that drives one HackRF. The PVDX flight OS (`fsw/PVDXosV2`) is the source of truth for every wire format. The working flowgraphs in `USLP/GNURadioFiles/Files/` are the source of truth for the radio settings.

The CFDP C library stays in place. It needed six small wire fixes to interoperate with the flight code, and no rewrite.

Nothing ran against the real PVDX board or a HackRF, because no HackRF was attached to this machine. Every result below comes from software: the real flight parsers compiled on the host, an in-memory link, and a GNU Radio loopback.

## How to run

To run the ground station against the PVDX board:

1. Connect the HackRF.
2. Start the radio: `python3 USLP/GNURadioFiles/pvdx_trx.py`
3. In a second terminal, build the stack: `cd stack && make`
4. Run the ground station: `./bin/pvdx_ground --photos 1`

The ground program opens the link with PUSP and uplinks a command file with SET_UNIX_TIME and SEND_PHOTO 1. Then it waits for the downlinked image. Files and logs go to `ground_out/`. Run `./bin/pvdx_ground --help` (or any unknown option) to see every option.

To test without hardware:

1. Run `cd stack && make test`. This runs the flight-vector test and the offline runthrough.
2. Run `make radio-test`. This runs the GNU Radio loopback of `pvdx_trx.py`.

## Data path

| Step | Ground send path | Code |
|---|---|---|
| 1 | CFDP Class 2 sender or receiver makes a PDU | `cfdp/` (C, kept) |
| 2 | The PDU gets an SPP header with the 14-octet PVDX secondary header | `stack/spp_link.cpp`, `spp/` |
| 3 | The packet waits until PUSP gives the ground the turn | `stack/pusp.cpp`, `stack/endpoint.cpp` |
| 4 | USLP puts the packet in one variable-length frame (rule 0b111) | `USLP/` |
| 5 | The frame is padded to 512 octets, randomized, and given a preamble and SFD | `stack/phy.cpp` |
| 6 | The burst goes over UDP port 5000 to the flowgraph | `stack/radio_udp.cpp` |
| 7 | The flowgraph switches the HackRF to TX, sends, and returns to RX | `USLP/GNURadioFiles/pvdx_trx.py` |

The receive path is the same in reverse. The flowgraph sends the 1100 octets after each detected SFD to UDP port 5001. The stack derandomizes them and cuts the frame to the length in its USLP header.

## Files

### Created

| File | Purpose |
|---|---|
| `stack/pvdx_profile.h` | Every PVDX wire constant, each with the flight file it comes from |
| `stack/spp_link.{h,cpp}` | SPP wrap and unwrap: per-APID sequence counts, secondary header, callsign and type checks |
| `stack/cfdp_transport.{h,cpp}` | A `cfdp_transport_t` that connects one CFDP engine to the stack queues |
| `stack/pusp.{h,cpp}` | PUSP ground and satellite roles, copied from the flight `uhf_process.c` |
| `stack/uplink_file.{h,cpp}` | Builds and checks the uplink command file of `uplink_parse.h` |
| `stack/endpoint.{h,cpp}` | One endpoint: USLP, SPP, PUSP, and a CFDP sender and receiver thread |
| `stack/phy.{h,cpp}` | AT86RF215 RAW-mode burst format: pad to 512, randomize, preamble, SFD |
| `stack/radio_udp.{h,cpp}` | UDP link between the stack and `pvdx_trx.py` |
| `stack/link.{h,cpp}` | In-memory link for offline tests, using the same burst code |
| `stack/log.h` | Thread-safe event log with times |
| `stack/ground_main.cpp` | `pvdx_ground`, the ground runthrough against the real board |
| `stack/test/offline_runthrough.cpp` | Ground and simulated satellite over the in-memory link |
| `stack/test/test_flight_vectors.cpp` | Ground bytes through the real flight parsers, and flight bytes through the ground |
| `stack/test/flight_shim.{h,c}` | C layer over the flight code, because both CFDP headers define `cfdp_pdu_header_t` |
| `stack/test/flight_stubs/*` | Host stubs for FreeRTOS, logging, mutexes and the radio driver (8 headers and a README) |
| `stack/Makefile` | Builds the three programs, the flight objects, and runs the tests |
| `stack/.gitignore` | Ignores `build/`, `bin/` and `ground_out/` |
| `USLP/GNURadioFiles/pvdx_trx.py` | GNU Radio script for one HackRF, switched between RX and TX |
| `USLP/GNURadioFiles/test_pvdx_trx.py` | Loopback test for `pvdx_trx.py` with no hardware |
| `USLP/src/common/src/main.cpp` | The USLP demo `main()`, moved out of `uslp.cpp` |
| `report.md` | This report |

### Changed: CFDP (`cfdp/`)

| File | Change |
|---|---|
| `include/cfdp.h` | PDU type enum swapped to the standard (directive 0, file data 1). Added `cfdp_checksum_modular_at()` |
| `include/cfdp_class2.h` | Limits can be set with `-D`. Finished struct has fault location fields. TLV constants. Layout comments fixed |
| `src/cfdp_pdu.c` | Metadata closure flag moved from bit 7 to bit 6 |
| `src/cfdp_class2_pdu.c` | ACK subtype is 4 bits (3-0). Finished carries the TLVs the flight requires |
| `src/cfdp_class2_receiver.c` | Reply headers keep the transaction source as source. Finished sends the fault entity ID |
| `src/cfdp_class2_sender.c` | Accepts replies with the standard IDs. Checksum uses file offsets |
| `src/cfdp_sender.c` | Checksum uses file offsets |
| `src/cfdp_checksum.c` | New offset-aware checksum function |
| `test/test_pdu.c` | New tests for wire bit positions, Finished TLVs, and odd-length checksum chunks |

### Changed: SPP (`spp/`)

| File | Change |
|---|---|
| `src/space_packet.{h,cpp}` | 14-octet PVDX secondary header. The data length is computed, and the parser no longer reads the secondary header octets twice |
| `src/binary_reader.{h,cpp}`, `src/binary_writer.{h,cpp}` | Deleted. `BinaryReader` and `BinaryWriter` moved into `space_packet.{h,cpp}`, with 32-bit read and write and `remaining()` |
| `test/test_spp.cpp` | Round trip now has a 14-octet secondary header. New length-error tests |
| `Makefile` | Builds `build/libspp.a` |

### Changed: USLP (`USLP/`)

| File | Change |
|---|---|
| `src/common/src/uslp.cpp` | Variable-length frames, `VCPRequest` returns `bool`, frame sink, history bounded, `main()` moved out, multiplexer lock fix |
| `src/common/src/uslpreceiving.cpp` | `ReceiveFrame()`, and rule 0b111 extraction (given straight to the packet sink) |
| `src/common/src/packing.cpp` | 1-octet data field header for rules 0b011 and up. Frame length read from the header |
| `src/common/include/common/uslp.h` | Hooks, runtime switches, `<functional>` include |
| `src/common/include/common/uslpstructs.h` | `Runtime` switches. `SDUType` qualified so that GCC 14+ compiles it |
| `src/common/include/common/data.h` | `VC_COUNT` is 6. New rule constants. `<condition_variable>` and `<chrono>` includes. UPID comment fixed |
| `src/common/src/tests.cpp` | A short loop fills VCs 3-5 in the temporal test configuration, and USLP is on the heap |
| `Makefile` | Builds `build/libuslp.a`. The demos link it with `main.cpp` |

### Generated or touched as a side effect

- The builds rewrote tracked build products: `USLP/bin/*`, `USLP/build/*.o` and `*.d`, and `cfdp/bin/test_*`. New untracked files are `USLP/build/libuslp.a`, `USLP/build/main.o` and `USLP/build/main.d`.
- The USLP demo runs rewrote the tracked `USLP/BitOutput.txt`, `USLP/PacketOutput.txt` and `USLP/TestOutput.txt`.
- `make clean` in `cfdp/` deleted the tracked `cfdp/bin/*.dSYM` folders. I restored them from git.
- I made a temporary git worktree in the scratchpad to test the original code, then removed it.
- Nothing in `fsw/PVDXosV2` changed. The stack build copies part of the flight `cfdp_pdu.c` into `stack/build/flight/` at build time.

## Verification

| Check | Result |
|---|---|
| `cfdp`: `make test` | Passed, with the new wire-bit and checksum tests |
| `cfdp`: `make loopback2 FILE=moby_dick.txt LOSS=10` | Passed after every CFDP change |
| `spp`: `make test` | Passed |
| `USLP`: `./bin/uslp`, 5 runs | 5 of 5 passed, 30 of 30 packets each time. The original code failed 3 of 5 |
| `stack`: `test_flight_vectors` | All passed. 7 ground PDU types and 2 flight frame types go through the real flight code |
| `stack`: `offline_runthrough` | Passed. 1.25 MB image identical, with and without loss |
| `stack`: lossy pass | 298 frames dropped, 140 corrupted, 19 NAKs, 306 retransmitted segments, image identical |
| `stack`: PUSP | One SYN opens the link. 0 CFDP frames sent without the turn. 0 uplink frames over 512 octets |
| `stack`: `make SAN=1` | Offline runthrough with loss passed with 0 AddressSanitizer and UBSan errors |
| `pvdx_trx.py --loopback` | 4 of 4 bursts with 0 bit errors, also with a 2 kHz offset |
| `pvdx_trx.py` noise | Clean at 18 dB SNR and above (noise over the full 2 MHz band). Bit slips at 15 dB |
| `pvdx_ground` with `pvdx_trx.py --loopback` | 18 of 18 SYN bursts made the round trip and decoded |
| HackRF and the PVDX board | Not run. No HackRF was attached |

AddressSanitizer does not find data races. ThreadSanitizer did not run.

## Mismatches fixed on the ground side

| Mismatch | Fix |
|---|---|
| CFDP PDU type bit was inverted | `cfdp.h` enum values |
| CFDP Metadata closure flag was bit 7, standard and flight use bit 6 | `cfdp_pdu.c` |
| CFDP ACK subtype was 2 bits at 3-2, standard and flight use 4 bits at 3-0 | `cfdp_class2_pdu.c` |
| CFDP receiver swapped the entity IDs in replies. The flight matches replies on the transaction source, so it dropped every ground ACK, NAK and Finished | `cfdp_class2_receiver.c`, `cfdp_class2_sender.c` |
| CFDP sender checksum was wrong for segments that are not a multiple of 4 octets | `cfdp_checksum_modular_at()` |
| The flight rejects a Finished PDU without a Filestore Response TLV | Ground sends `01 00`, plus a fault location for errors |
| A CFDP NAK held up to 64 gaps, flight takes 16 | `CFDP_MAX_NAK_GAPS=16` in the stack build |
| CFDP entity IDs were 1 octet in the tests, flight uses 4 | Stack configuration |
| CFDP timers were 5 s, a satellite turn can last 10 s | 20 s in the stack build |
| USLP used fixed 512-octet frames with rule 000. The flight rejects rules 000-010 | Variable-length mode, rule 0b111 |
| USLP SCID was 42, flight requires 0x0001 | Stack configuration |
| USLP had 3 VCs, PVDX uses 6 | `VC_COUNT` 6 |
| SPP secondary header was empty, flight sends and checks 14 octets | `space_packet.cpp` |
| SPP had no APIDs or sequence counts | `spp_link.cpp` |
| The satellite reads exactly 512 octets after the SFD, and ground frames were up to 545 octets | Ground segments of 459, uplink frames padded to 512 |
| The flight sends empty file names in its Metadata | The ground writes into a set folder and makes up a name |

## Problems found in existing code

- The USLP multiplexer held a mutex during its 20 ms wait, so senders starved for seconds. This made the original demo fail 3 of 5 runs. Fixed in `uslp.cpp`.
- `AllFramesGenerationFunction` wrote past its 2048-entry history array. Fixed.
- USLP did not compile with GCC 16. Fixed with three includes and two qualified type names.
- When a secondary header was present, the SPP parser read too many data octets. Fixed.
- `CCS_SL::UndoPseudoRandomize` is declared, but its definition is commented out. The stack calls `PseudoRandomize` both ways, because the randomizer is its own inverse.
- The USLP constructor gives the packer the caller's configuration, not its own copy. The stack keeps the configuration alive for this reason. Not changed.
- In fixed-length mode, USLP removes trailing 0xE0 octets from a packet that spans frames (`uslpreceiving.cpp`). That corrupts binary data. The PVDX profile does not use this path. Not changed.
- `packPrimaryHeader` is only right for a 1-octet VC frame count. PVDX uses 1 octet. Not changed.
- `m_running` in USLP is a plain `bool` that several threads read. Not changed.

## Open items: decide or change in the flight code

1. Three callsigns disagree. The satellite checks `bsegnd` on uplinked packets, the uplink file uses `PVDXGS`, and the satellite sends the placeholder `BSEBSE`.
2. The satellite sets its clock from the timestamp in every uplinked SPP secondary header. The ground clock must be correct.
3. `ENTITY_ID_SPACECRAFT` is 0x50564485, but its comment says ASCII "PVDX", which is 0x50564458.
4. Flight `MAX_FILE_SIZE` is 4096, a placeholder. An uplink with UPDATE_DISPLAY is 8233 octets, so `pvdx_ground --display` warns about it.
5. The flight Finished parser needs a Filestore Response TLV that the standard makes optional. The flight comment on `cfdp_send_fin` says no TLVs are sent, but the code sends them.
6. The CSV numbers commands from 1. `uplink_parse.h` numbers them from 0 and has a TODO. The ground follows `uplink_parse.h`.
7. The CSV puts an SPP header inside the uplink format, and `uplink_parse.h` says there is none. The ground follows `uplink_parse.h`.
8. The flight sets the USLP source-or-destination flag to 1 on downlink. The standard says 0. No parser checks it.
9. The flight CFDP counts turns. The ground CFDP counts seconds (20 s). This can cause extra retransmissions on a slow link.
10. The flight runs one CFDP transaction at a time. The ground starts its receiver before the uplink, so this is fine for one image. Several images in one pass are not tested.
11. `gr-ccsds/pvdx` (README and `uplink.rs`) is out of date: 12 commands, other numbers and sizes, padding, no timestamp.
12. The receive flowgraph `GFSKrecieveside.grc` is tuned to 440 MHz. The flight and `pvdx_trx.py` use 437.765 MHz. If needed, change it with `--freq`.
13. The flight code changed during this work (commits `c0a356e` and `b8c74f7` on 2026-11-30). The new PUSP power bits and the power override range are now in the ground. Re-run `make test` after later flight changes.

## Not tested, and risks for the first radio test

- HackRF switching: `pvdx_trx.py` closes the RX flowgraph and opens a TX flowgraph for each batch. The switch time is not measured. A slow switch can miss the satellite's first reply. PUSP re-sends every second, five times. These re-sends are likely to cover a slow switch.
- Back-to-back uplink bursts carry 56 extra preamble octets (about 10 ms) to give the satellite radio time to re-arm. If frames are lost, change this with `--extra-preamble`.
- Demodulator sensitivity: the settings from `GFSKrecieveside.grc` slip at 15 dB SNR in loopback. A weak link can need other clock recovery settings.
- `pvdx_ground` does not receive S-band, so it always opens a UHF-only pass.
