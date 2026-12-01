#include "space_packet.h"

#include <cstdint>
#include <optional>
#include <stdexcept>
#include <vector>

uint8_t BinaryReader::read_u8() {
  if (pos >= data.size()) {
    throw std::out_of_range("Tried to read out of binary reader range");
  }

  return data[pos++];
}

uint16_t BinaryReader::read_u16() {
  uint16_t high = read_u8();
  uint16_t low = read_u8();

  return (high << 8) | low;
}

uint32_t BinaryReader::read_u32() {
  uint32_t high = read_u16();
  uint32_t low = read_u16();

  return (high << 16) | low;
}

void BinaryWriter::write_u8(uint8_t num) { data.push_back(num); }

void BinaryWriter::write_u16(uint16_t num) {
  uint8_t high = num >> 8;
  uint8_t low = num & 0xFF;

  write_u8(high);
  write_u8(low);
}

void BinaryWriter::write_u32(uint32_t num) {
  write_u16(static_cast<uint16_t>(num >> 16));
  write_u16(static_cast<uint16_t>(num & 0xFFFF));
}

SpacePacketPrimaryHeader::SpacePacketPrimaryHeader(BinaryReader &reader) {
  uint16_t metadata_bytes = reader.read_u16();
  packet_version_number = (uint8_t)(metadata_bytes >> 13);
  packet_type = static_cast<PacketType>((metadata_bytes >> 12) & 0x1);
  secondary_header_flag = ((metadata_bytes >> 11) & 0x1);
  application_process_id = metadata_bytes & 0x7FF;

  uint16_t sequence_bytes = reader.read_u16();
  sequence_flag = (uint8_t)(sequence_bytes >> 14);
  packet_sequence = sequence_bytes & 0x3FFF;

  packet_data_length = reader.read_u16();
}

void SpacePacketPrimaryHeader::write(BinaryWriter &writer) {
  uint16_t metadata_bytes = (this->packet_version_number << 13) |
                            (this->packet_type << 12) |
                            (this->secondary_header_flag << 11) |
                            (this->application_process_id & 0x7FF);

  // Note(rks): We should never run into this but I think the C++ integral
  // promotion rules mean that on an embedded system not having the static cast
  // could cause an overflow
  uint16_t sequence_bytes = (static_cast<uint16_t>(this->sequence_flag) << 14) |
                            (this->packet_sequence & 0x3FFF);

  writer.write_u16(metadata_bytes);
  writer.write_u16(sequence_bytes);
  writer.write_u16(this->packet_data_length);
}

SpacePacketSecondaryHeader::SpacePacketSecondaryHeader(BinaryReader &reader) {
  timestamp = reader.read_u32();
  boot_timestamp = reader.read_u32();
  for (auto &c : callsign) {
    c = reader.read_u8();
  }
}

void SpacePacketSecondaryHeader::write(BinaryWriter &writer) {
  writer.write_u32(timestamp);
  writer.write_u32(boot_timestamp);
  for (const auto c : callsign) {
    writer.write_u8(c);
  }
}

SpacePacket::SpacePacket(const std::vector<uint8_t> &bytes) {
  BinaryReader reader(bytes);
  this->primary_header = SpacePacketPrimaryHeader(reader);

  // The packet data field holds the secondary header and the user data
  std::size_t field_len =
      static_cast<std::size_t>(this->primary_header.packet_data_length) + 1;
  if (this->primary_header.secondary_header_flag) {
    if (field_len < SpacePacketSecondaryHeader::SIZE) {
      throw std::length_error("Packet data length is shorter than the secondary header");
    }
    this->secondary_header = SpacePacketSecondaryHeader(reader);
    field_len -= SpacePacketSecondaryHeader::SIZE;
  } else {
    this->secondary_header = std::nullopt;
  }

  for (std::size_t i = 0; i < field_len; i++) {
    data.push_back(reader.read_u8());
  }
}

std::vector<uint8_t> SpacePacket::to_bytes() {
  const std::size_t field_len =
      this->data.size() +
      (this->secondary_header ? SpacePacketSecondaryHeader::SIZE : 0);
  if (field_len == 0 || field_len > 65536) {
    throw std::length_error("Packet data field must be 1 to 65536 octets");
  }
  this->primary_header.secondary_header_flag = this->secondary_header.has_value();
  this->primary_header.packet_data_length = static_cast<uint16_t>(field_len - 1);

  std::vector<uint8_t> bytes;
  BinaryWriter writer(bytes);

  this->primary_header.write(writer);
  if (this->secondary_header) {
    this->secondary_header.value().write(writer);
  }

  for (const auto &byte : this->data) {
    writer.write_u8(byte);
  }

  return bytes;
};
