#include "link.h"

#include <vector>

#include "log.h"
#include "phy.h"
#include "pusp.h"
#include "pvdx_profile.h"
#include "space_packet.h"

namespace stack {

Link::Link(Endpoint& ground, Endpoint& satellite, Options options)
    : m_ground(ground), m_satellite(satellite), m_options(options), m_rng(options.seed) {
    m_ground.connect([this](const uint8_t* f, size_t n) { carry(Side::Ground, f, n); });
    m_satellite.connect([this](const uint8_t* f, size_t n) { carry(Side::Satellite, f, n); });
}

void Link::setOptions(Options options) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_options = options;
    m_rng.seed(options.seed);
}

Link::Stats Link::stats() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_stats;
}

void Link::watch(Side from, const uint8_t* frame, size_t length) {
    // Frame layout from the flight uslp_serialize(): 7 fixed octets, the VC frame count,
    // a 1-octet TFDF header (rule 0b111), then one space packet, then the 4-octet FECF
    if (length < 8) {
        return;
    }
    const uint8_t vcid = static_cast<uint8_t>(((frame[2] & 0x07) << 3) | (frame[3] >> 5));
    if (vcid != pvdx::VC_PUSP) {
        if (m_holder != from) {
            m_stats.turnViolations++;
            Log::line("link", std::string("CFDP frame on VC ") + std::to_string(vcid) + " from the " +
                                  (from == Side::Ground ? "ground" : "satellite") + " without the turn");
        }
        return;
    }

    // The PUSP directive is the first octet of the space packet's user data
    const size_t dataStart = 7 + (frame[6] & 0x07) + 1;
    const size_t fecf = 4;
    if (length < dataStart + fecf) {
        return;
    }
    uint8_t directive;
    try {
        SpacePacket packet(std::vector<uint8_t>(frame + dataStart, frame + length - fecf));
        if (packet.data.empty()) {
            return;
        }
        directive = packet.data[0];
    } catch (const std::exception&) {
        return;
    }
    if (directive == PUSP_SRT && from == Side::Ground) {
        m_holder = Side::Ground;
    } else if (directive == PUSP_SWC) {
        m_holder = from == Side::Ground ? Side::Satellite : Side::Ground;
    } else if (directive == PUSP_SYN) {
        m_holder = Side::None; // The link restarts
    }
}

void Link::carry(Side from, const uint8_t* frame, size_t length) {
    // Build the burst exactly as on the air (phy.h), then take the octets after the SFD the
    // way each radio does: the satellite reads exactly 512 octets, the ground flowgraph
    // captures a fixed count (pvdx_trx.py), with noise after the burst ends.
    std::vector<uint8_t> burst;
    if (from == Side::Ground) {
        std::string why;
        auto uplink = encodeUplinkBurst(frame, length, 0, &why);
        if (!uplink) {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_stats.frames++;
            m_stats.oversize++;
            Log::line("link", "ground frame refused: " + why);
            return;
        }
        burst = std::move(*uplink);
    } else {
        burst = encodeDownlinkBurst(frame, length);
    }
    std::vector<uint8_t> air = octetsAfterSfd(burst);

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stats.frames++;
        watch(from, frame, length);

        std::uniform_real_distribution<double> chance(0.0, 1.0);
        if (chance(m_rng) < m_options.dropRate) {
            m_stats.dropped++;
            return;
        }
        if (from == Side::Ground) {
            // The satellite's radio decodes its fixed raw receive length: the coded octets of exactly that many
            air.resize(fecEncode(std::vector<uint8_t>(pvdx::UHF_UPLINK_RAW_LENGTH)).size());
        } else {
            std::uniform_int_distribution<int> noise(0, 255);
            while (air.size() < GROUND_CAPTURE_LENGTH) {
                air.push_back(static_cast<uint8_t>(noise(m_rng)));
            }
        }
    }

    std::string why;
    auto decoded = decodeAfterSfd(air.data(), air.size(), &why);
    if (!decoded) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stats.undecodable++;
        return;
    }
    {
        // Corruption flips a bit of the decoded frame: an error the FEC didn't correct (one flipped coded bit would be)
        std::lock_guard<std::mutex> lock(m_mutex);
        std::uniform_real_distribution<double> chance(0.0, 1.0);
        if (chance(m_rng) < m_options.corruptRate && !decoded->empty()) {
            std::uniform_int_distribution<size_t> bit(0, decoded->size() * 8 - 1);
            size_t b = bit(m_rng);
            (*decoded)[b / 8] ^= static_cast<uint8_t>(1u << (b % 8));
            m_stats.corrupted++;
        }
    }
    Endpoint& to = from == Side::Ground ? m_satellite : m_ground;
    to.receiveFrame(decoded->data(), decoded->size());
}

} // namespace stack
