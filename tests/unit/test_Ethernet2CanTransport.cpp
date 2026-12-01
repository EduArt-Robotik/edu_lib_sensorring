#include <catch2/catch_all.hpp>

#ifndef _WIN32

#include <arpa/inet.h>
#include <array>
#include <chrono>
#include <future>
#include <sys/socket.h>
#include <unistd.h>

#include "interface/can/ethernet/Ethernet2CanTransport.hpp"

using namespace eduart::sensorring::com;
TEST_CASE("Ethernet gateway buses share one UDP client endpoint and route replies by bus", "[Ethernet2Can]") {
  const int server_socket = ::socket(AF_INET, SOCK_DGRAM, 0);
  REQUIRE(server_socket >= 0);

  struct SocketGuard {
    int socket;
    ~SocketGuard() { close(socket); }
  } socket_guard{ server_socket };

  timeval receive_timeout{ 2, 0 };
  REQUIRE(setsockopt(server_socket, SOL_SOCKET, SO_RCVTIMEO, &receive_timeout, sizeof(receive_timeout)) == 0);

  sockaddr_in server_address{};
  server_address.sin_family      = AF_INET;
  server_address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  server_address.sin_port        = 0;
  REQUIRE(bind(server_socket, reinterpret_cast<const sockaddr*>(&server_address), sizeof(server_address)) == 0);
  socklen_t address_size = sizeof(server_address);
  REQUIRE(getsockname(server_socket, reinterpret_cast<sockaddr*>(&server_address), &address_size) == 0);

  Ethernet2CanParams bus0_params{ "127.0.0.1", ntohs(server_address.sin_port), 0 };
  Ethernet2CanParams bus1_params{ "127.0.0.1", ntohs(server_address.sin_port), 1 };
  const auto bus0_transport = Ethernet2CanTransport::getShared(bus0_params);
  const auto bus1_transport = Ethernet2CanTransport::getShared(bus1_params);
  REQUIRE(bus0_transport == bus1_transport);
  REQUIRE(bus0_transport->isOpen());

  std::promise<std::pair<std::uint32_t, std::vector<std::uint8_t>>> bus0_reply;
  std::promise<std::pair<std::uint32_t, std::vector<std::uint8_t>>> bus1_reply;
  REQUIRE(bus0_transport->registerBus(0, [&bus0_reply](std::uint32_t can_id, const std::vector<std::uint8_t>& data) {
    bus0_reply.set_value({ can_id, data });
  }));
  REQUIRE(bus1_transport->registerBus(1, [&bus1_reply](std::uint32_t can_id, const std::vector<std::uint8_t>& data) {
    bus1_reply.set_value({ can_id, data });
  }));

  const std::vector<std::uint8_t> request_data{ 0x01, 0x02, 0x03 };
  REQUIRE(bus0_transport->send(0, 0x321, request_data));
  REQUIRE(bus1_transport->send(1, 0x456, request_data));

  std::array<std::uint8_t, 128> request_buffer{};
  sockaddr_in client_address{};
  socklen_t client_address_size = sizeof(client_address);
  const auto first_size = recvfrom(server_socket, request_buffer.data(), request_buffer.size(), 0, reinterpret_cast<sockaddr*>(&client_address), &client_address_size);
  REQUIRE(first_size > 0);
  const auto first_client_port = client_address.sin_port;
  const auto first_bus_index   = request_buffer[3];

  client_address_size = sizeof(client_address);
  const auto second_size = recvfrom(server_socket, request_buffer.data(), request_buffer.size(), 0, reinterpret_cast<sockaddr*>(&client_address), &client_address_size);
  REQUIRE(second_size > 0);
  REQUIRE(client_address.sin_port == first_client_port);
  const auto second_bus_index = request_buffer[3];
  REQUIRE(first_bus_index != second_bus_index);

  const std::vector<std::uint8_t> bus0_datagram{ 0, 0, 0, 0x03, 0x21, 0xA0, 0xB0, 0xC0 };
  const std::vector<std::uint8_t> bus1_datagram{ 1, 0, 0, 0x04, 0x56, 0xA1, 0xB1, 0xC1 };
  REQUIRE(sendto(server_socket, bus0_datagram.data(), bus0_datagram.size(), 0, reinterpret_cast<const sockaddr*>(&client_address), client_address_size) == static_cast<ssize_t>(bus0_datagram.size()));
  REQUIRE(sendto(server_socket, bus1_datagram.data(), bus1_datagram.size(), 0, reinterpret_cast<const sockaddr*>(&client_address), client_address_size) == static_cast<ssize_t>(bus1_datagram.size()));

  auto bus0_future = bus0_reply.get_future();
  auto bus1_future = bus1_reply.get_future();
  REQUIRE(bus0_future.wait_for(std::chrono::seconds(1)) == std::future_status::ready);
  REQUIRE(bus1_future.wait_for(std::chrono::seconds(1)) == std::future_status::ready);
  REQUIRE(bus0_future.get() == std::make_pair(0x321u, std::vector<std::uint8_t>{ 0xA0, 0xB0, 0xC0 }));
  REQUIRE(bus1_future.get() == std::make_pair(0x456u, std::vector<std::uint8_t>{ 0xA1, 0xB1, 0xC1 }));

  bus0_transport->unregisterBus(0);
  bus1_transport->unregisterBus(1);
}

#endif
