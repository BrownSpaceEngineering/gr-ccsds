#pragma once

// An in-memory duplex link between the ground and the simulated satellite, for testing the
// stack without RF hardware. The real link is RadioUdpLink and the GNU Radio flowgraph.
//
// Each frame becomes a burst exactly as on the air (phy.h: preamble, SFD, randomized frame,
// uplink padded to 512 octets). It can be dropped or have one bit flipped. The far end
// takes the octets after the SFD the way its radio does and decodes them.
//
// The link also watches PUSP on the wire. It tracks which side holds the turn (SRT gives it
// to the ground, SWC hands it to the other side) and counts every CFDP frame sent by the
// side that does not hold it. On a half-duplex radio such a frame could not be heard.

#include <cstdint>
#include <mutex>
#include <random>
#include <string>

#include "endpoint.h"

namespace stack {

class Link {
public:
    struct Options {
        double dropRate = 0.0;    // Chance that a frame is lost
        double corruptRate = 0.0; // Chance that one bit of a frame is flipped (the FECF then fails)
        uint32_t seed = 1;
    };

    struct Stats {
        unsigned frames = 0;
        unsigned dropped = 0;
        unsigned corrupted = 0;
        unsigned turnViolations = 0; // CFDP frames sent by the side without the turn
        unsigned oversize = 0;       // Ground frames over the 512-octet uplink length
        unsigned undecodable = 0;    // Bursts whose capture did not decode to a frame
    };

    // Octets the ground flowgraph captures after each SFD (pvdx_trx.py --capture): the coded octets of the longest
    // downlink frame, which are twice its length plus a tail
    static constexpr size_t GROUND_CAPTURE_LENGTH = 1200;

    Link(Endpoint& ground, Endpoint& satellite, Options options);

    void setOptions(Options options);
    Stats stats() const;

private:
    enum class Side { None, Ground, Satellite }; // None: no side holds the turn

    void carry(Side from, const uint8_t* frame, size_t length);
    void watch(Side from, const uint8_t* frame, size_t length); // Caller holds m_mutex

    Endpoint& m_ground;
    Endpoint& m_satellite;

    mutable std::mutex m_mutex;
    Options m_options;
    std::mt19937 m_rng;
    Side m_holder = Side::None; // Which side holds the PUSP turn
    Stats m_stats;
};

} // namespace stack
