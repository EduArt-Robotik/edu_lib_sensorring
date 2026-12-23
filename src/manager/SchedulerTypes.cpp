#include "manager/SchedulerTypes.hpp"

#include <limits>
#include <stdexcept>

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

double computeScheduleFastest(std::vector<SensorGroupSchedule>& groups) {
  // Find the fastest max_rate — this becomes the base tick rate.
  double base_rate = 0.0;
  for (const auto& g : groups) {
    base_rate = std::max(base_rate, g.max_rate_hz);
  }

  if (base_rate <= 0.0) {
    return 0.0;
  }

  // Compute integer divisors.
  for (auto& g : groups) {
    if (g.max_rate_hz <= 0.0) {
      g.divisor = 1;
    } else {
      // Allow one rounding step for decimal multiples such as 2.1 / 0.7.
      const double divisor = std::ceil(std::nextafter(base_rate / g.max_rate_hz, 0.0));
      if (!std::isfinite(divisor) || divisor > std::numeric_limits<unsigned int>::max()) {
        throw std::invalid_argument("Sensor rate ratio exceeds the scheduler divisor range.");
      }
      g.divisor = static_cast<unsigned int>(divisor);
    }
    g.effective_rate_hz = base_rate / static_cast<double>(g.divisor);
  }

  return base_rate;
}

} // namespace manager

} // namespace sensorring

} // namespace eduart
