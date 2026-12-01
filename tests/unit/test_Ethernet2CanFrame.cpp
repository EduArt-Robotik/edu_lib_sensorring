#include <catch2/catch_all.hpp>

#include "interface/can/ethernet/Ethernet2CanFrame.hpp"
#include "sensorring/interface/InterfaceParams.hpp"

using namespace eduart::sensorring::com::ethernet;

TEST_CASE("Ethernet CAN UDP request includes its gateway header and bus route", "[Ethernet2Can]") {
  const std::vector<std::uint8_t> can_data{ 0x01, 0x02, 0xFE, 0xFF };
  const auto datagram = encodeDatagram(3, 0x1ABCDE, can_data);

  REQUIRE(datagram.size() == GATEWAY_HEADER_SIZE + can_data.size() + GATEWAY_TRAILER_SIZE);
  REQUIRE(datagram[0] == 0xFF);
  REQUIRE(datagram[1] == 0x00);
  REQUIRE(datagram[2] == 0x05);
  REQUIRE(datagram[3] == 3);
  REQUIRE(datagram[4] == 0x00);
  REQUIRE(datagram[5] == 0x1A);
  REQUIRE(datagram[6] == 0xBC);
  REQUIRE(datagram[7] == 0xDE);
  REQUIRE(datagram[8] == 0x01);
  REQUIRE(datagram.back() == 0xEE);

  CanDatagram decoded{};
  const std::vector<std::uint8_t> raw_reply{ 3, 0x00, 0x1A, 0xBC, 0xDE, 0x01, 0x02, 0xFE, 0xFF };
  REQUIRE(decodeDatagram(raw_reply.data(), raw_reply.size(), decoded));
  REQUIRE(decoded.bus_index == 3);
  REQUIRE(decoded.can_id == 0x1ABCDE);
  REQUIRE(decoded.can_data == can_data);
}

TEST_CASE("Ethernet CAN UDP datagram rejects malformed and misrouted frames", "[Ethernet2Can]") {
  const std::vector<std::uint8_t> short_datagram{ 1, 0, 0, 0, 0 };
  CanDatagram decoded{};

  REQUIRE_FALSE(decodeDatagram(short_datagram.data(), short_datagram.size(), decoded));

  const std::vector<std::uint8_t> valid_datagram{ 1, 0, 0, 6, 0, 0x00, 0x01, 0x02 };
  REQUIRE(decodeDatagram(valid_datagram.data(), valid_datagram.size(), decoded));
  REQUIRE(decoded.bus_index == 1);
  REQUIRE(decoded.bus_index != 2);

  std::vector<std::uint8_t> oversized(RAW_BUS_HEADER_SIZE + 65, 0);
  REQUIRE_FALSE(decodeDatagram(oversized.data(), oversized.size(), decoded));
}

TEST_CASE("Ethernet CAN parameters identify each gateway bus independently", "[Ethernet2Can]") {
  const eduart::sensorring::com::Ethernet2CanParams bus_a{ "gateway.local", 5000, 0 };
  const eduart::sensorring::com::Ethernet2CanParams bus_b{ "gateway.local", 5000, 1 };

  REQUIRE(bus_a.interfaceName() != bus_b.interfaceName());
  REQUIRE(bus_a.interfaceName() == "gateway.local:5000/0:0");
}
