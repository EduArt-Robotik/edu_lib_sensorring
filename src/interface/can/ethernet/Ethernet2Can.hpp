#pragma once

#include <cstdint>
#include <memory>
#include <sensorring_transport/MessageAssembler.hpp>
#include <sensorring_transport/MessageReassembler.hpp>
#include <string>
#include <vector>

#include "interface/can/CanInterface.hpp"
#include "interface/can/ethernet/Ethernet2CanTransport.hpp"

namespace eduart {
namespace sensorring {
namespace com {

/**
 * @brief CAN interface routed through a UDP Ethernet gateway.
 */
class Ethernet2Can : public CanInterface {
public:
  Ethernet2Can(const Ethernet2CanParams& params, std::shared_ptr<Ethernet2CanTransport> transport);
  ~Ethernet2Can() override;

  bool send(ComEndpoint target, std::uint8_t command, const std::vector<std::uint8_t>& data) override;
  bool openInterface() override;
  bool closeInterface() override;
  bool repairInterface() override;

private:
  bool listener() override;

  Ethernet2CanParams _ethernet_params;
  std::shared_ptr<Ethernet2CanTransport> _transport;
  bool _bus_registered;
  sensorring::transport::MessageAssembler _assembler;
  sensorring::transport::MessageReassembler _reassembler;
};

} // namespace com
} // namespace sensorring
} // namespace eduart
