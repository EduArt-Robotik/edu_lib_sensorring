// Copyright (c) 2026 EduArt Robotik GmbH

/**
 * @file   ManagerParams.hpp
 * @author EduArt Robotik GmbH
 * @brief  Parameter structure for the MeasurementManager.
 * @date   2026-02-19
 */

#pragma once

#include <chrono>

namespace eduart {

namespace sensorring {

namespace manager {

/**
 * @struct ManagerParams
 * @brief Parameter structure of the MeasurementManager. The MeasurementManager
 * handles the timing and communication of the whole system by running the
 * measurement state machine. One measurement manager manages exactly one sensor ring.
 */
struct ManagerParams {
  /// @brief Timeout for a measurement-ready wait or each individual sensor transfer.
  std::chrono::milliseconds timeout = std::chrono::milliseconds(1000);

  /// @brief If set to true, attempt recovery after an error escalates.
  /// When set to false, the MeasurementManager shuts down on escalation.
  bool repair_errors = true;

  /// @brief Warn when a sensor group falls this fraction below its scheduled measurement rate.
  /// Set to zero to shut down on the first missed slot or failed frame.
  double rate_shortfall_warning_fraction = 0.1;

  /// @brief Rolling observation window for the missed-cycle warning.
  std::chrono::milliseconds missed_cycle_warning_window = std::chrono::seconds(10);

  /// @brief Number of consecutive acquisition or transfer failures in a sensor group before escalation.
  unsigned int consecutive_frame_failures_before_recovery = 3;
};

} // namespace manager

} // namespace sensorring

} // namespace eduart