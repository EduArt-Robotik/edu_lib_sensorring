// Copyright (c) 2026 EduArt Robotik GmbH

/**
 * @file   Sensor.hpp
 * @author EduArt Robotik GmbH
 * @brief  Base class for all sensor devices, adding measurement synchronisation to Device.
 * @date   2026-06-15
 */

#pragma once

#include <chrono>
#include <future>
#include <mutex>
#include <optional>
#include <variant>

#include "sensorring/device/Device.hpp"
#include "sensorring/device/types/DeviceState.hpp"
#include "sensorring/platform/SensorringExport.hpp"

namespace eduart {

namespace sensorring {

namespace device {

/**
 * @class Sensor
 * @brief Base class for all sensor devices in the SensorRing.
 *
 * Extends Device with promise-based measurement synchronisation and
 * sensor state management used by the state machine scheduler.
 */
class SENSORRING_EXPORT Sensor : public Device {
public:
  /**
   * @brief Construct the sensor with identity and communication link.
   * @param[in] id        Device identifier.
   * @param[in] interface Communication interface.
   * @param[in] target    Communication endpoint this device listens to.
   */
  Sensor(DeviceID id, com::ComInterface* interface, com::ComEndpoint target);

  ~Sensor() override;

  /**
   * @struct AcquisitionResult
   * @brief Outcome of a measurement request.
   */
  struct AcquisitionResult {
    bool success;                                   ///< Whether the sensor reported a successful acquisition.
    std::chrono::steady_clock::time_point ready_at; ///< Time the acquisition wait completed.
  };

  /**
   * @struct TransferResult
   * @brief Outcome of a measurement transfer.
   */
  struct TransferResult {
    bool success;  ///< Whether a valid measurement was decoded.
    bool replaced; ///< Whether the next acquisition replaced the requested frame.
  };

  /**
   * @brief Get the communication interface shared by sensors on the same bus.
   * @return Non-owning pointer to the sensor's communication interface.
   */
  const com::ComInterface* getInterface() const noexcept;

  /**
   * @brief Request a measurement and record when the sensor reports completion.
   * @param[in] sequence_number Sequence number sent with the measurement request.
   * @return Future containing the acquisition status and completion time.
   */
  std::future<AcquisitionResult> acquire(std::uint8_t sequence_number);

  /**
   * @brief Request transmission of a completed measurement.
   *
   * If the next acquisition replaces the requested frame during transfer,
   * a successfully decoded replacement is retained for its own round.
   *
   * @param[in] expected Sequence number to check, or @c std::nullopt for an untagged transfer.
   * @param[in] pending Sequence number of the next acquisition, if one is in progress.
   * @return Future reporting whether the transfer succeeded and whether the frame was replaced.
   */
  std::future<TransferResult> transfer(std::optional<std::uint8_t> expected = std::nullopt, std::optional<std::uint8_t> pending = std::nullopt);

  // -- state / measurement synchronisation --
  std::future<bool> measure(std::uint8_t sequence_number);
  std::future<bool> fetch();

  /**
   * @brief Request transmission of a completed measurement and check its sequence number.
   * @param[in] sequence_number Sequence number expected in the response.
   * @return Future that resolves to @c true if the measurement is received successfully.
   */
  std::future<bool> fetch(std::uint8_t sequence_number);

  /// @brief Cancel the pending wait for a data-ready notification.
  void cancelDataAvailableWait();

  /// @brief Cancel the pending wait for a measurement transmission.
  void cancelMeasurementWait();

  /**
   * @brief Begin an asynchronous wait for the next measurement trigger.
   * @return Future that resolves to @c true when the measurement trigger fires, or @c false on shutdown.
   */
  std::future<bool> beginMeasurementWait();

  /**
   * @brief Satisfy the pending measurement-wait future.
   * @param[in] success @c true if the measurement succeeded, @c false on error.
   */
  void setMeasurementReady(bool success);

  /**
   * @brief Begin an asynchronous wait for new data to become available.
   * @return Future that resolves to @c true when data is available, or @c false on shutdown.
   */
  std::future<bool> beginDataAvailableWait();

  /**
   * @brief Satisfy the pending data-available-wait future.
   * @param[in] success @c true if data is ready, @c false on error.
   */
  void setDataAvailableReady(bool success);

  /// @brief Reset the device to its initialised state, clearing all error flags.
  void resetSensorState();

  /// @brief Clear the data-available flag so the device can accept the next measurement cycle.
  void clearDataFlag();

protected:
  virtual bool sendMeasurementRequest(std::uint8_t sequence_number) = 0;
  virtual bool sendMeasurementTransmissionRequest()                 = 0;

  virtual void onResetSensorState() {}
  virtual void onClearDataFlag() {}

  // Receive callbacks must hold _state_mutex when checking responses.
  bool acceptsDataAvailableResponse(std::uint8_t sequence_number);
  bool acceptsUntaggedMeasurementResponse();
  bool acceptsMeasurementResponse(std::optional<std::uint8_t> sequence_number = std::nullopt);

  DeviceState _state;
  mutable std::mutex _state_mutex;

private:
  // The boolean and detailed APIs share a single outstanding wait. Replacing
  // or cancelling a wait breaks the old promise, regardless of its type.
  template <typename Result> class Pending {
  public:
    template <typename T> std::future<T> begin();
    bool active() const;
    void reset();
    void complete(Result result);

  private:
    std::variant<std::monostate, std::promise<bool>, std::promise<Result> > _promise;
  };

  std::mutex _promise_mutex;
  Pending<AcquisitionResult> _data_available_promise;
  Pending<TransferResult> _measurement_promise;

  template <typename T> std::future<T> measureImpl(std::uint8_t sequence_number);
  template <typename T> std::future<T> fetchImpl(std::optional<std::uint8_t> sequence_number, std::optional<std::uint8_t> pending = std::nullopt);
  // Managed transfers can receive the next acquisition if firmware has
  // already replaced the requested frame. Keep the decoded result for that tick.
  std::optional<std::uint8_t> _alternate_sequence;
  bool _frame_replaced = false;
  bool _data_ready     = false;

  std::optional<std::uint8_t> _expected_ready_sequence;
  std::optional<std::uint8_t> _expected_fetch_sequence;
  std::chrono::steady_clock::time_point _fetch_requested_at{};
  bool _reported_sequence_mismatch = false;
};

} // namespace device

} // namespace sensorring

} // namespace eduart
