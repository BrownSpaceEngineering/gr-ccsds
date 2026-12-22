#include "uplink_file.h"

#include <algorithm>
#include <stdexcept>

#include "pvdx_profile.h"
#include "space_packet.h" // BinaryReader, BinaryWriter

namespace stack {

namespace {

// fsw/PVDXosV2/src/globals.h NUM_DEVICES, and telemetry/telemetry.h TEL_ADCS_OPMODE_COUNT
constexpr uint16_t FLIGHT_NUM_DEVICES = 12;
constexpr uint16_t FLIGHT_ADCS_OPMODE_COUNT = 2;
// src/states.h NUM_POWER_OVERRIDES (AUTO, FORCE_LOW, FORCE_HIGH), checked since flight commit c0a356e
constexpr uint16_t FLIGHT_NUM_POWER_OVERRIDES = 3;
// cfdp/uplink_parse.h: SET_ADCS_CONFIG's apply and coil_config bits, ADCS_OVERRIDE's kinds and longest time
constexpr uint8_t FLIGHT_ADCS_CONFIG_APPLY_MASK = 0x07;
constexpr uint8_t FLIGHT_ADCS_COIL_CONFIG_MASK = 0x3F;
constexpr uint8_t FLIGHT_ADCS_OVERRIDE_CANCEL = 0;
constexpr uint8_t FLIGHT_ADCS_OVERRIDE_KIND_COUNT = 3;
constexpr uint16_t FLIGHT_ADCS_OVERRIDE_MAX_MINUTES = 1440;

// Big-endian helpers of the SPP library (../spp/src/space_packet.h)
void put16(std::vector<uint8_t>& out, uint16_t v) {
    BinaryWriter(out).write_u16(v);
}

void put32(std::vector<uint8_t>& out, uint32_t v) {
    BinaryWriter(out).write_u32(v);
}

uint16_t first16(const std::vector<uint8_t>& data) {
    return BinaryReader(data).read_u16();
}

} // namespace

uint32_t uplinkCommandDataSize(UplinkCmd type) {
    switch (type) {
        case UplinkCmd::ENABLE_DISABLE_DEVICE: return 3;
        case UplinkCmd::UPDATE_DISPLAY: return UPLINK_DISPLAY_BITMAP_SIZE;
        case UplinkCmd::TAKE_IV_CURVE: return 4;
        case UplinkCmd::SEND_IV_CURVE: return 1;
        case UplinkCmd::TRANSMIT_ON_OFF: return 1;
        case UplinkCmd::REBOOT: return 1;
        case UplinkCmd::TAKE_PHOTO: return 4;
        case UplinkCmd::SEND_PHOTO: return 4;
        case UplinkCmd::SET_KEPLER_COEFF: return 4 * 6;
        case UplinkCmd::SET_UNIX_TIME: return 4;
        case UplinkCmd::SET_ADCS_OP_MODE: return 2;
        case UplinkCmd::ADCS_UPDATE_PARAMS: return UPLINK_ADCS_PARAMETERS_SIZE;
        case UplinkCmd::SET_PWR_MODE: return 2;
        case UplinkCmd::SET_ADCS_CONFIG: return UPLINK_ADCS_CONFIG_SIZE;
        case UplinkCmd::ADCS_OVERRIDE: return UPLINK_ADCS_OVERRIDE_SIZE;
        case UplinkCmd::COUNT: break;
    }
    return 0;
}

const char* uplinkCommandName(UplinkCmd type) {
    switch (type) {
        case UplinkCmd::ENABLE_DISABLE_DEVICE: return "ENABLE_DISABLE_DEVICE";
        case UplinkCmd::UPDATE_DISPLAY: return "UPDATE_DISPLAY";
        case UplinkCmd::TAKE_IV_CURVE: return "TAKE_IV_CURVE";
        case UplinkCmd::SEND_IV_CURVE: return "SEND_IV_CURVE";
        case UplinkCmd::TRANSMIT_ON_OFF: return "TRANSMIT_ON_OFF";
        case UplinkCmd::REBOOT: return "REBOOT";
        case UplinkCmd::TAKE_PHOTO: return "TAKE_PHOTO";
        case UplinkCmd::SEND_PHOTO: return "SEND_PHOTO";
        case UplinkCmd::SET_KEPLER_COEFF: return "SET_KEPLER_COEFF";
        case UplinkCmd::SET_UNIX_TIME: return "SET_UNIX_TIME";
        case UplinkCmd::SET_ADCS_OP_MODE: return "SET_ADCS_OP_MODE";
        case UplinkCmd::ADCS_UPDATE_PARAMS: return "ADCS_UPDATE_PARAMS";
        case UplinkCmd::SET_PWR_MODE: return "SET_PWR_MODE";
        case UplinkCmd::SET_ADCS_CONFIG: return "SET_ADCS_CONFIG";
        case UplinkCmd::ADCS_OVERRIDE: return "ADCS_OVERRIDE";
        case UplinkCmd::COUNT: break;
    }
    return "UNKNOWN";
}

UplinkCommand UplinkCommand::setUnixTime(uint32_t unixSeconds) {
    UplinkCommand c{UplinkCmd::SET_UNIX_TIME, {}};
    put32(c.data, unixSeconds);
    return c;
}

UplinkCommand UplinkCommand::updateDisplay(const std::vector<uint8_t>& bitmap) {
    if (bitmap.size() != UPLINK_DISPLAY_BITMAP_SIZE) {
        throw std::invalid_argument("display bitmap must be 8192 octets");
    }
    return UplinkCommand{UplinkCmd::UPDATE_DISPLAY, bitmap};
}

UplinkCommand UplinkCommand::sendPhoto(int32_t count) {
    UplinkCommand c{UplinkCmd::SEND_PHOTO, {}};
    put32(c.data, static_cast<uint32_t>(count));
    return c;
}

UplinkCommand UplinkCommand::takePhoto(uint32_t unixSeconds) {
    UplinkCommand c{UplinkCmd::TAKE_PHOTO, {}};
    put32(c.data, unixSeconds);
    return c;
}

UplinkCommand UplinkCommand::enableDevice(uint16_t device, bool enabled) {
    UplinkCommand c{UplinkCmd::ENABLE_DISABLE_DEVICE, {}};
    put16(c.data, device);
    c.data.push_back(enabled ? 1 : 0);
    return c;
}

UplinkCommand UplinkCommand::setAdcsOpMode(uint16_t mode) {
    UplinkCommand c{UplinkCmd::SET_ADCS_OP_MODE, {}};
    put16(c.data, mode);
    return c;
}

UplinkCommand UplinkCommand::setPowerMode(uint16_t mode) {
    UplinkCommand c{UplinkCmd::SET_PWR_MODE, {}};
    put16(c.data, mode);
    return c;
}

std::vector<uint8_t> buildUplinkFile(const UplinkFile& file) {
    if (file.commands.size() > UPLINK_MAX_CMDS) {
        throw std::invalid_argument("an uplink holds at most 16 commands");
    }
    uint32_t messageSize = 0;
    for (const auto& cmd : file.commands) {
        if (cmd.type >= UplinkCmd::COUNT || cmd.data.size() != uplinkCommandDataSize(cmd.type)) {
            throw std::invalid_argument(std::string("wrong data size for ") + uplinkCommandName(cmd.type));
        }
        messageSize += static_cast<uint32_t>(UPLINK_CMD_HEADER_SIZE + cmd.data.size());
    }

    std::vector<uint8_t> out;
    out.reserve(UPLINK_PREAMBLE_SIZE + messageSize);
    out.insert(out.end(), pvdx::UPLINK_FILE_CALLSIGN.begin(), pvdx::UPLINK_FILE_CALLSIGN.end());
    put32(out, messageSize);
    put16(out, static_cast<uint16_t>(file.commands.size()));
    put32(out, file.timestamp);
    for (const auto& cmd : file.commands) {
        put16(out, static_cast<uint16_t>(cmd.type));
        put32(out, static_cast<uint32_t>(cmd.data.size()));
        out.insert(out.end(), cmd.data.begin(), cmd.data.end());
    }
    return out;
}

std::optional<UplinkFile> parseUplinkFile(const std::vector<uint8_t>& bytes, std::string* why) {
    auto fail = [why](const std::string& reason) -> std::optional<UplinkFile> {
        if (why) {
            *why = reason;
        }
        return std::nullopt;
    };

    if (bytes.size() < UPLINK_PREAMBLE_SIZE) {
        return fail("shorter than the preamble");
    }
    if (!std::equal(pvdx::UPLINK_FILE_CALLSIGN.begin(), pvdx::UPLINK_FILE_CALLSIGN.end(), bytes.begin())) {
        return fail("callsign is not the ground station's");
    }
    BinaryReader reader(bytes);
    for (size_t i = 0; i < pvdx::UPLINK_FILE_CALLSIGN.size(); i++) {
        reader.read_u8();
    }
    const uint32_t messageSize = reader.read_u32();
    const uint16_t nCmds = reader.read_u16();
    UplinkFile file;
    file.timestamp = reader.read_u32();

    if (messageSize > reader.remaining() || nCmds > UPLINK_MAX_CMDS) {
        return fail("message_size runs past the file, or too many commands");
    }
    // Octets left inside message_size; octets past it are ignored
    auto left = [&] { return reader.remaining() - (bytes.size() - UPLINK_PREAMBLE_SIZE - messageSize); };

    for (uint16_t i = 0; i < nCmds; i++) {
        if (left() < UPLINK_CMD_HEADER_SIZE) {
            return fail("command header runs past message_size");
        }
        const uint16_t type = reader.read_u16();
        const uint32_t size = reader.read_u32();
        if (type >= static_cast<uint16_t>(UplinkCmd::COUNT)) {
            return fail("unknown command type " + std::to_string(type));
        }
        const auto cmdType = static_cast<UplinkCmd>(type);
        if (size != uplinkCommandDataSize(cmdType)) {
            return fail(std::string("wrong data size for ") + uplinkCommandName(cmdType));
        }
        if (left() < size) {
            return fail("command data runs past message_size");
        }
        UplinkCommand cmd{cmdType, {}};
        for (uint32_t k = 0; k < size; k++) {
            cmd.data.push_back(reader.read_u8());
        }

        if (cmdType == UplinkCmd::ENABLE_DISABLE_DEVICE && (first16(cmd.data) >= FLIGHT_NUM_DEVICES || cmd.data[2] > 1)) {
            return fail("device or state out of range");
        }
        if (cmdType == UplinkCmd::SET_ADCS_OP_MODE && first16(cmd.data) >= FLIGHT_ADCS_OPMODE_COUNT) {
            return fail("ADCS op mode out of range");
        }
        if (cmdType == UplinkCmd::SET_PWR_MODE && first16(cmd.data) >= FLIGHT_NUM_POWER_OVERRIDES) {
            return fail("power override out of range");
        }
        if (cmdType == UplinkCmd::SET_ADCS_CONFIG &&
            (cmd.data[0] == 0 || (cmd.data[0] & ~FLIGHT_ADCS_CONFIG_APPLY_MASK) != 0 ||
             (cmd.data[7] & ~FLIGHT_ADCS_COIL_CONFIG_MASK) != 0)) {
            return fail("ADCS config applies nothing, or sets reserved apply or coil bits");
        }
        if (cmdType == UplinkCmd::ADCS_OVERRIDE) {
            const uint8_t kind = cmd.data[0];
            const uint16_t minutes = static_cast<uint16_t>((cmd.data[1] << 8) | cmd.data[2]);
            const bool cancel = kind == FLIGHT_ADCS_OVERRIDE_CANCEL;
            if (kind >= FLIGHT_ADCS_OVERRIDE_KIND_COUNT || (cancel && minutes != 0) ||
                (!cancel && (minutes == 0 || minutes > FLIGHT_ADCS_OVERRIDE_MAX_MINUTES))) {
                return fail("ADCS override kind or minutes out of range");
            }
        }
        file.commands.push_back(std::move(cmd));
    }
    if (left() != 0) {
        return fail("octets left over after the last command");
    }
    return file;
}

} // namespace stack
