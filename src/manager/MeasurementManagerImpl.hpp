// Copyright (c) 2026 EduArt Robotik GmbH

/**
 * @file   MeasurementManagerImpl.hpp
 * @author EduArt Robotik GmbH
 * @brief  Implementation of MeasurementManager; holds tick-based scheduler and private members.
 * @date   2025-02-15
 */

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "sensorring/SensorRing.hpp"
#include "sensorring/device/action/ActionQueue.hpp"
#include "sensorring/device/depth/DepthSensor.hpp"
#include "sensorring/device/depth/tmf8829/TMF8829_Device.hpp"
#include "sensorring/device/depth/vl53l8cx/VL53L8CX_Device.hpp"
#include "sensorring/device/light/Light.hpp"
#include "sensorring/device/light/ws2812b/WS2812b_Device.hpp"
#include "sensorring/device/thermal/ThermalSensor.hpp"
#include "sensorring/device/thermal/htpa32/HTPA32_Device.hpp"
#include "sensorring/device/types/Group.hpp"
#include "sensorring/manager/ManagerParams.hpp"
#include "sensorring/manager/ManagerState.hpp"
#include "sensorring/subscription/Publisher.hpp"

#include "SchedulerTypes.hpp"

namespace eduart {

namespace sensorring {

namespace manager {

/**
 * @class MeasurementManagerImpl
 * @brief Implementation of MeasurementManager with tick-based scheduler.
 *
 * The scheduler is driven by a non-blocking state machine. Each call to
 * runPhase() advances the machine by at most one step and returns immediately
 * if the current phase is waiting for I/O or a timer.  This lets the same
 * implementation serve two modes of operation:
 *   - Threaded mode: runWorker() calls runPhase() in a tight loop; a brief
 *     yield prevents busy-spinning during wait phases.
 *   - Spin mode: the caller drives the loop by calling measureSome() at its
 *     own rate (e.g. from a ROS spin callback).
 *
 * Direct ticks request and wait for depth before fetching. Pipelined
 * ticks wait for the previous depth round, trigger the next round and
 * fetch the previous results. Thermal transfers follow depth publication.
 */
class MeasurementManagerImpl {
public:
  MeasurementManagerImpl(ManagerParams params, std::unique_ptr<SensorRing> sensor_ring);
  ~MeasurementManagerImpl() noexcept;

  bool measureSome() noexcept;
  bool startMeasuring() noexcept;
  bool stopMeasuring() noexcept;
  bool isMeasuring() noexcept;

  subscription::Subscription subscribeToStateChanges(std::function<void(ManagerState state)> callback);

  ManagerState getManagerState() const noexcept;
  ManagerParams getParams() const noexcept;

  device::Group<device::DepthSensor> depthSensors() const noexcept;
  device::Group<device::ThermalSensor> thermalSensors() const noexcept;
  device::Group<device::Light> lights() const noexcept;

  SensorRing* getRing() const noexcept;

private:
  friend struct MeasurementManagerTest;
  explicit MeasurementManagerImpl(ManagerParams params);

  enum class Phase {
    // Initialization sequence
    init,
    reset_sensors,
    reset_sensors_wait, ///< Non-blocking delay after hardware reset (2 s).
    sync_lights,
    configure_interfaces,
    configure_devices,
    pre_loop_init,

    // Tick-based measurement loop (each sub-phase returns immediately when waiting)
    tick_wait_pending, ///< Promote any previous pipelined depth round.
    tick_wait_depth,   ///< Wait for direct acquisitions.
    tick_wait_thermal, ///< Wait for thermal after publishing depth.
    tick_request,      ///< Trigger due acquisitions.
    tick_fetch_next,   ///< Request one transfer per idle interface.
    tick_fetch_wait,   ///< Poll active transfers independently.
    tick_actions,      ///< Execute actuator actions and skip elapsed tick slots.
    tick_sleep,        ///< Non-blocking wait until next tick boundary.

    // Measurement error recovery
    error_meas_enter, ///< Log and notify; decide whether to attempt repair.
    error_meas_retry, ///< Reset sensor state and fire a fresh request.
    error_meas_wait,  ///< Poll data-available futures before fetching recovery frames.

