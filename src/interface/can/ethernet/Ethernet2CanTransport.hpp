#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "sensorring/interface/InterfaceParams.hpp"

namespace eduart {
namespace sensorring {
namespace com {

class Ethernet2CanTransport {
public:
  using FrameCallback = std::function<void(std::uint32_t, const std::vector<std::uint8_t>&)>;

  explicit Ethernet2CanTransport(const Ethernet2CanParams& params);
  ~Ethernet2CanTransport();

  static std::shared_ptr<Ethernet2CanTransport> getShared(const Ethernet2CanParams& params);

  Ethernet2CanTransport(const Ethernet2CanTransport&) = delete;
  Ethernet2CanTransport& operator=(const Ethernet2CanTransport&) = delete;

  bool registerBus(std::uint8_t bus_index, FrameCallback callback);
  void unregisterBus(std::uint8_t bus_index);
  bool send(std::uint8_t bus_index, std::uint32_t can_id, const std::vector<std::uint8_t>& data);
  bool isOpen() const;
  bool repair();

private:
  bool openSocket();
  void closeSocket();
  void startListener();
  void stopListener();
  void listener();

  std::string _host;
  unsigned short _port;
  unsigned short _local_port;

  mutable std::mutex _socket_mutex;
  std::intptr_t _socket;
  std::atomic<bool> _shutdown;
  std::thread _listener_thread;

  std::mutex _callback_mutex;
  std::unordered_map<std::uint8_t, FrameCallback> _callbacks;
};

} // namespace com
} // namespace sensorring
} // namespace eduart
