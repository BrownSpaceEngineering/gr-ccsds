#pragma once

// The PVDX wire profile, copied from the flight OS (fsw/PVDXosV2), which is the source of
// truth. Each value names the flight file it comes from. Change a value here only when
// the flight file changes.

#include <array>
#include <cstddef>
#include <cstdint>

#include <common/data.h>

#include "space_packet.h"

namespace pvdx {

// ---- USLP: src/ccsds/ccsds.h, src/ccsds/uslp.h, src/ccsds/uslp.c ----
constexpr uint16_t SCID = 0x0001;            // CCSDS_SCID. The satellite drops frames with any other SCID
constexpr uint8_t USLP_TFVN = 0b1100;        // USLP_TFVN
constexpr uint8_t USLP_VC_FRAME_COUNT_LENGTH = 1; // uslp_mapp_request sets vc_frame_count_length = 1

// ---- Virtual channels: src/ccsds/radio_routing.h, src/tasks/cfdp/radio_routing.c ----
constexpr uint8_t VC_PEROVSKITE = 0; // perovskite readings, on request by uplink
constexpr uint8_t VC_IMAGE = 1;      // images, on request by uplink
constexpr uint8_t VC_TELEMETRY = 2;  // UHF telemetry beacon, without CFDP
constexpr uint8_t VC_CFDP_REPLY = 3; // CFDP ACK/NAK/FIN
constexpr uint8_t VC_UPLINK_CMD = 4; // uplinked commands, and CFDP's replies to them
constexpr uint8_t VC_PUSP = 5;       // PUSP directives, both ways
constexpr uint8_t VC_COUNT = 6;
// uplink_streams in radio_routing.c: the only VCs the satellite accepts from the ground
constexpr std::array<uint8_t, 3> SAT_ACCEPTED_UPLINK_VCS = {VC_CFDP_REPLY, VC_UPLINK_CMD, VC_PUSP};

// ---- SPP: src/ccsds/ccsds.h, src/ccsds/spp.h ----
constexpr uint16_t APID_CFDP = 0x02;
constexpr uint16_t APID_PUSP = 0x03;
constexpr uint16_t APID_TELEMETRY = 0x04;
constexpr uint16_t APID_IDLE = 0x7FF; // SPP_APID_IDLE_PACKET, reserved
constexpr size_t SPP_PRIMARY_HEADER_SIZE = 6;
constexpr size_t SPP_SECONDARY_HEADER_SIZE = SpacePacketSecondaryHeader::SIZE; // timestamp, boot timestamp, callsign

// ---- Radio payload: src/tasks/uhf_radio/uhf_radio_task.h ----
constexpr size_t RADIO_PAYLOAD_MAX_SIZE = 512; // Largest SPP user data field (one CFDP PDU)

// ---- Callsigns: the station callsign AC1VL (space padded) in all three, as in the flight code ----
// src/tasks/uhf_radio/uhf_radio_task.c:61, checked on every uplinked SPP secondary header
constexpr std::array<uint8_t, 6> GROUND_SPP_CALLSIGN = {'A', 'C', '1', 'V', 'L', ' '};
// src/tasks/cfdp/radio_routing.c:110, on every downlinked packet
constexpr std::array<uint8_t, 6> SAT_SPP_CALLSIGN = {'A', 'C', '1', 'V', 'L', ' '};
// src/tasks/cfdp/uplink_parse.h UPLINK_CALLSIGN, the first 6 octets of an uplink command file
constexpr std::array<uint8_t, 6> UPLINK_FILE_CALLSIGN = {'A', 'C', '1', 'V', 'L', ' '};

// ---- Uplink password: src/tasks/uhf_radio/uplink_password.h ----
// Octets 4-7 of every uplinked SPP secondary header (where a downlinked one has its boot timestamp); the satellite drops
// uplinked packets without it. The real one is in uplink_password_secret.h next to this file, gitignored: the same file
// as the flight one (#define UPLINK_PASSWORD {0x.., 0x.., 0x.., 0x..}). Without it, the flight default (public) is used.
// Run `make clean` after creating or deleting the file.
#if __has_include("uplink_password_secret.h")
    #include "uplink_password_secret.h"
#else
    #define UPLINK_PASSWORD {0x12, 0x34, 0x56, 0x78}
#endif
constexpr std::array<uint8_t, 4> UPLINK_PASSWORD_OCTETS = UPLINK_PASSWORD;

// ---- CFDP: src/tasks/cfdp/cfdp_pdu.h, cfdp_pdu.c, cfdp_task.h ----
constexpr uint32_t ENTITY_ID_SPACECRAFT = 0x50564485; // The comment there says ASCII "PVDX", which is 0x50564458
constexpr uint32_t ENTITY_ID_GROUND = 0x02;
constexpr uint8_t CFDP_ENTITY_ID_LENGTH = 4; // octet 3 of every flight PDU header is 0b0011x011
constexpr uint8_t CFDP_SEQ_NUM_LENGTH = 4;
constexpr uint16_t CFDP_SEGMENT_SIZE = 492;  // SEGMENT_SIZE: 16 header + 4 offset + 492 = 512 octets
constexpr size_t CFDP_MAX_SEGMENT_REQUESTS = 16; // CFDP_MAX_SEGMENT_REQUESTS, gaps per NAK

// ---- UHF physical layer: src/tasks/uhf_radio/uhf_radio_task.{c,h} (UHF_PHY_CONFIG = AT86_MR_FSK) ----
// AT86RF215 RAW mode: 2-GFSK, BT 0.5, h 0.5, 50 ksymbol/s, no FEC, no PHR, no hardware FCS.
// Modulation settings live in ../USLP/GNURadioFiles/pvdx_trx.py. The preamble and SFD are
// built by CCS_SL::ProcessFrame (../USLP).
// The satellite reads exactly this many octets after the SFD (UHF_RX_FRAME_LEN). Uplink
// frames must fit, and the ground pads every uplink burst to this length.
constexpr size_t UHF_UPLINK_RAW_LENGTH = 512;
// USLP overhead of one PVDX frame: primary header with a 1-octet frame count, 1-octet TFDF
// header, CRC-32 FECF (the same sum USLP::SendPacketInOwnFrame makes)
constexpr size_t USLP_PVDX_FRAME_OVERHEAD = PRIMARY_HEADER_LENGTH + SHORT_DATA_FIELD_HEADER_LENGTH + CRC32_DATA_LENGTH;
// Largest CFDP PDU the ground can uplink: 512 - 13 (USLP) - 20 (SPP headers) = 479
constexpr size_t UPLINK_MAX_CFDP_PDU = UHF_UPLINK_RAW_LENGTH - USLP_PVDX_FRAME_OVERHEAD - SPP_PRIMARY_HEADER_SIZE -
                                       SPP_SECONDARY_HEADER_SIZE;
// Ground segment size: 479 - 16 (header with 4-octet IDs) - 4 (offset) = 459
constexpr uint16_t GROUND_CFDP_SEGMENT_SIZE = static_cast<uint16_t>(UPLINK_MAX_CFDP_PDU - 16 - 4);

// ---- PUSP timing: src/tasks/uhf_radio/uhf_radio_task.h ----
constexpr unsigned PUSP_RETRY_MS = 2000;        // UHF_RETRY_MS is 1000. Longer here: pvdx_trx.py is deaf for ~0.6 s after each burst and the satellite waits UHF_TURNAROUND_MS (750) before replying
constexpr unsigned PUSP_MAX_RETRIES = 5;        // UHF_MAX_RETRIES
constexpr unsigned PUSP_LINK_TIMEOUT_MS = 30000; // UHF_LINK_TIMEOUT_MS
constexpr unsigned PUSP_TX_WINDOW_MS = 10000;   // UHF_TX_WINDOW_MS, longest satellite turn

} // namespace pvdx
