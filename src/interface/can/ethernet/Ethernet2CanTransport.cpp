#include "Ethernet2CanTransport.hpp"

#include <array>
#include <cerrno>
#include <chrono>
#include <utility>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <netinet/in.h>
#include <netdb.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "Ethernet2CanFrame.hpp"
#include "sensorring/logger/Logger.hpp"

namespace eduart {
namespace sensorring {
namespace com {

namespace {
constexpr auto LISTENER_TIMEOUT = std::chrono::milliseconds(10);

#ifdef _WIN32
using NativeSocket = SOCKET;
constexpr NativeSocket INVALID_SOCKET_HANDLE = INVALID_SOCKET;

bool initializeSockets() {
  static const bool initialized = []() {
    WSADATA data{};
    return WSAStartup(MAKEWORD(2, 2), &data) == 0;
  }();
  return initialized;
}

int socketError() { return WSAGetLastError(); }
void closeNativeSocket(NativeSocket socket) { closesocket(socket); }
bool interruptedSocketError(int error) { return error == WSAEINTR; }
#else
using NativeSocket = int;
constexpr NativeSocket INVALID_SOCKET_HANDLE = -1;

bool initializeSockets() { return true; }
int socketError() { return errno; }
void closeNativeSocket(NativeSocket socket) { close(socket); }
bool interruptedSocketError(int error) { return error == EINTR; }
#endif

NativeSocket nativeSocket(std::intptr_t socket) {
  return static_cast<NativeSocket>(socket);
}
} // namespace

Ethernet2CanTransport::Ethernet2CanTransport(const Ethernet2CanParams& params)
    : _host(params.host)
    , _port(params.port)
    , _local_port(params.local_port)
    , _socket(INVALID_SOCKET_HANDLE)
    , _shutdown(false) {
  if (openSocket()) {
    startListener();
  }
}

Ethernet2CanTransport::~Ethernet2CanTransport() {
  stopListener();
  closeSocket();
}

bool Ethernet2CanTransport::registerBus(std::uint8_t bus_index, FrameCallback callback) {
  if (!callback) {
    return false;
  }
  std::lock_guard<std::mutex> lock(_callback_mutex);
  return _callbacks.emplace(bus_index, std::move(callback)).second;
}

std::shared_ptr<Ethernet2CanTransport> Ethernet2CanTransport::getShared(const Ethernet2CanParams& params) {
  static std::mutex transports_mutex;
  static std::unordered_map<std::string, std::shared_ptr<Ethernet2CanTransport> > transports;

  const std::string transport_id = params.host + ":" + std::to_string(params.port) + ":" + std::to_string(params.local_port);
  std::lock_guard<std::mutex> lock(transports_mutex);
  auto& transport = transports[transport_id];
  if (!transport) {
    transport = std::make_shared<Ethernet2CanTransport>(params);
  }
  return transport;
}

void Ethernet2CanTransport::unregisterBus(std::uint8_t bus_index) {
  std::lock_guard<std::mutex> lock(_callback_mutex);
  _callbacks.erase(bus_index);
}

bool Ethernet2CanTransport::send(std::uint8_t bus_index, std::uint32_t can_id, const std::vector<std::uint8_t>& data) {
  const auto datagram = ethernet::encodeDatagram(bus_index, can_id, data);
  if (datagram.empty()) {
    return false;
  }

  std::lock_guard<std::mutex> lock(_socket_mutex);
  if (_socket == INVALID_SOCKET_HANDLE) {
    return false;
  }

  const auto sent = ::send(nativeSocket(_socket), reinterpret_cast<const char*>(datagram.data()), static_cast<int>(datagram.size()), 0);
  return sent >= 0 && static_cast<std::size_t>(sent) == datagram.size();
}

bool Ethernet2CanTransport::isOpen() const {
  std::lock_guard<std::mutex> lock(_socket_mutex);
  return _socket != INVALID_SOCKET_HANDLE;
}

bool Ethernet2CanTransport::openSocket() {
  if (_host.empty() || _port == 0 || !initializeSockets()) {
    logger::Logger::getInstance()->log(logger::LogVerbosity::Error, "Invalid Ethernet2CAN gateway configuration.");
    return false;
  }

  addrinfo hints{};
  hints.ai_family   = AF_INET;
  hints.ai_socktype = SOCK_DGRAM;
  addrinfo* addresses = nullptr;
  const std::string service = std::to_string(_port);
  const int resolve_result  = getaddrinfo(_host.c_str(), service.c_str(), &hints, &addresses);
  if (resolve_result != 0 || !addresses) {
#ifdef _WIN32
    const std::string reason = std::to_string(resolve_result);
#else
    const std::string reason = gai_strerror(resolve_result);
#endif
    logger::Logger::getInstance()->log(logger::LogVerbosity::Error, "Unable to resolve Ethernet2CAN gateway " + _host + ": " + reason);
    if (addresses) {
      freeaddrinfo(addresses);
    }
    return false;
  }

  const NativeSocket socket_handle = ::socket(addresses->ai_family, addresses->ai_socktype, addresses->ai_protocol);
  if (socket_handle == INVALID_SOCKET_HANDLE) {
    freeaddrinfo(addresses);
    logger::Logger::getInstance()->log(logger::LogVerbosity::Error, "Unable to create UDP socket for Ethernet2CAN gateway " + _host + ".");
    return false;
  }

  sockaddr_in local_address{};
  local_address.sin_family      = AF_INET;
  local_address.sin_addr.s_addr = htonl(INADDR_ANY);
  local_address.sin_port        = htons(_local_port);
  if (bind(socket_handle, reinterpret_cast<const sockaddr*>(&local_address), sizeof(local_address)) != 0
#ifdef _WIN32
      || connect(socket_handle, addresses->ai_addr, static_cast<int>(addresses->ai_addrlen)) != 0) {
#else
      || connect(socket_handle, addresses->ai_addr, static_cast<socklen_t>(addresses->ai_addrlen)) != 0) {
#endif
    const int error = socketError();
    closeNativeSocket(socket_handle);
    freeaddrinfo(addresses);
    logger::Logger::getInstance()->log(logger::LogVerbosity::Error, "Unable to bind/connect UDP socket for Ethernet2CAN gateway " + _host + " (socket error " + std::to_string(error) + ").");
    return false;
  }

  freeaddrinfo(addresses);
  {
    std::lock_guard<std::mutex> lock(_socket_mutex);
    _socket = static_cast<std::intptr_t>(socket_handle);
  }
  return true;
}

void Ethernet2CanTransport::closeSocket() {
  std::lock_guard<std::mutex> lock(_socket_mutex);
  if (_socket != INVALID_SOCKET_HANDLE) {
    const NativeSocket socket_handle = nativeSocket(_socket);
    _socket = INVALID_SOCKET_HANDLE;
#ifdef _WIN32
    ::shutdown(socket_handle, SD_BOTH);
#else
    ::shutdown(socket_handle, SHUT_RDWR);
#endif
    closeNativeSocket(socket_handle);
  }
}

void Ethernet2CanTransport::startListener() {
  _shutdown = false;
  _listener_thread = std::thread(&Ethernet2CanTransport::listener, this);
}

void Ethernet2CanTransport::stopListener() {
  _shutdown = true;
  if (_listener_thread.joinable()) {
    _listener_thread.join();
  }
}

bool Ethernet2CanTransport::repair() {
  stopListener();
  closeSocket();
  if (!openSocket()) {
    return false;
  }
  startListener();
  return true;
}

void Ethernet2CanTransport::listener() {
  std::array<std::uint8_t, 2048> buffer{};
  while (!_shutdown) {
    NativeSocket socket_handle = INVALID_SOCKET_HANDLE;
    {
      std::lock_guard<std::mutex> lock(_socket_mutex);
      socket_handle = nativeSocket(_socket);
    }
    if (socket_handle == INVALID_SOCKET_HANDLE) {
      break;
    }

    fd_set read_set;
    FD_ZERO(&read_set);
    FD_SET(socket_handle, &read_set);
    timeval timeout{};
    timeout.tv_sec  = static_cast<long>(LISTENER_TIMEOUT.count() / 1000);
    timeout.tv_usec = static_cast<long>((LISTENER_TIMEOUT.count() % 1000) * 1000);
#ifdef _WIN32
    const int selected = select(0, &read_set, nullptr, nullptr, &timeout);
#else
    const int selected = select(socket_handle + 1, &read_set, nullptr, nullptr, &timeout);
#endif
    if (selected == 0) {
      continue;
    }
    if (selected < 0) {
      const int error = socketError();
      if (interruptedSocketError(error)) {
        continue;
      }
      logger::Logger::getInstance()->log(logger::LogVerbosity::Error, "UDP select failed on Ethernet2CAN gateway " + _host + " (socket error " + std::to_string(error) + ").");
      break;
    }

    const auto received = ::recv(socket_handle, reinterpret_cast<char*>(buffer.data()), static_cast<int>(buffer.size()), 0);
    if (received < 0) {
      const int error = socketError();
      if (interruptedSocketError(error)) {
        continue;
      }
      logger::Logger::getInstance()->log(logger::LogVerbosity::Error, "UDP receive failed on Ethernet2CAN gateway " + _host + " (socket error " + std::to_string(error) + ").");
      break;
    }

    ethernet::CanDatagram datagram{};
    if (!ethernet::decodeDatagram(buffer.data(), static_cast<std::size_t>(received), datagram)) {
      logger::Logger::getInstance()->log(
          logger::LogVerbosity::Warning,
          "Ignoring invalid CAN datagram from Ethernet2CAN gateway " + _host + " (" + std::to_string(received) + " bytes).");
      continue;
    }

    FrameCallback callback;
    {
      std::lock_guard<std::mutex> lock(_callback_mutex);
      const auto it = _callbacks.find(datagram.bus_index);
      if (it != _callbacks.end()) {
        callback = it->second;
      }
    }
    if (callback) {
      callback(datagram.can_id, datagram.can_data);
    } else {
      logger::Logger::getInstance()->log(
          logger::LogVerbosity::Warning,
          "Ignoring Ethernet2CAN datagram for unregistered bus " + std::to_string(datagram.bus_index) + " on gateway " + _host + ".");
    }
  }
}

} // namespace com
} // namespace sensorring
} // namespace eduart
