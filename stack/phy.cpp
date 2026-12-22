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

// ---- FEC: the AT86RF215's coded RAW mode (FSKC2.FECS = NRNSC, FSKC4.CSFD0 = coded RAW, no interleaving) ----
//
// IEEE 802.15.4g's non-recursive non-systematic rate-1/2, K = 4 code: for each input bit the outputs of
// 1 + D^2 + D^3, then of 1 + D + D^2 + D^3, both inverted, then FEC_TAIL_BITS zero bits that return the encoder to
// state 0. Confirmed on beacons recorded from the flatsat (every decoded frame derandomized to a USLP frame with the
// station's callsign); the other three orders and inversions decode to noise.
constexpr unsigned FEC_STATES = 8;
constexpr unsigned FEC_TAIL_BITS = 3;
constexpr unsigned FEC_G0 = 0b1101; // Bit k is the coefficient of D^k
constexpr unsigned FEC_G1 = 0b1111;

unsigned parity(unsigned x) {
    return static_cast<unsigned>(__builtin_popcount(x) & 1);
}

// The two coded bits for input bit u in state (bit 0 the previous input, bit 2 the oldest)
unsigned fecOutputs(unsigned state, unsigned u) {
    const unsigned w = u | (state << 1);
    return ((parity(FEC_G0 & w) ^ 1u) << 1) | (parity(FEC_G1 & w) ^ 1u);
}

unsigned fecNext(unsigned state, unsigned u) {
    return ((state << 1) | u) & (FEC_STATES - 1);
}

bool bitAt(const std::vector<uint8_t>& octets, size_t i) {
    return (octets[i / 8] >> (7 - i % 8)) & 1u; // Octets go on the air MSB first (stack radio_udp.h)
}

void setBit(std::vector<uint8_t>& octets, size_t i) {
    octets[i / 8] |= static_cast<uint8_t>(0x80u >> (i % 8));
}

} // namespace

std::vector<uint8_t> fecEncode(const std::vector<uint8_t>& info) {
    const size_t inBits = info.size() * 8 + FEC_TAIL_BITS;
    std::vector<uint8_t> out((2 * inBits + 7) / 8, 0);
    unsigned state = 0;
    for (size_t i = 0; i < inBits; i++) {
        const unsigned u = i < info.size() * 8 ? bitAt(info, i) : 0u;
        const unsigned pair = fecOutputs(state, u);
        if (pair & 2u) {
            setBit(out, 2 * i);
        }
        if (pair & 1u) {
            setBit(out, 2 * i + 1);
        }
        state = fecNext(state, u);
    }
    return out;
}

std::vector<uint8_t> fecDecode(const uint8_t* coded, size_t length) {
    // Hard-decision Viterbi from state 0, ending in the best state (a capture is cut off, not terminated)
    const std::vector<uint8_t> in(coded, coded + length);
    const size_t steps = length * 8 / 2;
    constexpr uint32_t UNREACHABLE = 1u << 30;
    std::vector<uint8_t> decisions(steps * FEC_STATES); // Which predecessor (0 or 1) each state came from
    uint32_t metric[FEC_STATES];
    std::fill(std::begin(metric), std::end(metric), UNREACHABLE);
    metric[0] = 0;
    for (size_t k = 0; k < steps; k++) {
        const unsigned received = (static_cast<unsigned>(bitAt(in, 2 * k)) << 1) | bitAt(in, 2 * k + 1);
        uint32_t next[FEC_STATES];
        for (unsigned ns = 0; ns < FEC_STATES; ns++) {
            const unsigned u = ns & 1u;
            uint32_t best = UNREACHABLE * 2;
            for (unsigned c = 0; c < 2; c++) {
                const unsigned ps = (ns >> 1) | (c << 2); // The predecessor whose oldest bit was c
                const uint32_t m = metric[ps] + static_cast<uint32_t>(__builtin_popcount(fecOutputs(ps, u) ^ received));
                if (m < best) {
                    best = m;
                    decisions[k * FEC_STATES + ns] = static_cast<uint8_t>(c);
                }
            }
            next[ns] = best;
        }
        const uint32_t low = *std::min_element(std::begin(next), std::end(next));
        for (unsigned ns = 0; ns < FEC_STATES; ns++) {
            metric[ns] = std::min(next[ns] - low, UNREACHABLE);
        }
    }
    unsigned state = static_cast<unsigned>(std::min_element(std::begin(metric), std::end(metric)) - std::begin(metric));
    std::vector<uint8_t> out(steps / 8, 0);
    for (size_t k = steps; k-- > 0;) {
        if (k / 8 < out.size() && (state & 1u)) {
            setBit(out, k);
        }
        state = (state >> 1) | (static_cast<unsigned>(decisions[k * FEC_STATES + state]) << 2);
    }
    return out;
}

namespace {

template <size_t Capacity>
std::vector<uint8_t> burstOf(const BitBuffer<Capacity>& psdu, size_t extraPreamble) {
    auto ppdu = ccs().ProcessFrame(psdu);
    std::vector<uint8_t> burst(extraPreamble, FSK_PREAMBLE_BYTE);
    burst.insert(burst.end(), ppdu.data.begin(), ppdu.data.begin() + static_cast<long>(ppdu.length));
    // ProcessFrame gives the sync header and the randomized frame; the radio codes what follows the SFD
    const auto header = static_cast<long>(burst.size() - (ppdu.length - SHR_LENGTH));
    const std::vector<uint8_t> frame(burst.begin() + header, burst.end());
    burst.resize(static_cast<size_t>(header));
    const auto coded = fecEncode(frame);
    burst.insert(burst.end(), coded.begin(), coded.end());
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
    if (octets == nullptr || length < 2 * 7) {
        return fail("fewer than 7 coded octets after the SFD");
    }
    std::vector<uint8_t> data = fecDecode(octets, length);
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
