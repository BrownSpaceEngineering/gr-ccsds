#pragma once

// The PVDX UHF burst format, as the AT86RF215 sends and receives it in RAW mode
// (fsw/PVDXosV2/src/tasks/uhf_radio/uhf_radio_task.c, UHF_PHY_CONFIG = AT86_MR_FSK):
//
//   preamble (0x55 octets) | SFD 90 4E | randomized USLP frame
//
// There is no PHY header and no hardware FCS. The frame is randomized with the CCSDS
// x^17 + x^14 + 1 sequence in software (ccsds_pseudorandomize on the satellite).
//
// Uplink: the satellite reads exactly 512 octets after the SFD, so an uplink frame must be
// at most 512 octets and is padded to 512 before randomizing.
// Downlink: the frame has its natural length. The receiver takes the octets after the SFD,
// derandomizes them, and reads the frame length from the USLP primary header.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace stack {

// Burst for the ground to send. extraPreamble adds 0x55 octets before the standard 8, to
// give the satellite radio time to re-arm between back-to-back bursts.
// Returns nothing (and sets why) if the frame is longer than 512 octets.
std::optional<std::vector<uint8_t>> encodeUplinkBurst(const uint8_t* frame, size_t length, size_t extraPreamble,
                                                      std::string* why);

// Burst as the satellite sends it (used by the simulated satellite in the offline test)
std::vector<uint8_t> encodeDownlinkBurst(const uint8_t* frame, size_t length);

// The octets after an SFD, as the radio captured them, back to one USLP frame.
// Returns nothing (and sets why) if they do not start with a USLP frame header or are
// shorter than the frame length in it.
std::optional<std::vector<uint8_t>> decodeAfterSfd(const uint8_t* octets, size_t length, std::string* why);

// The octets after the SFD in a burst built by the functions above
std::vector<uint8_t> octetsAfterSfd(const std::vector<uint8_t>& burst);

} // namespace stack
