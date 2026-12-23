#include "sensorring/device/Sensor.hpp"

#include <iomanip>
#include <sstream>

#include "interface/ComInterface.hpp"
#include "sensorring/logger/Logger.hpp"

namespace eduart {

namespace sensorring {

namespace device {

Sensor::Sensor(DeviceID id, com::ComInterface* interface, com::ComEndpoint target)
    : Device(id, interface, target)
    , _state(DeviceState::Undefined) {
}

Sensor::~Sensor() = default;

const com::ComInterface* Sensor::getInterface() const noexcept {
  return _interface;
}

std::future<Sensor::AcquisitionResult> Sensor::measure(std::uint8_t sequence_number) {
  std::future<AcquisitionResult> future;
  {
    std::lock_guard<std::mutex> state_lock(_state_mutex);
    std::lock_guard<std::mutex> promise_lock(_promise_mutex);
    _expected_ready_sequence = sequence_number;
    _data_ready              = false;
    future                   = _acquisition_promise.emplace().get_future();
  }
  if (!sendMeasurementRequest(sequence_number)) {
    setDataAvailableReady(false);
  }
  return future;
}

std::future<Sensor::TransferResult> Sensor::fetch(std::optional<std::uint8_t> expected, std::optional<std::uint8_t> pending) {
  std::future<TransferResult> future;
  {
    std::lock_guard<std::mutex> state_lock(_state_mutex);
    _state = DeviceState::Ok;
    onClearDataFlag();
    std::lock_guard<std::mutex> promise_lock(_promise_mutex);
    // A ready notice for N+1 means N may already have been replaced.
    // Leave N+1 on the board for the next round. The alternate sequence
    // check below covers a swap racing the transmission request.
    future = _transfer_promise.emplace().get_future();
    if (pending && _data_ready) {
      _transfer_promise->set_value({ false, true });
      _transfer_promise.reset();
      return future;
    }
    _expected_fetch_sequence    = expected;
    _alternate_sequence         = pending;
    _frame_replaced             = false;
    _fetch_requested_at         = std::chrono::steady_clock::now();
    _reported_sequence_mismatch = false;
  }
  if (!sendMeasurementTransmissionRequest()) {
    setMeasurementReady(false);
  }
  return future;
}

std::future<Sensor::TransferResult> Sensor::beginMeasurementWait() {
  std::lock_guard<std::mutex> lock(_promise_mutex);

  _expected_fetch_sequence.reset();
  _alternate_sequence.reset();
  _frame_replaced = false;
  return _transfer_promise.emplace().get_future();
}

void Sensor::setMeasurementReady(bool success) {
  std::lock_guard<std::mutex> lock(_promise_mutex);
  if (_transfer_promise) {
    _transfer_promise->set_value({ success, _frame_replaced });
    _transfer_promise.reset();
  }
}

std::future<Sensor::AcquisitionResult> Sensor::beginDataAvailableWait() {
  std::lock_guard<std::mutex> lock(_promise_mutex);
  _expected_ready_sequence.reset();
  _data_ready = false;
  return _acquisition_promise.emplace().get_future();
}

void Sensor::setDataAvailableReady(bool success) {
  std::lock_guard<std::mutex> lock(_promise_mutex);
  if (_acquisition_promise) {
    _data_ready = success;
    _acquisition_promise->set_value({ success, std::chrono::steady_clock::now() });
    _acquisition_promise.reset();
  }
}

bool Sensor::acceptsDataAvailableResponse(std::uint8_t sequence_number) {
  std::lock_guard<std::mutex> lock(_promise_mutex);
  return _acquisition_promise && (!_expected_ready_sequence || *_expected_ready_sequence == sequence_number);
}

bool Sensor::acceptsMeasurementResponse(std::optional<std::uint8_t> sequence_number) {
  std::unique_lock<std::mutex> lock(_promise_mutex);
  if (!_transfer_promise) {
    return false;
  }
  if (!_expected_fetch_sequence || _expected_fetch_sequence == sequence_number) {
    return true;
  }

  if (_alternate_sequence && sequence_number == _alternate_sequence) {
    _frame_replaced = true;
    return true;
  }
  const auto expected         = *_expected_fetch_sequence;
  const auto elapsed          = std::chrono::steady_clock::now() - _fetch_requested_at;
  const auto level            = _reported_sequence_mismatch ? logger::LogVerbosity::Debug : logger::LogVerbosity::Warning;
  _reported_sequence_mismatch = true;
  lock.unlock();

  std::ostringstream message;
  message << toString(_id.type) << " sensor " << _id.index << " (" << _interface->getID().name << ") rejected measurement response: expected sequence " << static_cast<unsigned>(expected) << ", received "
          << (sequence_number ? std::to_string(*sequence_number) : "untagged") << ", fetch elapsed " << std::fixed << std::setprecision(2) << std::chrono::duration<double, std::milli>(elapsed).count() << " ms.";
  logger::Logger::getInstance()->log(level, message.str());
  return false;
}

void Sensor::cancelDataAvailableWait() {
  std::lock_guard<std::mutex> state_lock(_state_mutex);
  std::lock_guard<std::mutex> promise_lock(_promise_mutex);
  _acquisition_promise.reset();
}

void Sensor::cancelMeasurementWait() {
  std::lock_guard<std::mutex> state_lock(_state_mutex);
  std::lock_guard<std::mutex> promise_lock(_promise_mutex);
  _transfer_promise.reset();
}

void Sensor::resetSensorState() {
  std::lock_guard<std::mutex> state_lock(_state_mutex);
  _state = DeviceState::Ok;

  {
    std::lock_guard<std::mutex> promise_lock(_promise_mutex);
    _acquisition_promise.reset();
    _transfer_promise.reset();
  }

  onResetSensorState();
}

void Sensor::clearDataFlag() {
  std::lock_guard<std::mutex> state_lock(_state_mutex);
  _state = DeviceState::Ok;

  {
    std::lock_guard<std::mutex> promise_lock(_promise_mutex);
    _transfer_promise.reset();
  }

  onClearDataFlag();
}

} // namespace device

} // namespace sensorring

} // namespace eduart
