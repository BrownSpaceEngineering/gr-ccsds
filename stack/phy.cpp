#include "phy.h"

#include <algorithm>

#include <common/ccs_sl.h>

#include "pvdx_profile.h"

namespace stack {

namespace {

// ProcessFrame lays down the AT86RF215 sync header (8 x 0x55, SFD 90 4E) and randomizes the
// frame. With the default configuration (LONG randomizer, no coding) it keeps no state.
CCS_SL& ccs() {
    static CCS_SL instance{CCS_SLConfig{}};
    return instance;
}

template <size_t Capacity>
std::vector<uint8_t> burstOf(const BitBuffer<Capacity>& psdu, size_t extraPreamble) {
    auto ppdu = ccs().ProcessFrame(psdu);
    std::vector<uint8_t> burst(extraPreamble, FSK_PREAMBLE_BYTE);
    burst.insert(burst.end(), ppdu.data.begin(), ppdu.data.begin() + static_cast<long>(ppdu.length));
    return burst;
}

} // namespace

std::optional<std::vector<uint8_t>> encodeUplinkBurst(const uint8_t* frame, size_t length, size_t extraPreamble,
                                                      std::string* why) {
    if (frame == nullptr || length == 0 || length > pvdx::UHF_UPLINK_RAW_LENGTH) {
        if (why) {
            *why = "uplink frame of " + std::to_string(length) + " octets does not fit the satellite's " +
                   std::to_string(pvdx::UHF_UPLINK_RAW_LENGTH) + "-octet raw receive length";
        }
        return std::nullopt;
    }
    // Pad first, then randomize the whole 512 octets: the satellite derandomizes all of
    // them starting at the frame, and ignores the octets past the frame length
    BitBuffer<pvdx::UHF_UPLINK_RAW_LENGTH> psdu;
    psdu.fill(0, 0x00, pvdx::UHF_UPLINK_RAW_LENGTH);
    std::copy(frame, frame + length, psdu.data.begin());
    return burstOf(psdu, extraPreamble);
}

std::vector<uint8_t> encodeDownlinkBurst(const uint8_t* frame, size_t length) {
    return burstOf(BitBuffer<MAX_TRANSFER_FRAME_LENGTH>(frame, length), 0);
}

std::optional<std::vector<uint8_t>> decodeAfterSfd(const uint8_t* octets, size_t length, std::string* why) {
    auto fail = [why](const std::string& reason) -> std::optional<std::vector<uint8_t>> {
        if (why) {
            *why = reason;
        }
        return std::nullopt;
    };
    if (octets == nullptr || length < 7) {
        return fail("fewer than 7 octets after the SFD");
    }
    std::vector<uint8_t> data(octets, octets + length);
    // The additive randomizer is its own inverse (ccsds_undo_pseudorandomize does the same).
    // CCS_SL::UndoPseudoRandomize is declared but its definition is commented out.
    ccs().PseudoRandomize(data.data(), data.size());
    if ((data[0] >> 4) != pvdx::USLP_TFVN) {
        return fail("no USLP frame after the SFD (false sync or bit errors)");
    }
    const size_t frameLength = ((static_cast<size_t>(data[4]) << 8) | data[5]) + 1;
    if (frameLength > data.size()) {
        return fail("frame length " + std::to_string(frameLength) + " is longer than the " +
                    std::to_string(data.size()) + " octets captured");
    }
    data.resize(frameLength);
    return data;
}

std::vector<uint8_t> octetsAfterSfd(const std::vector<uint8_t>& burst) {
    // Skip the 0x55 preamble, then the 2-octet SFD (its first octet, 0x90, ends the preamble)
    auto it = std::find_if(burst.begin(), burst.end(), [](uint8_t b) { return b != FSK_PREAMBLE_BYTE; });
    if (burst.end() - it < FSK_SFD_LENGTH) {
        return {};
    }
    return std::vector<uint8_t>(it + FSK_SFD_LENGTH, burst.end());
}

} // namespace stack
