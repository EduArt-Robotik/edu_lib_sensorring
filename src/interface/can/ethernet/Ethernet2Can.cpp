#include "Ethernet2Can.hpp"

#include <exception>
#include <utility>
#include <sensorring_transport/can/CanCodec.hpp>

#include "sensorring/logger/Logger.hpp"

namespace eduart {
namespace sensorring {
namespace com {

Ethernet2Can::Ethernet2Can(const Ethernet2CanParams& params, std::shared_ptr<Ethernet2CanTransport> transport)
    : CanInterface({ InterfaceType::Ethernet2Can, params.interfaceName() }, params)
    , _ethernet_params(params)
    , _transport(std::move(transport))
    , _bus_registered(false)
    , _assembler(transport::can::CanCodec::MAX_PAYLOAD_PER_FRAME)
    , _reassembler([this](const transport::TransportFrame& frame) {
      ComEndpoint endpoint{ static_cast<Direction>(frame.direction), frame.boardAddress, frame.deviceId };
      dispatchMessage(endpoint, frame.command, frame.data);
    }) {
  if (!openInterface()) {
    logger::Logger::getInstance()->log(logger::LogVerbosity::Error, "Unable to open Ethernet CAN interface " + _id.name + ".");
  }
}

Ethernet2Can::~Ethernet2Can() {
  closeInterface();
}

bool Ethernet2Can::openInterface() {
  if (!_transport || !_transport->isOpen()) {
    return false;
  }

  if (_bus_registered) {
    return true;
  }

  _bus_registered = _transport->registerBus(_ethernet_params.can_bus_index, [this](std::uint32_t can_id, const std::vector<std::uint8_t>& can_data) {
    try {
      const auto frame = transport::can::CanCodec::decode(can_id, can_data.data(), can_data.size());
      _reassembler.processFrame(frame);
    } catch (const std::exception& error) {
      logger::Logger::getInstance()->log(logger::LogVerbosity::Warning, "Ignoring invalid CAN frame on Ethernet CAN interface " + _id.name + ": " + error.what());
    }
  });
  if (!_bus_registered) {
    logger::Logger::getInstance()->log(logger::LogVerbosity::Error, "A CAN bus interface with index " + std::to_string(_ethernet_params.can_bus_index) + " is already registered for gateway " + _ethernet_params.host + ".");
    return false;
  }

  _communication_error = false;
  return true;
}

bool Ethernet2Can::send(ComEndpoint target, std::uint8_t command, const std::vector<std::uint8_t>& data) {
  const auto frames = _assembler.assemble(
      static_cast<transport::Direction>(target.direction), target.boardAddress, target.deviceId, command, data);
  for (const auto& frame : frames) {
    const auto can_frame = transport::can::CanCodec::encode(frame);
    if (!_bus_registered || !_transport->send(_ethernet_params.can_bus_index, can_frame.id, can_frame.data)) {
      _communication_error = true;
      logger::Logger::getInstance()->log(logger::LogVerbosity::Error, "UDP send failed on Ethernet CAN interface " + _id.name + ".");
      return false;
    }
  }
  _communication_error = false;
  return true;
}

bool Ethernet2Can::listener() {
  _listener_is_running = false;
  return _transport && _transport->isOpen();
}

bool Ethernet2Can::closeInterface() {
  if (_bus_registered && _transport) {
    _transport->unregisterBus(_ethernet_params.can_bus_index);
    _bus_registered = false;
  }
  return true;
}

bool Ethernet2Can::repairInterface() {
  if (!_transport || !_transport->repair()) {
    return false;
  }
  return openInterface();
}

} // namespace com
} // namespace sensorring
} // namespace eduart
