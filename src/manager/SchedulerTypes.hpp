// Copyright (c) 2026 EduArt Robotik GmbH

/**
 * @file   SchedulerTypes.hpp
 * @author EduArt Robotik GmbH
 * @brief  Types and helpers for the tick-based measurement scheduler.
 * @date   2026-05-04
 */

#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <deque>
#include <future>
#include <vector>

#include "sensorring/device/DeviceType.hpp"
#include "sensorring/device/Sensor.hpp"

namespace eduart {

namespace sensorring {

namespace manager {

enum class TransferPass {
  Depth,
  Thermal
};

/**
 * @class DepthPipeline
 * @brief Select a common acquisition mode for all depth sensor types.
 *
 * Use five successful rounds within ten attempts. Otherwise keep direct mode.
 */
class DepthPipeline {
public:
  using Duration = std::chrono::duration<double>;

  static constexpr unsigned int startup_rounds = 5;
  static constexpr unsigned int max_attempts   = 10;

  /**
   * @brief Check whether acquisition overlaps the previous transfer.
   * @return @c true if depth pipelining is enabled.
   */
  bool enabled() const noexcept;

  /**
   * @brief Check whether the initial timing observations are still in progress.
   * @return @c true while more startup samples are needed and attempts remain.
   */
  bool calibrating() const noexcept;

  /**
   * @brief Check whether the startup rate estimates are available.
   * @return @c true if all five successful rounds were observed.
   */
  bool hasRateEstimates() const noexcept;

  /**
   * @brief Estimate the direct measurement rate from the startup rounds.
   * @pre All five startup samples have been collected.
   * @return Estimated depth rate in Hz.
   */
  double directRateHz() const noexcept;

  /**
   * @brief Estimate the depth rate assuming acquisition and transfer fully overlap.
   * @pre All five startup samples have been collected.
   * @return Theoretical pipelined depth rate in Hz.
   */
  double pipelinedRateHz() const noexcept;

  /**
   * @brief Record a complete startup round. Further observations are ignored after calibration.
   * @param[in] acquisition Longest acquisition duration across depth groups.
   * @param[in] transfer    Elapsed time for the depth transfer pass.
   * @param[in] period      Scheduled base tick period.
   * @param[in] safe        Whether all groups met the transfer timing margin.
   */
  void observe(Duration acquisition, Duration transfer, Duration period, bool safe = true);

  /**
   * @brief Count a failed round in which all depth groups were due.
   */
  void recordFailure() noexcept;

private:
  unsigned int _attempts = 0;
  Duration _startup_direct_time{};
  Duration _startup_pipelined_time{};
  bool _enabled                 = false;
  bool _safe                    = true;
  unsigned int _rounds          = 0;
  unsigned int _pressure_rounds = 0;
};

/**
 * @struct SensorGroupSchedule
 * @brief Scheduling parameters for one group of sensors (same DeviceType).
 *
 * Sensors of the same type share a rate group. The divisor determines how
 * many base ticks pass between measurements.
 */
struct SensorGroupSchedule {
  SensorGroupSchedule()                                 = default;
  SensorGroupSchedule(SensorGroupSchedule&&)            = default;
  SensorGroupSchedule& operator=(SensorGroupSchedule&&) = default;

  /// Device type this group represents.
  device::DeviceType type = device::DeviceType::Undefined;

  /**
   * @brief Get the transfer pass for this sensor group.
   * @return The depth or thermal pass selected by the device type.
   */
  TransferPass pass() const noexcept;

  /// Integer divisor: group fires every N-th base tick.
  unsigned int divisor = 1;

  /// Maximum hardware rate of this group (Hz). Determined by the slowest sensor in the group.
  double max_rate_hz = 0.0;

  /// Effective rate after divisor is applied: base_rate / divisor.
  double effective_rate_hz = 0.0;

  struct CycleOutcomes {
    std::chrono::steady_clock::time_point time;
    unsigned long completed = 0;
    unsigned long skipped   = 0;
    unsigned long failed    = 0;
  };

  std::deque<CycleOutcomes> cycle_outcomes;
  CycleOutcomes cycle_totals{};
  bool cycle_warning_active = false;
  std::chrono::steady_clock::duration last_fetch_duration{};

