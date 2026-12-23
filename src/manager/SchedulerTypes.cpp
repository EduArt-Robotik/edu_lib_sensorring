#include "manager/SchedulerTypes.hpp"

namespace eduart {

namespace sensorring {

namespace manager {

bool DepthPipeline::enabled() const noexcept {
  return _enabled;
}

bool DepthPipeline::calibrating() const noexcept {
  return _rounds < startup_rounds;
}

double DepthPipeline::initialRateHz() const noexcept {
  return startup_rounds / _startup_time.count();
}

void DepthPipeline::observe(Duration acquisition, Duration transfer, Duration period, bool safe) {
  const auto serial_time = acquisition + transfer;
  const bool pressure    = serial_time >= period * 0.95;
  if (calibrating()) {
    // Allow one unusually fast sample, but require a safe transfer
    // window in every startup round.
    _startup_time += serial_time;
    _safe &= safe;
    _samples += pressure;
    if (++_rounds == startup_rounds) {
      _enabled = _safe && _samples >= startup_rounds - 1;
      _samples = 0;
    }
    return;
  }
  if (!safe) {
    disable();
    return;
  }
  const bool change = _enabled ? serial_time <= period * 0.80 : pressure;
  _samples          = change ? _samples + 1 : 0;
  if (_samples >= (_enabled ? 8u : 2u)) {
    _enabled = !_enabled;
    _samples = 0;
  }
}

void DepthPipeline::disable() noexcept {
  _enabled = false;
  _samples = 0;
}

TransferPass SensorGroupSchedule::pass() const noexcept {
  return type == device::DeviceType::HTPA32 ? TransferPass::Thermal : TransferPass::Depth;
}

} // namespace manager

} // namespace sensorring

} // namespace eduart
