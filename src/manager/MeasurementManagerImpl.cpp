#include "manager/MeasurementManagerImpl.hpp"

#include "interface/ComInterface.hpp"
#include "sensorring/SensorBus.hpp"
#include "sensorring/board/SensorBoard.hpp"
#include "sensorring/device/Device.hpp"
#include "sensorring/device/light/ws2812b/WS2812b_Device.hpp"
#include "sensorring/logger/Logger.hpp"

using namespace std::chrono_literals;

namespace eduart {

namespace sensorring {

namespace manager {

namespace {

struct FrameStatus {
  bool pending = false;
  bool failed  = false;
};

FrameStatus pollFrame(std::vector<std::future<bool> >& futures) {
  FrameStatus status;
  for (auto& future : futures) {
    if (!future.valid()) {
      continue;
    }
    if (future.wait_for(0s) == std::future_status::ready) {
      status.failed |= !future.get();
    } else {
      status.pending = true;
    }
  }
  return status;
}

} // namespace

MeasurementManagerImpl::MeasurementManagerImpl(ManagerParams params, std::unique_ptr<SensorRing> sensor_ring)
    : _params(params)
    , _manager_state(ManagerState::Uninitialized)
    , _phase(Phase::init)
    , _sensor_ring(std::move(sensor_ring))
    , _base_rate_hz(0.0)
    , _tick_period(0.0)
    , _next_tick_time(std::chrono::steady_clock::now())
    , _tick_count(0)
    , _is_running(false)
    , _phase_deadline(std::chrono::steady_clock::now())
    , _error_attempts(0)
    , _repair_success(false)
    , _action_queue(std::make_unique<ActionQueue>()) {

  if (!_sensor_ring) {
    logger::Logger::getInstance()->log(logger::LogVerbosity::Exception, "MeasurementManager got passed an invalid SensorRing.");
    _phase = Phase::shutdown;
    return;
  }

  if (_sensor_ring->getDevices().empty()) {
    logger::Logger::getInstance()->log(logger::LogVerbosity::Exception, "MeasurementManager got passed an empty SensorRing without any devices.");
    _phase = Phase::shutdown;
    return;
  }

  if (_params.timeout == 0ms) {
    logger::Logger::getInstance()->log(logger::LogVerbosity::Warning, "MeasurementManager got passed a SensorRing timeout parameter of 0.0s");
  } else if (_params.timeout < 200ms) {
    logger::Logger::getInstance()->log(logger::LogVerbosity::Warning, "MeasurementManager got passed a SensorRing timeout parameter of " + std::to_string(_params.timeout.count()) + " ms, which is probably too low");
  }

  if (!std::isfinite(_params.missed_cycle_warning_fraction) || _params.missed_cycle_warning_fraction < 0.0 || _params.missed_cycle_warning_fraction > 1.0 || _params.missed_cycle_warning_window <= 0ms
      || _params.consecutive_frame_failures_before_recovery == 0) {
    logger::Logger::getInstance()->log(logger::LogVerbosity::Exception, "Invalid missed-cycle warning or frame recovery parameters.");
  }

  // Populate typed device vectors via dynamic_cast.
  for (auto* dev : _sensor_ring->getDevices()) {
    if (auto* ds = dynamic_cast<device::DepthSensor*>(dev))
      _depth_sensors.push_back(ds);
    if (auto* ts = dynamic_cast<device::ThermalSensor*>(dev))
      _thermal_sensors.push_back(ts);
    if (auto* lt = dynamic_cast<device::Light*>(dev))
      _lights.push_back(lt);
    if (auto* vl = dynamic_cast<device::VL53L8CX_Device*>(dev))
      _vl53l8cx_devices.push_back(vl);
    if (auto* tmf = dynamic_cast<device::TMF8829_Device*>(dev))
      _tmf8829_devices.push_back(tmf);
    if (auto* ht = dynamic_cast<device::HTPA32_Device*>(dev))
      _htpa32_devices.push_back(ht);
  }

  // Populate action queues for managed operation.
  ActionQueue::setGlobalQueue(_action_queue.get());
  for (auto* dev : _sensor_ring->getDevices()) {
    dev->setQueue(_action_queue.get());
  }

  buildSchedule();

  _manager_state = ManagerState::Initialized;
}

MeasurementManagerImpl::~MeasurementManagerImpl() noexcept {
  stopMeasuring();
}

ManagerParams MeasurementManagerImpl::getParams() const noexcept {
  return _params;
}

/* =======================================================================================
        Schedule computation
==========================================================================================
*/

void MeasurementManagerImpl::buildSchedule() {
  _schedule.clear();

  // Build one group per configured device type.
  if (!_vl53l8cx_devices.empty()) {
    SensorGroupSchedule group;
    group.type = device::DeviceType::VL53L8CX;
    // Group max rate is limited by the slowest sensor in the group.
    group.max_rate_hz = std::numeric_limits<double>::max();
    for (auto* dev : _vl53l8cx_devices) {
      group.max_rate_hz = std::min(group.max_rate_hz, dev->getParams().max_rate_hz);
      group.sensors.push_back(dev); // Adding sensor to the group
    }
    _schedule.push_back(std::move(group));
  }

  if (!_tmf8829_devices.empty()) {
    SensorGroupSchedule group;
    group.type = device::DeviceType::TMF8829;
    // Group max rate is limited by the slowest sensor in the group.
    group.max_rate_hz = std::numeric_limits<double>::max();
    for (auto* dev : _tmf8829_devices) {
      group.max_rate_hz = std::min(group.max_rate_hz, dev->getParams().max_rate_hz);
      group.sensors.push_back(dev);
    }
    _schedule.push_back(std::move(group));
  }

  if (!_htpa32_devices.empty()) {
    SensorGroupSchedule group;
    group.type        = device::DeviceType::HTPA32;
    group.max_rate_hz = std::numeric_limits<double>::max();
    for (auto* dev : _htpa32_devices) {
      group.max_rate_hz = std::min(group.max_rate_hz, dev->getParams().max_rate_hz);
      group.sensors.push_back(dev);
    }
    _schedule.push_back(std::move(group));
  }

  if (_schedule.empty() && !_lights.empty()) {
    logger::Logger::getInstance()->log(logger::LogVerbosity::Warning, "No sensors found in the SensorRing. Only lights will be scheduled.");

    SensorGroupSchedule group;
    group.type        = device::DeviceType::WS2812b;
    group.max_rate_hz = std::numeric_limits<double>::max();
    for (auto* dev : _lights) {
      group.max_rate_hz = std::min(group.max_rate_hz, dev->getParams().max_rate_hz);
    }
    _schedule.push_back(std::move(group));
  }

  _base_rate_hz = computeScheduleFastest(_schedule);
  //_base_rate_hz = computeScheduleCommonMultiple(_schedule);

  if (_base_rate_hz > 0.0) {
    _tick_period = std::chrono::duration<double>(1.0 / _base_rate_hz);
  } else {
    _base_rate_hz = FALLBACK_LOOP_RATE_HZ;
    _tick_period  = std::chrono::duration<double>(1.0 / FALLBACK_LOOP_RATE_HZ);
  }

  logger::Logger::getInstance()->log(logger::LogVerbosity::Info, "Scheduler: base rate = " + std::to_string(_base_rate_hz) + " Hz, tick period = " + std::to_string(_tick_period.count() * 1000.0) + " ms");
  for (const auto& g : _schedule) {
    logger::Logger::getInstance()->log(logger::LogVerbosity::Info, "  Group " + device::toString(g.type) + ": divisor = " + std::to_string(g.divisor) + ", effective rate = " + std::to_string(g.effective_rate_hz) + " Hz");
  }
}

bool MeasurementManagerImpl::isGroupDue(const SensorGroupSchedule& group) const {
  return (_tick_count % group.divisor) == 0;
}

/* =======================================================================================
        Subscriptions
==========================================================================================
*/

subscription::Subscription MeasurementManagerImpl::subscribeToStateChanges(std::function<void(ManagerState state)> callback) {
  return _state_publisher.subscribe(std::move(callback));
}

void MeasurementManagerImpl::notifyState(ManagerState state) {
  _manager_state = state;
  _state_publisher.publish(state);
}

ManagerState MeasurementManagerImpl::getManagerState() const noexcept {
  return _manager_state;
}

/* =======================================================================================
        Start and stop measurements
==========================================================================================
*/

bool MeasurementManagerImpl::measureSome() noexcept {
  if (_is_running) {
    // Worker thread is active — use stopMeasuring() before calling measureSome().
    return false;
  }

  try {
    runPhase();
    if (_phase == Phase::shutdown && _manager_state != ManagerState::Shutdown) {
      runPhase();
    }
    return _phase != Phase::shutdown;
  } catch (const std::exception& e) {
    logger::Logger::getInstance()->log(logger::LogVerbosity::Error, "Caught exception in scheduler: " + std::string(e.what()));
    _phase = Phase::error_comm_enter;
    return false;
  }
}

bool MeasurementManagerImpl::startMeasuring() noexcept {
  if (!_is_running && !_worker_thread.joinable() && _phase != Phase::shutdown) {
    _is_running    = true;
    _worker_thread = std::thread(&MeasurementManagerImpl::runWorker, this);
    notifyState(ManagerState::Running);
    return true;
  }

  return false;
}

bool MeasurementManagerImpl::stopMeasuring() noexcept {
  if (_is_running) {
    _is_running = false;
    _worker_wait_cv.notify_all();
    notifyState(ManagerState::Shutdown);
  }

  if (_worker_thread.joinable()) {
    _worker_thread.join();
    return true;
  }

  return false;
}

bool MeasurementManagerImpl::isMeasuring() noexcept {
  return _is_running;
}

/* =======================================================================================
        Scheduler phases
==========================================================================================
*/

void MeasurementManagerImpl::runWorker() noexcept {
  while (_is_running) {
    try {
      if (!runPhase()) {
        const auto wait_duration = computeWorkerIdleWait();
        if (wait_duration <= std::chrono::steady_clock::duration::zero()) {
          std::this_thread::yield();
          continue;
        }

        std::unique_lock<std::mutex> lock(_worker_wait_mutex);
        _worker_wait_cv.wait_for(lock, wait_duration, [this]() {
          return !_is_running.load();
        });
      }
    } catch (const std::exception& e) {
      logger::Logger::getInstance()->log(logger::LogVerbosity::Error, "Caught exception in scheduler: " + std::string(e.what()));
      _phase = Phase::error_comm_enter;
    }
  }
}

std::chrono::steady_clock::duration MeasurementManagerImpl::computeWorkerIdleWait() const noexcept {
  using clock = std::chrono::steady_clock;

  static constexpr auto kMinPollWait    = std::chrono::milliseconds(1);
  static constexpr auto kMaxTimerWait   = std::chrono::milliseconds(10);
  static constexpr auto kImmediateRetry = clock::duration::zero();

  const auto now = clock::now();

  auto clampTimerWait = [&](const clock::time_point deadline) -> clock::duration {
    if (deadline <= now) {
      return kImmediateRetry;
    }
    const auto remaining = deadline - now;
    return std::min(remaining, std::chrono::duration_cast<clock::duration>(kMaxTimerWait));
  };

  switch (_phase) {
  case Phase::reset_sensors_wait:
  case Phase::error_comm_wait:
    return clampTimerWait(_phase_deadline);

  case Phase::tick_sleep:
    return clampTimerWait(_next_tick_time);

  case Phase::tick_wait_pending:
  case Phase::tick_fetch_wait:
  case Phase::error_meas_wait:
  case Phase::error_meas_retry:
    // Futures may complete at any time; keep polls frequent but do not spin.
    return std::chrono::duration_cast<clock::duration>(kMinPollWait);

  default:
    return kImmediateRetry;
  }
}

bool MeasurementManagerImpl::runPhase() {
  if (_hard_limit_exceeded) {
    _phase = Phase::shutdown;
  }
  switch (_phase) {

    /* =============================================
      Initialization sequence
    ============================================= */

  case Phase::init: {
    logger::Logger::getInstance()->log(logger::LogVerbosity::Info, "Initializing MeasurementManager scheduler");
    _phase = Phase::reset_sensors;
    return true;
  }

  case Phase::reset_sensors: {
    logger::Logger::getInstance()->log(logger::LogVerbosity::Info, "Resetting all connected sensors");
    clearPendingMeasurements();
    board::SensorBoard::resetBoards();
    _phase_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    _phase          = Phase::reset_sensors_wait;
    return true;
  }

  case Phase::reset_sensors_wait: {
    if (std::chrono::steady_clock::now() < _phase_deadline) {
      return false;
    }
    _phase = Phase::sync_lights;
    return true;
  }

  case Phase::sync_lights: {
    logger::Logger::getInstance()->log(logger::LogVerbosity::Info, "Synchronizing lights");
    device::WS2812b_Device::syncLight();
    _phase = Phase::configure_interfaces;
    return true;
  }

  case Phase::configure_interfaces: {
    logger::Logger::getInstance()->log(logger::LogVerbosity::Info, "Configuring interfaces after reset");

    bool success = true;
    for (const auto& bus : _sensor_ring->getSensorBuses()) {
      success &= bus->getInterface()->configure();
    }

    if (success) {
      _phase = Phase::configure_devices;
    } else {
      logger::Logger::getInstance()->log(logger::LogVerbosity::Error, "Failed to configure at least one interface after reset.");
      _phase = Phase::shutdown;
    }
    return true;
  }

  case Phase::configure_devices: {
    logger::Logger::getInstance()->log(logger::LogVerbosity::Info, "Configuring devices after reset");

    bool success = true;
    for (auto bus : _sensor_ring->getSensorBuses()) {
      for (auto board : bus->getSensorBoards()) {
        success &= board->configure();
        if (!success)
          break;
      }
    }

    if (success) {
      _phase = Phase::pre_loop_init;
    } else {
      logger::Logger::getInstance()->log(logger::LogVerbosity::Error, "Failed to configure at least one device after reset.");
      _phase = Phase::shutdown;
    }
    return true;
  }

  case Phase::pre_loop_init: {
    logger::Logger::getInstance()->log(logger::LogVerbosity::Info, "Starting measurement loop.");
    _tick_count     = 0;
    _next_tick_time = std::chrono::steady_clock::now();

    if (_cycle_monitor_started == std::chrono::steady_clock::time_point{}) {
      _cycle_monitor_started = _next_tick_time;
    }
    if (_board_reset_attempted) {
      _phase = Phase::error_meas_retry;
    } else {
      notifyState(ManagerState::Running);
      _phase_deadline = _next_tick_time + _params.timeout;
      _phase          = Phase::tick_wait_pending;
    }
    return true;
  }

    /* =============================================
      Tick-based measurement loop
    ============================================= */

  case Phase::tick_wait_pending: {
    if (!pollAcquisitions(false)) {
      return _phase != Phase::tick_wait_pending || _hard_limit_exceeded;
    }
    _phase = Phase::tick_request;
    return true;
  }

  case Phase::tick_request: {
    // Acquire the next frame while fetching the previous one.
    requestMeasurements();
    if (!_hard_limit_exceeded) {
      startFetches();
    }
    return true;
  }

  case Phase::tick_fetch_wait: {
    const auto now              = std::chrono::steady_clock::now();
    const bool deadline_expired = now >= _phase_deadline;
    bool waiting                = false;
    for (auto& group : _schedule) {
      if (group.fetch_futures.empty()) {
        continue;
      }

      const auto status = pollFrame(group.fetch_futures);
      if (status.pending && !status.failed && !deadline_expired) {
        waiting = true;
        continue;
      }

      if (status.pending) {
        for (auto* sensor : group.sensors) {
          sensor->cancelMeasurementWait();
        }
      }

      group.last_fetch_duration = now - _fetch_started;
      group.fetch_futures.clear();
      group.has_fetch_ready = false;
      if (status.failed || status.pending) {
        handleFrameFailure(group, status.failed ? "fetch" : "fetch timeout", status.pending);
        if (_phase != Phase::tick_fetch_wait || _hard_limit_exceeded) {
          return true;
        }
        continue;
      }

      // Keep the failure count until the group completes a normal pipelined fetch.
      if (!_recovery_fetch) {
        group.consecutive_failures = 0;
      }
      recordCycleOutcomes(group, { now, 1, 0, 0 });
      for (auto* sensor : group.sensors) {
        if (_fetching_thermal) {
          static_cast<device::ThermalSensor*>(sensor)->publishMeasurement();
        } else {
          static_cast<device::DepthSensor*>(sensor)->publishMeasurement();
        }
      }
    }

    if (waiting) {
      return false;
    }
    if (!_fetching_thermal) {
      _fetching_thermal = true;
      launchFetchBatch();
      if (_phase == Phase::tick_fetch_wait) {
        return true;
      }
    }

    if (_recovery_fetch) {
      _recovery_fetch = false;
      logger::Logger::getInstance()->log(logger::LogVerbosity::Info, "Measurement restart succeeded after " + std::to_string(_measurement_recovery_attempts) + " attempt(s). Recovery frames fetched successfully.");
      notifyState(ManagerState::Running);
    }
    if (std::none_of(_schedule.begin(), _schedule.end(), [](const auto& group) {
          return group.consecutive_failures != 0;
        })) {
      _measurement_recovery_attempts = 0;
      _board_reset_attempted         = false;
    }
    _phase = Phase::tick_actions;
    return true;
  }

  case Phase::tick_actions: {
    _action_queue->processAll();

    advanceTick();

    _phase = Phase::tick_sleep;
    return true;
  }

  case Phase::tick_sleep: {
    if (std::chrono::steady_clock::now() < _next_tick_time) {
      return false;
    }

    // Set the data-wait deadline for the upcoming tick_wait_pending phase.
    _phase_deadline = std::chrono::steady_clock::now() + _params.timeout;
    _phase          = Phase::tick_wait_pending;
    return true;
  }

    /* =============================================
      Measurement error recovery
    ============================================= */

  case Phase::error_meas_enter: {
    logger::Logger::getInstance()->log(logger::LogVerbosity::Error, "Measurement error handler called.");
    notifyState(ManagerState::Error);

    if (!_params.repair_errors) {
      logger::Logger::getInstance()->log(logger::LogVerbosity::Info, "Shutting down: parameter \"repair_errors\" is false.");
      _phase = Phase::shutdown;
      return true;
    }

    logger::Logger::getInstance()->log(logger::LogVerbosity::Info, "Attempting to restart measurements.");
    _phase = Phase::error_meas_retry;
    return true;
  }

  case Phase::error_meas_retry: {
    if (_measurement_recovery_attempts >= 10) {
      if (_board_reset_attempted) {
        logger::Logger::getInstance()->log(logger::LogVerbosity::Error, "Measurement recovery failed again after a board reset. Shutting down.");
        _phase = Phase::shutdown;
      } else {
        logger::Logger::getInstance()->log(logger::LogVerbosity::Error, "Measurement recovery failed after 10 attempts. Resetting all sensors.");
        _measurement_recovery_attempts = 0;
        _board_reset_attempted         = true;
        _phase                         = Phase::reset_sensors;
      }
      return true;
    }

    clearPendingMeasurements();
    const auto now = std::chrono::steady_clock::now();
    for (const auto& group : _schedule) {
      if (now < group.request_blocked_until) {
        return false;
      }
    }
    _tick_count = 0;
    requestMeasurements();
    ++_measurement_recovery_attempts;

    _phase_deadline = std::chrono::steady_clock::now() + _params.timeout;
    _phase          = Phase::error_meas_wait;
    return true;
  }

  case Phase::error_meas_wait: {
    if (!pollAcquisitions(true)) {
      return _phase != Phase::error_meas_wait;
    }

    _next_tick_time = std::chrono::steady_clock::now();
    _recovery_fetch = true;
    startFetches();
    return true;
  }

    /* =============================================
      Communication error recovery
    ============================================= */

  case Phase::error_comm_enter: {
    logger::Logger::getInstance()->log(logger::LogVerbosity::Error, "Communication error handler called.");
    notifyState(ManagerState::Error);

    if (!_params.repair_errors) {
      logger::Logger::getInstance()->log(logger::LogVerbosity::Info, "Shutting down: parameter \"repair_errors\" is false.");
      _phase = Phase::shutdown;
      return true;
    }

    bool has_error = false;
    for (const auto& bus : _sensor_ring->getSensorBuses()) {
      has_error |= bus->getInterface()->hasError();
    }

    if (!has_error) {
      // No interface error found — nothing to repair; resume the measurement loop.
      logger::Logger::getInstance()->log(logger::LogVerbosity::Info, "No communication error found on any interface. Resuming.");
      _tick_count     = 0;
      _next_tick_time = std::chrono::steady_clock::now();
      clearPendingMeasurements();
      if (_hard_limit_exceeded) {
        return true;
      }
      notifyState(ManagerState::Running);
      _phase_deadline = std::chrono::steady_clock::now() + _params.timeout;
      _phase          = Phase::tick_wait_pending;
      return true;
    }

    logger::Logger::getInstance()->log(logger::LogVerbosity::Info, "Communication error detected. Attempting to restart affected interfaces.");
    _error_attempts = 0;
    _repair_success = false;
    _phase          = Phase::error_comm_repair;
    return true;
  }

  case Phase::error_comm_repair: {
    if (_error_attempts >= 40) {
      logger::Logger::getInstance()->log(logger::LogVerbosity::Error, "Communication repair failed after " + std::to_string(_error_attempts) + " attempt(s). Please check the interfaces.");
      _phase = Phase::shutdown;
      return true;
    }

    // Attempt one repair pass over all faulty interfaces.
    _repair_success = true;
    for (const auto& bus : _sensor_ring->getSensorBuses()) {
      auto interface = bus->getInterface();
      if (interface->hasError()) {
        try {
          _repair_success &= interface->repairInterface();
        } catch (const std::runtime_error&) {
          _repair_success = false;
        }
      }
    }
    _error_attempts++;

    _phase_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
    _phase          = Phase::error_comm_wait;
    return true;
  }

  case Phase::error_comm_wait: {
    if (std::chrono::steady_clock::now() < _phase_deadline) {
      return false;
    }

    if (_repair_success) {
      logger::Logger::getInstance()->log(logger::LogVerbosity::Info, "Communication repair succeeded after " + std::to_string(_error_attempts) + " attempt(s).");
      _tick_count     = 0;
      _next_tick_time = std::chrono::steady_clock::now();
      clearPendingMeasurements();
      if (_hard_limit_exceeded) {
        return true;
      }
      notifyState(ManagerState::Running);
      _phase_deadline = std::chrono::steady_clock::now() + _params.timeout;
      _phase          = Phase::tick_wait_pending;
    } else {
      _phase = Phase::error_comm_repair;
    }
    return true;
  }

    /* =============================================
      Shutdown
    ============================================= */

  case Phase::shutdown: {
    if (_manager_state == ManagerState::Shutdown) {
      _is_running = false;
      return true;
    }
    logger::Logger::getInstance()->log(logger::LogVerbosity::Error, "Shutting down scheduler.");
    notifyState(ManagerState::Shutdown);
    _is_running = false;
    return true;
  }
  }

  return true;
}

/* =======================================================================================
        Tick sub-steps
==========================================================================================
*/

bool MeasurementManagerImpl::pollAcquisitions(bool recovering) {
  const auto now = std::chrono::steady_clock::now();
  bool waiting   = false;
  for (auto& group : _schedule) {
    if (!group.has_pending_request || !isGroupDue(group) || now < group.request_blocked_until) {
      continue;
    }

    const auto status = pollFrame(group.measurement_futures);
    if (status.pending && !status.failed && now < _phase_deadline) {
      waiting = true;
      continue;
    }

    group.measurement_futures.clear();
    group.has_pending_request = false;
    if (status.failed || status.pending) {
      for (auto* sensor : group.sensors) {
        sensor->cancelDataAvailableWait();
      }
      handleFrameFailure(group, status.failed ? "acquisition" : "acquisition timeout", status.pending && group.type == device::DeviceType::HTPA32);
      if (_phase == Phase::error_meas_wait) {
        _phase = Phase::error_meas_retry;
      }
      if (recovering || _phase != Phase::tick_wait_pending || _hard_limit_exceeded) {
        return false;
      }
    } else {
      group.fetch_sequence  = group.pending_sequence;
      group.has_fetch_ready = true;
    }
  }
  return !waiting;
}

void MeasurementManagerImpl::startFetches() {
  _fetching_thermal = false;
  launchFetchBatch();
  if (_phase != Phase::tick_fetch_wait) {
    _fetching_thermal = true;
    launchFetchBatch();
  }
}

void MeasurementManagerImpl::launchFetchBatch() {
  _fetch_started = std::chrono::steady_clock::now();
  bool launched  = false;
  for (auto& group : _schedule) {
    if (!group.has_fetch_ready || (group.type == device::DeviceType::HTPA32) != _fetching_thermal) {
      continue;
    }
    for (auto* sensor : group.sensors) {
      group.fetch_futures.emplace_back(_fetching_thermal ? sensor->fetch() : sensor->fetch(group.fetch_sequence));
    }
    launched = true;
  }

  _phase          = launched ? Phase::tick_fetch_wait : Phase::tick_actions;
  _phase_deadline = std::chrono::steady_clock::now() + _params.timeout;
}

void MeasurementManagerImpl::requestMeasurements() {
  const auto now = std::chrono::steady_clock::now();
  for (auto& group : _schedule) {
    if (!isGroupDue(group) || group.sensors.empty()) {
      continue;
    }
    if (now < group.request_blocked_until || group.has_pending_request) {
      recordCycleOutcomes(group, { now, 0, 1, 0 });
      if (_hard_limit_exceeded) {
        return;
      }
      continue;
    }

    group.pending_sequence    = group.measurement_sequence++;
    group.has_pending_request = true;
    for (auto* sensor : group.sensors) {
      group.measurement_futures.emplace_back(sensor->measure(group.pending_sequence));
    }
  }
}

void MeasurementManagerImpl::clearPendingMeasurements() {
  _recovery_fetch = false;
  const auto now  = std::chrono::steady_clock::now();
  for (auto& group : _schedule) {
    if (!group.has_pending_request && !group.has_fetch_ready) {
      continue;
    }

    // A retry can abandon operations from groups other than the one that failed.
    const auto abandoned = static_cast<unsigned long>(group.has_pending_request) + static_cast<unsigned long>(group.has_fetch_ready);
    recordCycleOutcomes(group, { now, 0, 0, abandoned });
    if ((group.type == device::DeviceType::HTPA32 && group.has_pending_request) || (group.type != device::DeviceType::TMF8829 && !group.fetch_futures.empty())) {
      group.request_blocked_until = now + _params.timeout;
    }
    for (auto* sensor : group.sensors) {
      sensor->resetSensorState();
    }
    group.measurement_futures.clear();
    group.fetch_futures.clear();
    group.has_pending_request = false;
    group.has_fetch_ready     = false;
  }
}

void MeasurementManagerImpl::handleFrameFailure(SensorGroupSchedule& group, const char* operation, bool abandoned) {
  const auto now = std::chrono::steady_clock::now();
  ++group.consecutive_failures;
  recordCycleOutcomes(group, { now, 0, 0, 1 });

  if (abandoned && group.type != device::DeviceType::TMF8829) {
    // HTPA32 and empty frames from older VL53L8CX firmware are untagged.
    group.request_blocked_until = now + _params.timeout;
  }

  const auto& buses              = _sensor_ring->getSensorBuses();
  const bool communication_error = std::any_of(buses.begin(), buses.end(), [](const auto& bus) {
    return bus->getInterface()->hasError();
  });
  const bool escalate            = communication_error || _recovery_fetch || group.consecutive_failures >= _params.consecutive_frame_failures_before_recovery;
  logger::Logger::getInstance()->log(escalate ? logger::LogVerbosity::Error : logger::LogVerbosity::Debug, device::toString(group.type) + " " + operation + " failed (" + std::to_string(group.consecutive_failures) + " consecutive).");

  if (communication_error) {
    _phase = Phase::error_comm_enter;
  } else if (_recovery_fetch) {
    _phase = Phase::error_meas_retry;
  } else if (escalate) {
    _phase = Phase::error_meas_enter;
  }
}

void MeasurementManagerImpl::advanceTick() {
  using Clock       = std::chrono::steady_clock;
  const auto period = std::max(Clock::duration{ 1 }, std::chrono::duration_cast<Clock::duration>(_tick_period));
  const auto now    = Clock::now();
  ++_tick_count;
  _next_tick_time += period;

  if (now > _next_tick_time) {
    const auto late    = now - _next_tick_time;
    const auto skipped = static_cast<unsigned long>((late - Clock::duration{ 1 }) / period + 1);
    for (auto& group : _schedule) {
      if (group.sensors.empty()) {
        continue;
      }
      const auto offset = (group.divisor - _tick_count % group.divisor) % group.divisor;
      if (offset < skipped) {
        recordCycleOutcomes(group, { now, 0, 1 + (skipped - 1 - offset) / group.divisor, 0 });
      }
    }
    _tick_count += skipped;
    _next_tick_time += period * skipped;
  }

  for (auto& group : _schedule) {
    updateCycleWarning(group, now);
  }
}

void MeasurementManagerImpl::recordCycleOutcomes(SensorGroupSchedule& group, SensorGroupSchedule::CycleOutcomes outcomes) {
  if (_params.missed_cycle_warning_fraction == 0.0) {
    if (!_hard_limit_exceeded && (outcomes.skipped || outcomes.failed)) {
      _hard_limit_exceeded = true;
      logger::Logger::getInstance()->log(logger::LogVerbosity::Error, device::toString(group.type) + " missed a measurement slot with the hard cycle limit enabled. Shutting down.");
    }
    return;
  }
  group.cycle_outcomes.push_back(outcomes);
  group.cycle_totals.completed += outcomes.completed;
  group.cycle_totals.skipped += outcomes.skipped;
  group.cycle_totals.failed += outcomes.failed;
}

void MeasurementManagerImpl::updateCycleWarning(SensorGroupSchedule& group, std::chrono::steady_clock::time_point now) {
  auto& totals      = group.cycle_totals;
  auto& outcomes    = group.cycle_outcomes;
  const auto window = _params.missed_cycle_warning_window;
  while (!outcomes.empty() && now - outcomes.front().time > window) {
    const auto& expired = outcomes.front();
    totals.completed -= expired.completed;
    totals.skipped -= expired.skipped;
    totals.failed -= expired.failed;
    outcomes.pop_front();
  }

  const auto missed = totals.skipped + totals.failed;
  const auto slots  = totals.completed + missed;
  if (slots < 20 || now - _cycle_monitor_started < window) {
    return;
  }

  const double fraction = static_cast<double>(missed) / slots;
  if (group.cycle_warning_active) {
    // Use a lower threshold to clear the warning.
    group.cycle_warning_active = fraction > std::min(0.02, _params.missed_cycle_warning_fraction / 2.0);
  } else if (fraction > _params.missed_cycle_warning_fraction) {
    group.cycle_warning_active = true;
    const double achieved_rate = totals.completed / std::chrono::duration<double>(window).count();
    logger::Logger::getInstance()->log(
        logger::LogVerbosity::Warning, device::toString(group.type) + " missed " + std::to_string(100.0 * fraction) + "% of measurement slots (" + std::to_string(totals.skipped) + " skipped, " + std::to_string(totals.failed)
                                           + " failed). Achieved " + std::to_string(achieved_rate) + " Hz against a scheduled " + std::to_string(group.effective_rate_hz) + " Hz. Last fetch took "
                                           + std::to_string(std::chrono::duration<double, std::milli>(group.last_fetch_duration).count()) + " ms.");
  }
}

/* =======================================================================================
        Typed device accessors
==========================================================================================
*/

device::Group<device::DepthSensor> MeasurementManagerImpl::depthSensors() const noexcept {
  return device::Group<device::DepthSensor>(_depth_sensors);
}

device::Group<device::ThermalSensor> MeasurementManagerImpl::thermalSensors() const noexcept {
  return device::Group<device::ThermalSensor>(_thermal_sensors);
}

device::Group<device::Light> MeasurementManagerImpl::lights() const noexcept {
  return device::Group<device::Light>(_lights);
}

SensorRing* MeasurementManagerImpl::getRing() const noexcept {
  return _sensor_ring.get();
}

} // namespace manager

} // namespace sensorring

} // namespace eduart
