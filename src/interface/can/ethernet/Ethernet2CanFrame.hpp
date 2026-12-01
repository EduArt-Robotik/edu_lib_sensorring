#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include <sensorring_transport/can/CanCodec.hpp>

namespace eduart {
namespace sensorring {
namespace com {
namespace ethernet {

constexpr std::size_t GATEWAY_HEADER_SIZE = 8;
constexpr std::size_t GATEWAY_TRAILER_SIZE = 1;
constexpr std::size_t RAW_BUS_HEADER_SIZE = 5;
constexpr std::uint8_t GATEWAY_START_BYTE = 0xFF;
constexpr std::uint8_t GATEWAY_END_BYTE = 0xEE;

struct CanDatagram {
  std::uint8_t bus_index;
  std::uint32_t can_id;
  std::vector<std::uint8_t> can_data;
};

inline std::vector<std::uint8_t> encodeDatagram(
    std::uint8_t bus_index, std::uint32_t can_id, const std::vector<std::uint8_t>& can_data) {
  if (can_data.size() > transport::can::CanCodec::CAN_FD_MAX_DLEN) {
    return {};
  }

  std::vector<std::uint8_t> datagram(GATEWAY_HEADER_SIZE + can_data.size() + GATEWAY_TRAILER_SIZE);
  datagram[0] = GATEWAY_START_BYTE;
  datagram[1] = 0x00;
  datagram[2] = 0x05;
  datagram[3] = bus_index;
  datagram[4] = static_cast<std::uint8_t>((can_id >> 24) & 0xFF);
  datagram[5] = static_cast<std::uint8_t>((can_id >> 16) & 0xFF);
  datagram[6] = static_cast<std::uint8_t>((can_id >> 8) & 0xFF);
  datagram[7] = static_cast<std::uint8_t>(can_id & 0xFF);
  for (std::size_t i = 0; i < can_data.size(); ++i) {
    datagram[GATEWAY_HEADER_SIZE + i] = can_data[i];
  }
  datagram.back() = GATEWAY_END_BYTE;
  return datagram;
}

inline bool decodeDatagram(const std::uint8_t* datagram, std::size_t datagram_size, CanDatagram& decoded) {
  if (!datagram || datagram_size < RAW_BUS_HEADER_SIZE + 3) {
    return false;
  }

  const std::size_t can_data_size = datagram_size - RAW_BUS_HEADER_SIZE;
  if (can_data_size > transport::can::CanCodec::CAN_FD_MAX_DLEN) {
    return false;
  }

  decoded.bus_index = datagram[0];
  decoded.can_id = (static_cast<std::uint32_t>(datagram[1]) << 24)
      | (static_cast<std::uint32_t>(datagram[2]) << 16)
      | (static_cast<std::uint32_t>(datagram[3]) << 8)
      | static_cast<std::uint32_t>(datagram[4]);
  decoded.can_data.assign(datagram + RAW_BUS_HEADER_SIZE, datagram + datagram_size);
  return true;
}

} // namespace ethernet
} // namespace com
} // namespace sensorring
} // namespace eduart
