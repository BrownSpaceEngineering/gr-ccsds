#include "spp_link.h"

#include <ctime>
#include <stdexcept>

#include "pvdx_profile.h"

namespace stack {

namespace {
uint32_t unixNow() {
    return static_cast<uint32_t>(std::time(nullptr));
}
} // namespace

SppLink::SppLink(const Config& config) : m_config(config), m_bootTime(unixNow()) {}

std::vector<uint8_t> SppLink::wrap(uint16_t apid, const uint8_t* data, size_t length) {
    if (data == nullptr || length == 0) {
        throw std::length_error("SPP user data must not be empty");
    }

    SpacePacket packet;
    packet.primary_header.packet_version_number = 0;
    packet.primary_header.packet_type = m_config.ourType;
    packet.primary_header.application_process_id = apid & 0x7FF;
    packet.primary_header.sequence_flag = 0b11; // Unsegmented

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        uint16_t& count = m_sequenceCounts[apid];
        packet.primary_header.packet_sequence = count;
        count = static_cast<uint16_t>((count + 1) & 0x3FFF);
    }

    // The satellite sets its clock from this timestamp on every uplinked packet
    // (fsw/PVDXosV2/src/tasks/uhf_radio/uhf_radio_task.c), so it must be the real time.
    SpacePacketSecondaryHeader secondary;
    secondary.timestamp = unixNow();
    // A telecommand carries the uplink password where telemetry has the boot timestamp (flight spp.h)
    secondary.boot_timestamp = m_config.ourType == TELECOMMAND ? passwordWord() : m_bootTime;
    secondary.callsign = m_config.ourCallsign;
    packet.secondary_header = secondary;

    packet.data.assign(data, data + length);
    return packet.to_bytes(); // Computes the data length field, throws if too long
}

std::optional<ReceivedPacket> SppLink::unwrap(const uint8_t* bytes, size_t length, std::string* why) const {
    auto fail = [why](const std::string& reason) -> std::optional<ReceivedPacket> {
        if (why) {
            *why = reason;
        }
        return std::nullopt;
    };

    if (bytes == nullptr || length < pvdx::SPP_PRIMARY_HEADER_SIZE) {
        return fail("packet shorter than the primary header");
    }

    std::vector<uint8_t> buffer(bytes, bytes + length);
    std::optional<SpacePacket> parsed;
    try {
        parsed.emplace(buffer);
    } catch (const std::exception& e) {
        return fail(std::string("malformed space packet: ") + e.what());
    }

    const SpacePacketPrimaryHeader& header = parsed->primary_header;
    if (header.packet_version_number != 0) {
        return fail("packet version " + std::to_string(header.packet_version_number) + " is not 0");
    }
    if (header.packet_type != m_config.peerType) {
        return fail("unexpected packet type");
    }
    if (header.sequence_flag != 0b11) {
        return fail("segmented packets are not supported");
    }
    if (header.application_process_id == pvdx::APID_IDLE) {
        return fail("idle packet");
    }
    if (!parsed->secondary_header && m_config.requireSecondaryHeader) {
        return fail("no secondary header");
    }
    if (parsed->secondary_header && parsed->secondary_header->callsign != m_config.peerCallsign) {
        return fail("callsign does not match the peer");
    }
    if (parsed->secondary_header && header.packet_type == TELECOMMAND &&
        parsed->secondary_header->boot_timestamp != passwordWord()) {
        return fail("wrong uplink password");
    }
    if (parsed->data.empty()) {
        return fail("empty user data field");
    }

    ReceivedPacket out;
    out.apid = header.application_process_id;
    if (parsed->secondary_header) {
        out.timestamp = parsed->secondary_header->timestamp;
        out.bootTimestamp = header.packet_type == TELEMETRY ? parsed->secondary_header->boot_timestamp : 0;
    }
    out.data = std::move(parsed->data);
    return out;
}

uint32_t SppLink::passwordWord() const {
    const auto& p = m_config.uplinkPassword;
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) | (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

} // namespace stack