  bool fetch_failed    = false;
  bool fetch_abandoned = false;
  std::chrono::steady_clock::time_point requested_at{};
  std::chrono::steady_clock::duration acquisition_duration{};
  std::chrono::steady_clock::duration earliest_ready{};
  std::chrono::steady_clock::duration last_request_offset{};
  unsigned int consecutive_failures = 0;
  /// Earliest time to request another operation after abandoning an untagged response.
  std::chrono::steady_clock::time_point request_blocked_until{};

  unsigned int pending_sequence = 0;
  unsigned int fetch_sequence   = 0;
  std::vector<device::Sensor*> sensors;
  std::vector<std::shared_future<device::Sensor::AcquisitionResult> > measurement_futures;

  /// A measurement has been requested and data is expected (waiting for completion).
  bool has_pending_request = false;

  /// Data from a completed measurement is ready to be fetched from the devices.
  bool has_fetch_ready = false;
};

/**
 * @brief Compute the base tick rate using the fastest sensor group as reference.
 *
 * The fastest group's max_rate_hz becomes the base tick rate.
 * Choose the smallest integer divisor that respects each group's maximum.
 *
 * @param[in,out] groups  Groups with max_rate_hz filled in. Divisor and effective_rate_hz are computed.
 * @return Base tick rate in Hz, or zero when no positive rate is configured.
 * @throws std::invalid_argument If the required divisor cannot be represented.
 */
double computeScheduleFastest(std::vector<SensorGroupSchedule>& groups);

/**
 * @brief Compute the base tick rate by finding the best common multiple.
 *
 * Searches for the best base rate ≤ max_tick_hz that minimises the total
 * relative deviation between each group's target rate and its effective rate
 * (base / integer_divisor). Candidates are integer multiples of each target
 * rate — these are the only values that can produce zero error for a group.
 *
 * @param[in,out] groups  Groups with max_rate_hz filled in. Divisor and effective_rate_hz are computed.
 * @param[in] max_tick_hz Maximum allowable base tick rate (default 100 Hz).
 * @return Base tick rate in Hz (tenths precision).
 */
inline double computeScheduleCommonMultiple(std::vector<SensorGroupSchedule>& groups, double max_tick_hz = 100.0) {
  if (groups.empty()) {
    return 0.0;
  }

  // Collect max rates for all groups.
  std::vector<double> targets;
  targets.reserve(groups.size());
  for (auto& g : groups) {
    if (g.max_rate_hz > 0.0) {
      targets.push_back(g.max_rate_hz);
    }
  }

  if (targets.empty()) {
    return 0.0;
  }

  // Generate candidate base rates: integer multiples of each target rate, up to max_tick_hz.
  std::vector<double> candidates;
  for (double t : targets) {
    for (unsigned int k = 1; k * t <= max_tick_hz + 0.05; ++k) {
      double candidate = std::round(k * t * 10.0) / 10.0;
      if (candidate > 0.0 && candidate <= max_tick_hz) {
        candidates.push_back(candidate);
      }
    }
  }

  if (candidates.empty()) {
    candidates.push_back(std::round(*std::max_element(targets.begin(), targets.end()) * 10.0) / 10.0);
  }

  // Remove duplicates.
  std::sort(candidates.begin(), candidates.end());
  candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());

  // Score each candidate: sum of relative errors across all groups.
  auto scoreCandidate = [&](double base) -> double {
    double total_error = 0.0;
    for (double t : targets) {
      unsigned int divisor = std::max(1u, static_cast<unsigned int>(std::round(base / t)));
      double effective     = base / static_cast<double>(divisor);
      double rel_error     = std::abs(effective - t) / t;
      total_error += rel_error;
    }
    return total_error;
  };

  // Find the candidate with lowest total error. On ties, prefer lower base rate.
  double best_rate  = candidates.front();
  double best_score = scoreCandidate(best_rate);

  for (double c : candidates) {
    double score = scoreCandidate(c);
    if (score < best_score - 1e-9) {
      best_score = score;
      best_rate  = c;
    }
  }

  // Assign divisors using the best base rate.
  for (std::size_t i = 0; i < groups.size(); ++i) {
    if (groups[i].max_rate_hz <= 0.0) {
      groups[i].divisor = 1;
    } else {
      groups[i].divisor = std::max(1u, static_cast<unsigned int>(std::round(best_rate / groups[i].max_rate_hz)));
    }
    groups[i].effective_rate_hz = best_rate / static_cast<double>(groups[i].divisor);
  }

  return best_rate;
}

} // namespace manager

} // namespace sensorring

} // namespace eduart
