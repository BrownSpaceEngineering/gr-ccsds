#pragma once

// The PVDX uplink command file, as fsw/PVDXosV2/src/tasks/cfdp/uplink_parse.h
// defines it. The ground sends it to the satellite as a CFDP file (so it has no
// SPP headers inside):
//
//   preamble: callsign (6) | message_size (4) | n_cmds (2) | timestamp (4)
//   command:  type (2) | data size (4) | data (data size)
//
// message_size counts the octets after the 16-octet preamble. Every multi-octet
// value is big-endian, and floats are sent as their IEEE 754 bits.

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace stack {

// Command values in the order of uplink_parse.h (numbered from 0, see its TODO)
enum class UplinkCmd : uint16_t {
  RESERVED_0 = 0, // Was ENABLE_DISABLE_DEVICE (removed); kept so the other values don't move. Both sides reject it
  UPDATE_DISPLAY,
  TAKE_IV_CURVE,
  SEND_IV_CURVE,
  TRANSMIT_ON_OFF,
  REBOOT,
  TAKE_PHOTO,
  SEND_PHOTO,
  SET_KEPLER_COEFF,
  SET_UNIX_TIME,
  SET_ADCS_OP_MODE,
  ADCS_UPDATE_PARAMS,
  SET_PWR_MODE,
  SET_ADCS_CONFIG, // u8 apply | i8[3] mag_map | i8[3] gyro_map | u8 coil_config
  ADCS_OVERRIDE,   // u8 kind | u16 minutes
  COUNT, // Not a command
};

constexpr size_t UPLINK_PREAMBLE_SIZE = 16;
constexpr size_t UPLINK_CMD_HEADER_SIZE = 6;
constexpr size_t UPLINK_MAX_CMDS = 16;
constexpr size_t UPLINK_DISPLAY_BITMAP_SIZE =
    8192; // 256 x 64 pixels, 4 bits each
// uplink_parse.h: a TLE's mean elements (f64 epoch, 7 x f32); the flip and dipole flags moved to SET_ADCS_CONFIG
// and ADCS_OVERRIDE
constexpr size_t UPLINK_ADCS_PARAMETERS_SIZE = 8 + 4 * 7;
constexpr size_t UPLINK_ADCS_CONFIG_SIZE = 8;
constexpr size_t UPLINK_ADCS_OVERRIDE_SIZE = 3;

// Data size each command must have (command_data_sizes in uplink_parse.c)
uint32_t uplinkCommandDataSize(UplinkCmd type);
const char *uplinkCommandName(UplinkCmd type);

struct UplinkCommand {
  UplinkCmd type;
  std::vector<uint8_t> data; // Exactly uplinkCommandDataSize(type) octets

  bool operator==(const UplinkCommand &other) const {
    return type == other.type && data == other.data;
  }

  // Builders for the commands the runthrough uses. Values are written
  // big-endian.
  static UplinkCommand setUnixTime(uint32_t unixSeconds);
  static UplinkCommand
  updateDisplay(const std::vector<uint8_t> &bitmap); // 8192 octets
  static UplinkCommand sendPhoto(int32_t count);
  static UplinkCommand takePhoto(uint32_t unixSeconds);
  static UplinkCommand setAdcsOpMode(uint16_t mode);
  static UplinkCommand
  setPowerMode(uint16_t mode); // 0 AUTO, 1 FORCE_LOW, 2 FORCE_HIGH (states.h)
};

struct UplinkFile {
  uint32_t timestamp = 0; // When the uplink was sent
  std::vector<UplinkCommand> commands;
};

// Builds the file. Throws std::invalid_argument if there are more than 16
// commands or a command has the wrong data size.
std::vector<uint8_t> buildUplinkFile(const UplinkFile &file);

// Parses and checks a file with the same rules as uplink_packet_parse() on the
// satellite: callsign, message_size within the file, at most 16 commands, known
// types, exact data sizes, device and ADCS mode ranges, and commands that fill
// message_size exactly.
std::optional<UplinkFile> parseUplinkFile(const std::vector<uint8_t> &bytes,
                                          std::string *why);

} // namespace stack
