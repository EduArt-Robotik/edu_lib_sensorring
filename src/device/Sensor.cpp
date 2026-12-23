#include "sensorring/device/Sensor.hpp"

#include <iomanip>
#include <sstream>

#include "interface/ComInterface.hpp"
#include "sensorring/logger/Logger.hpp"

namespace eduart {

namespace sensorring {

namespace device {

template <typename Result> template <typename T> std::future<T> Sensor::Pending<Result>::begin() {
  return _promise.template emplace<std::promise<T> >().get_future();
}

template <typename Result> bool Sensor::Pending<Result>::active() const {
  return !std::holds_alternative<std::monostate>(_promise);
}

template <typename Result> void Sensor::Pending<Result>::reset() {
  _promise.template emplace<std::monostate>();
}

template <typename Result> void Sensor::Pending<Result>::complete(Result result) {
  if (auto* simple = std::get_if<std::promise<bool> >(&_promise)) {
    simple->set_value(result.success);
  } else if (auto* detailed = std::get_if<std::promise<Result> >(&_promise)) {
    detailed->set_value(result);
  }
  reset();
}

Sensor::Sensor(DeviceID id, com::ComInterface* interface, com::ComEndpoint target)
    : Device(id, interface, target)
    , _state(DeviceState::Undefined) {
}

Sensor::~Sensor() = default;

const com::ComInterface* Sensor::getInterface() const noexcept {
  return _interface;
}

std::future<bool> Sensor::measure(std::uint8_t sequence_number) {
  return measureImpl<bool>(sequence_number);
}

std::future<Sensor::AcquisitionResult> Sensor::acquire(std::uint8_t sequence_number) {
  return measureImpl<AcquisitionResult>(sequence_number);
}

template <typename T> std::future<T> Sensor::measureImpl(std::uint8_t sequence_number) {
  std::future<T> future;
  {
    std::lock_guard<std::mutex> state_lock(_state_mutex);
    std::lock_guard<std::mutex> promise_lock(_promise_mutex);
    _expected_ready_sequence = sequence_number;
    _data_ready              = false;
    future                   = _data_available_promise.begin<T>();
  }
  if (!sendMeasurementRequest(sequence_number)) {
    setDataAvailableReady(false);
  }
  return future;
}

std::future<bool> Sensor::fetch() {
  return fetchImpl<bool>(std::nullopt);
}

std::future<bool> Sensor::fetch(std::uint8_t sequence_number) {
  return fetchImpl<bool>(sequence_number);
}

std::future<Sensor::TransferResult> Sensor::transfer(std::optional<std::uint8_t> expected, std::optional<std::uint8_t> pending) {
  return fetchImpl<TransferResult>(expected, pending);
}

template <typename T> std::future<T> Sensor::fetchImpl(std::optional<std::uint8_t> sequence_number, std::optional<std::uint8_t> pending) {
  std::future<T> future;
  {
    std::lock_guard<std::mutex> state_lock(_state_mutex);
    _state = DeviceState::Ok;
    onClearDataFlag();
    std::lock_guard<std::mutex> promise_lock(_promise_mutex);
    // A ready notice for N+1 means N may already have been replaced.
    // Leave N+1 on the board for the next round. The alternate sequence
    // check below covers a swap racing the transmission request.
    future = _measurement_promise.begin<T>();
    if (pending && _data_ready) {
      _measurement_promise.complete({ false, true });
      return future;
    }
    _expected_fetch_sequence    = sequence_number;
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

std::future<bool> Sensor::beginMeasurementWait() {
  std::lock_guard<std::mutex> lock(_promise_mutex);

  _expected_fetch_sequence.reset();
  _alternate_sequence.reset();
  _frame_replaced = false;
  return _measurement_promise.begin<bool>();
}

void Sensor::setMeasurementReady(bool success) {
  std::lock_guard<std::mutex> lock(_promise_mutex);
  _measurement_promise.complete({ success, _frame_replaced });
}

std::future<bool> Sensor::beginDataAvailableWait() {
  std::lock_guard<std::mutex> lock(_promise_mutex);
  _expected_ready_sequence.reset();
  _data_ready = false;
  return _data_available_promise.begin<bool>();
}

void Sensor::setDataAvailableReady(bool success) {
  std::lock_guard<std::mutex> lock(_promise_mutex);
  if (_data_available_promise.active()) {
    _data_ready = success;
    _data_available_promise.complete({ success, std::chrono::steady_clock::now() });
  }
}

bool Sensor::acceptsDataAvailableResponse(std::uint8_t sequence_number) {
  std::lock_guard<std::mutex> lock(_promise_mutex);
  return _data_available_promise.active() && (!_expected_ready_sequence || *_expected_ready_sequence == sequence_number);
}

bool Sensor::acceptsUntaggedMeasurementResponse() {
  std::lock_guard<std::mutex> lock(_promise_mutex);
  return _measurement_promise.active();
}

bool Sensor::acceptsMeasurementResponse(std::optional<std::uint8_t> sequence_number) {
  std::unique_lock<std::mutex> lock(_promise_mutex);
  if (!_measurement_promise.active()) {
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
  _data_available_promise.reset();
}

void Sensor::cancelMeasurementWait() {
  std::lock_guard<std::mutex> state_lock(_state_mutex);
  std::lock_guard<std::mutex> promise_lock(_promise_mutex);
  _measurement_promise.reset();
}

void Sensor::resetSensorState() {
  std::lock_guard<std::mutex> state_lock(_state_mutex);
  _state = DeviceState::Ok;

  {
    std::lock_guard<std::mutex> promise_lock(_promise_mutex);
    _data_available_promise.reset();
    _measurement_promise.reset();
  }

  onResetSensorState();
}

void Sensor::clearDataFlag() {
  std::lock_guard<std::mutex> state_lock(_state_mutex);
  _state = DeviceState::Ok;

  {
    std::lock_guard<std::mutex> promise_lock(_promise_mutex);
    _measurement_promise.reset();
  }

  onClearDataFlag();
}

} // namespace device

} // namespace sensorring

} // namespace eduart