    // Communication error recovery
    error_comm_enter,  ///< Log and notify; check for interface errors.
    error_comm_repair, ///< Call repairInterface() for all faulty buses.
    error_comm_wait,   ///< Non-blocking inter-attempt delay (250 ms).

    shutdown
  };

  static constexpr double FALLBACK_LOOP_RATE_HZ = 10.0;

  /// Advance the state machine by one step. Returns true if the phase made
  /// progress (transitioned), false if it is still waiting (caller may yield).
  bool runPhase();
  std::chrono::steady_clock::duration computeWorkerIdleWait() const noexcept;
  void runWorker() noexcept;

  // Tick sub-steps
  bool pollAcquisitions(TransferPass pass);
  struct FetchTarget {
    SensorGroupSchedule* group;
    device::Sensor* sensor;
    std::optional<unsigned int> buffered_sequence{};
  };
  struct InterfaceFetch {
    std::vector<FetchTarget> order;
    std::size_t next = 0;
    std::future<device::Sensor::TransferResult> active;
    std::chrono::steady_clock::time_point deadline{};
  };

  void buildFetchOrder();
  void startFetches(TransferPass pass);
  void launchNextFetches();
  bool pollActiveFetches();
  void updatePipeline();
  void logPipelineMode(const std::string& reason) const;
  void finishFetches();
  void requestMeasurements(bool thermal_only = false);
  void requestGroup(SensorGroupSchedule& group, unsigned int sequence);

  void advanceTick();
  void recordCycleOutcomes(SensorGroupSchedule& group, SensorGroupSchedule::CycleOutcomes outcomes);
  void updateCycleWarning(SensorGroupSchedule& group, std::chrono::steady_clock::time_point now);
  void handleFrameFailure(SensorGroupSchedule& group, const char* operation, bool abandoned);
  void clearPendingMeasurements();
  void notifyState(ManagerState state);

  void buildSchedule();
  bool isGroupDue(const SensorGroupSchedule& group) const;

  const ManagerParams _params;
  std::atomic<ManagerState> _manager_state;
  Phase _phase;
  std::unique_ptr<SensorRing> _sensor_ring;

  // Scheduler state
  double _base_rate_hz;
  std::chrono::duration<double> _tick_period;
  std::chrono::time_point<std::chrono::steady_clock> _next_tick_time;
  unsigned long _tick_count;
  // Continue across retries and board resets, independently of tick scheduling.
  unsigned int _depth_sequence   = 0;
  unsigned int _thermal_sequence = 0;
  std::vector<SensorGroupSchedule> _schedule;
  std::atomic<bool> _is_running;

  std::chrono::steady_clock::time_point _cycle_monitor_started;
  std::vector<InterfaceFetch> _interfaces;
  DepthPipeline _pipeline;
  bool _calibration_tick = false;
  TransferPass _pass     = TransferPass::Depth;
  std::chrono::steady_clock::time_point _fetch_started{};
  bool _hard_limit_exceeded                   = false;
  bool _recovery_fetch                        = false;
  bool _board_reset_attempted                 = false;
  unsigned int _measurement_recovery_attempts = 0;

  // Deadline used by non-blocking wait phases (_phase_deadline) and error recovery.
  std::chrono::time_point<std::chrono::steady_clock> _phase_deadline;
  unsigned int _error_attempts;
  bool _repair_success;

  std::thread _worker_thread;
  mutable std::mutex _worker_wait_mutex;
  std::condition_variable _worker_wait_cv;

  subscription::Publisher<const ManagerState> _state_publisher;

  // Typed device vectors — abstract interfaces for public API
  std::vector<device::DepthSensor*> _depth_sensors;
  std::vector<device::ThermalSensor*> _thermal_sensors;
  std::vector<device::Light*> _lights;

  // Concrete device vectors — for internal CAN bus operations
  std::vector<device::VL53L8CX_Device*> _vl53l8cx_devices;
  std::vector<device::TMF8829_Device*> _tmf8829_devices;
  std::vector<device::HTPA32_Device*> _htpa32_devices;

  // Centrally managed action queue
  std::unique_ptr<ActionQueue> _action_queue;
};

} // namespace manager

} // namespace sensorring

} // namespace eduart
