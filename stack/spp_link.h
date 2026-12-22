#pragma once

// Wraps and unwraps Space Packets the way the PVDX flight OS does
// (fsw/PVDXosV2/src/tasks/cfdp/radio_routing.c spp_wrap, and uhf_radio_task.c on receive):
// PVN 0, unsegmented, one sequence count per APID, and the 14-octet secondary header
// (timestamp, boot timestamp or uplink password, callsign) on every packet.

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "space_packet.h"

namespace stack {

struct ReceivedPacket {
    uint16_t apid = 0;
    uint32_t timestamp = 0;     // From the secondary header, 0 without one
    uint32_t bootTimestamp = 0; // From a telemetry packet's secondary header, else 0
    std::vector<uint8_t> data; // User data field, after the secondary header
};

class SppLink {
public:
    struct Config {
        PacketType ourType;                 // TELECOMMAND from the ground, TELEMETRY from the satellite
        std::array<uint8_t, 6> ourCallsign; // Sent in our secondary header
        PacketType peerType;                // Packet type we accept
        std::array<uint8_t, 6> peerCallsign; // Callsign we accept in a peer's secondary header
        bool requireSecondaryHeader;        // Drop packets without one
        // Sent in octets 4-7 of our secondary header when we send telecommands (the ground), and required there in the
        // telecommands we accept (the satellite, as uhf_radio_task.c does)
        std::array<uint8_t, 4> uplinkPassword;
    };

    explicit SppLink(const Config& config);

    // Builds one packet. Throws std::length_error if data is empty or over 65522 octets.
    std::vector<uint8_t> wrap(uint16_t apid, const uint8_t* data, size_t length);

    // Parses and checks one packet. On failure returns nothing and sets why.
    std::optional<ReceivedPacket> unwrap(const uint8_t* bytes, size_t length, std::string* why) const;

private:
    uint32_t passwordWord() const; // uplinkPassword as the big-endian u32 SpacePacketSecondaryHeader carries it in

    Config m_config;
    uint32_t m_bootTime;
    std::mutex m_mutex;
    std::map<uint16_t, uint16_t> m_sequenceCounts; // Next count per APID, 14 bits
};

} // namespace stack
