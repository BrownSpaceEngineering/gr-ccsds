#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

class BinaryReader {
private:
  const std::vector<uint8_t> &data;
  std::size_t pos = 0;

public:
  BinaryReader(const std::vector<uint8_t> &data) : data(data) {}

  uint8_t read_u8();
  uint16_t read_u16();
  uint32_t read_u32();
  std::size_t remaining() const { return data.size() - pos; }
};

class BinaryWriter {
private:
  std::vector<uint8_t> &data;

public:
  BinaryWriter(std::vector<uint8_t> &data) : data(data) {}

  void write_u8(uint8_t num);
  void write_u16(uint16_t num);
  void write_u32(uint32_t num);
};

enum PacketType : uint8_t {
  TELEMETRY,
  TELECOMMAND,
};

// https://ccsds.org/Pubs/133x0b2e2.pdf#%5B%7B%22num%22%3A89%2C%22gen%22%3A0%7D%2C%7B%22name%22%3A%22XYZ%22%7D%2C78%2C728%2C0%5D

class SpacePacketPrimaryHeader {
public:
  // Note(rks): If we end up being very memory constrained these can be packed
  // into 2 bytes see above
  uint8_t packet_version_number;
  PacketType packet_type;
  bool secondary_header_flag;
  uint16_t application_process_id;

  /*
     Sequence Flags (optional, can be used to indicate that packet is part of
     larger set of data)
     - 00 if continuation segment
     - 01 if first segment
     - 10 if last segment
     - 11 if unsegmented
     all values above are bit values
  */
  uint8_t sequence_flag;

  /*
     Packet Sequence Cound or Packet Name
     - Continuous (mod 16384)
     - Has to be count for telemetry (can be name for telecommand)
  */
  uint16_t packet_sequence;

  // Length for data segment of packet
  // NOTE: this should be <number_of_bytes> - 1, see SPP Blue Book 4.1.3.5.3
  uint16_t packet_data_length;

  SpacePacketPrimaryHeader() {}

  SpacePacketPrimaryHeader(BinaryReader &reader);

  void write(BinaryWriter &writer);
};

// PVDX secondary header, the layout of spp_secondary_packet_header_t in
// fsw/PVDXosV2/src/ccsds/spp.h: timestamp (u32), boot_timestamp (u32), then
// the 6-octet callsign as is. Integers are sent most significant octet first.
// The satellite sets its clock from the timestamp of every uplinked packet.
// In a telecommand (uplink), octets 4-7 are the uplink password instead of a
// boot timestamp: boot_timestamp then holds the password's 4 octets, read as a
// big-endian u32 (stack/spp_link.cpp fills and checks it).
class SpacePacketSecondaryHeader {
public:
  static constexpr std::size_t CALLSIGN_SIZE = 6;
  static constexpr std::size_t SIZE = 8 + CALLSIGN_SIZE;

  uint32_t timestamp = 0;      // Unix time in seconds
  uint32_t boot_timestamp = 0; // Unix time of the sender's boot; in a telecommand, the uplink password
  std::array<uint8_t, CALLSIGN_SIZE> callsign{};

  SpacePacketSecondaryHeader() {}

  SpacePacketSecondaryHeader(BinaryReader &reader);

  void write(BinaryWriter &writer);
};

class SpacePacket {
public:
  SpacePacketPrimaryHeader primary_header;

  // Optional
  std::optional<SpacePacketSecondaryHeader> secondary_header;

  std::vector<uint8_t> data;

  SpacePacket() {}

  // Throws std::out_of_range if bytes is shorter than the header says, and
  // std::length_error if the data length cannot hold the secondary header.
  SpacePacket(const std::vector<uint8_t> &bytes);

  // Sets secondary_header_flag from secondary_header and computes
  // packet_data_length, as spp_packet_serialize does on the satellite.
  // Throws std::length_error if the data field is empty or over 65536 octets.
  std::vector<uint8_t> to_bytes();
};
