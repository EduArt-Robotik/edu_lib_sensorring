#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <cmath>
#include <stdexcept>
#include <string>
#include <vector>

#include "interface/ComInterface.hpp"
#include "manager/MeasurementManagerImpl.hpp"
#include "sensorring/SensorBus.hpp"
#include "sensorring/logger/Logger.hpp"

namespace eduart::sensorring::manager {
namespace {

class NullComInterface : public eduart::sensorring::com::ComInterface {
public:
  std::vector<std::string> events;
  NullComInterface()
      : ComInterface(eduart::sensorring::com::ComInterfaceID{}) {}
  bool send(eduart::sensorring::com::ComEndpoint, std::uint8_t, const std::vector<std::uint8_t>&) override { return true; }
  bool openInterface() override { return true; }
  bool closeInterface() override { return true; }
  bool repairInterface() override { return true; }

protected:
  bool listener() override { return true; }
};

template <class Base, class Params> struct ControlledSensor : Base {
  template <class... Args>
  ControlledSensor(Args&&... args)
      : Base(std::forward<Args>(args)...) {}
  Params params{};
  int acquisitions = 0, requests = 0, publications = 0;
  bool send_ok = true;
  std::vector<int> acquisitionCountsAtFetch;
  const Params& getParams() const override { return params; }
  std::uint8_t lastRequest = 0;
  std::optional<std::uint8_t> accepted;
  void record(const std::string& action, std::optional<std::uint8_t> sequence = std::nullopt) {
    auto& events = static_cast<NullComInterface*>(this->_interface)->events;
    events.push_back(action + " " + std::to_string(this->getDeviceID().index) + (sequence ? " " + std::to_string(*sequence) : ""));
  }
  void publishMeasurement() override {
    record("publish", accepted);
    ++publications;
    Base::publishMeasurement();
  }
  void comCallback(com::ComEndpoint, std::uint8_t, const std::vector<std::uint8_t>&) override {}
  bool sendMeasurementRequest(std::uint8_t sequence) override {
    lastRequest = sequence;
    record("measure", sequence);
    ++acquisitions;
    return true;
  }
  bool sendMeasurementTransmissionRequest() override {
    // The transmission request itself carries no sequence byte.
    record("fetch");
    acquisitionCountsAtFetch.push_back(acquisitions);
    ++requests;
    return send_ok;
  }
  void ready() { ready(lastRequest); }
  void ready(std::uint8_t sequence) {
    std::lock_guard<std::mutex> lock(this->_state_mutex);
    record("ready", sequence);
    if (this->acceptsDataAvailableResponse(sequence)) {
      this->setDataAvailableReady(true);
    }
  }
  void respond(std::optional<std::uint8_t> sequence = 0, bool ok = true) {
    std::lock_guard<std::mutex> lock(this->_state_mutex);
    record("data", sequence);
    if (this->acceptsMeasurementResponse(sequence)) {
      accepted = sequence;
      this->setMeasurementReady(ok);
    }
  }
};

using Depth = ControlledSensor<device::DepthSensor, device::DepthSensorParams>;
struct Thermal : ControlledSensor<device::ThermalSensor, device::ThermalSensorParams> {
  using ControlledSensor::ControlledSensor;
  bool startCalibration(unsigned int) override { return false; }
  bool stopCalibration() override { return false; }
};
} // namespace

struct MeasurementManagerTest {
  using Phase = MeasurementManagerImpl::Phase;
  NullComInterface bus, other;
  Depth a, b;
  Depth e{
    device::DeviceID{ device::DeviceType::VL53L8CX, 2 },
    &other, com::ComEndpoint{},
    device::DepthSensorConfig{ 45, 45, 8, 8 }
  };
  Thermal c, d;
  MeasurementManagerImpl manager;
  explicit MeasurementManagerTest(ManagerParams params = {})
      : a(device::DeviceID{ device::DeviceType::VL53L8CX, 0 }, &bus, com::ComEndpoint{}, device::DepthSensorConfig{ 45, 45, 8, 8 })
      , b(device::DeviceID{ device::DeviceType::VL53L8CX, 1 }, &bus, com::ComEndpoint{}, device::DepthSensorConfig{ 45, 45, 8, 8 })
      , c(device::DeviceID{ device::DeviceType::HTPA32, 0 }, &bus, com::ComEndpoint{})
      , d(device::DeviceID{ device::DeviceType::HTPA32, 1 }, &bus, com::ComEndpoint{})
      , manager(params) {
    manager._tick_period = std::chrono::seconds(60);
    manager._sensor_ring = std::make_unique<SensorRing>(std::vector<std::unique_ptr<SensorBus> >{});
    manager._schedule.resize(2);
    group(0).type    = device::DeviceType::VL53L8CX;
    group(0).sensors = { &a, &b };
    group(1).type    = device::DeviceType::HTPA32;
    group(1).sensors = { &c, &d };
    group(1).divisor = 2;
    manager._phase   = Phase::tick_wait_pending;
  }
  SensorGroupSchedule& group(int i) { return manager._schedule[i]; }
  void steps(int count) {
    while (count--)
      REQUIRE(manager.measureSome());
  }
  void buildOrder() { manager.buildFetchOrder(); }
  // Exercise the real phase transitions. Only advance the sleep deadline.
  void until(Phase phase) {
    for (int i = 0; i < 16 && manager._phase != phase; ++i) {
      if (manager._phase == Phase::tick_sleep) {
        manager._next_tick_time = std::chrono::steady_clock::now();
      }
      REQUIRE(manager.measureSome());
    }
    REQUIRE(manager._phase == phase);
  }
  void start(bool pipeline = false) {
    buildOrder();
    manager._phase = Phase::pre_loop_init;
    steps(1);
    if (pipeline) {
      for (unsigned int i = 0; i < DepthPipeline::startup_rounds; ++i) {
        manager._pipeline.observe(std::chrono::seconds(50), std::chrono::seconds(20), manager._tick_period);
      }
      manager._cycle_monitor_started = manager._next_tick_time;
    }
    steps(2);
  }
  bool monitoring() const { return manager._cycle_monitor_started.has_value(); }
  void recordOutcomes(std::chrono::milliseconds elapsed, unsigned long completed, unsigned long skipped, unsigned long failed) {
    const auto now = manager._cycle_monitor_started.value() + elapsed;
    manager.recordCycleOutcomes(group(0), { now, completed, skipped, failed });
    manager.updateCycleWarning(group(0), now);
  }
  void nextTick() {
    until(Phase::tick_sleep);
    manager._next_tick_time = std::chrono::steady_clock::now();
    steps(3);
  }
  void setDepthSequence(unsigned int sequence) { manager._depth_sequence = sequence; }
  void depthOnly() { manager._schedule.resize(1); }
  void expire(std::size_t index = 0) { manager._interfaces.at(index).deadline = {}; }
  auto deadline(std::size_t index) { return manager._interfaces.at(index).deadline; }
  bool pipelined() const { return manager._pipeline.enabled(); }
  void setPeriod(std::chrono::milliseconds period) { manager._tick_period = period; }
  void simulateOverrun() { manager._next_tick_time -= std::chrono::seconds(90); }
  void simulateTransfer(std::chrono::milliseconds duration) { manager._fetch_started -= duration; }
};

using namespace std::chrono_literals;

TEST_CASE("Startup timing averages cover all five direct rounds") {
  DepthPipeline policy;
  for (int i = 0; i < 5; ++i) {
    policy.observe(58ms + i * 1ms, 26ms + i * 2ms, 100ms);
  }
  CHECK(policy.directRateHz() > 11.11);
  CHECK(policy.directRateHz() < 11.12);
  CHECK(policy.pipelinedRateHz() > 16.66);
  CHECK(policy.pipelinedRateHz() < 16.67);
}

TEST_CASE("Pipelined rate estimates use the longer phase of each startup round") {
  DepthPipeline policy;
  for (unsigned int i = 0; i < DepthPipeline::startup_rounds; ++i) {
    policy.observe(i % 2 ? 57ms : 65ms, i % 2 ? 65ms : 57ms, 71ms);
  }
  CHECK(std::round(policy.directRateHz() * 10) == 82);
  CHECK(std::round(policy.pipelinedRateHz() * 10) == 154);
}

TEST_CASE("Depth pipeline fixes the mode after five complete rounds") {
  DepthPipeline direct, overlap, unsafe;
  for (unsigned int i = 0; i < DepthPipeline::startup_rounds; ++i) {
    direct.observe(60ms, i < 2 ? 10ms : 35ms, 100ms);
    overlap.observe(60ms, i == 0 ? 10ms : 35ms, 100ms);
    unsafe.observe(60ms, 35ms, 100ms, i != 0);
  }
  REQUIRE_FALSE(direct.calibrating());
  REQUIRE_FALSE(direct.enabled());
  REQUIRE(overlap.enabled());
  REQUIRE_FALSE(unsafe.enabled());
  const auto rate = overlap.directRateHz();
  for (int i = 0; i < 10; ++i) {
    direct.observe(60ms, 40ms, 100ms);
    overlap.observe(60ms, 10ms, 100ms, false);
    unsafe.observe(60ms, 40ms, 100ms);
  }
  CHECK_FALSE(direct.enabled());
  CHECK(overlap.enabled());
  CHECK_FALSE(unsafe.enabled());
  CHECK(overlap.directRateHz() == rate);
}

TEST_CASE_METHOD(MeasurementManagerTest, "Slow depth publishes in the acquisition tick without waiting for thermal") {
  start();
  REQUIRE(a.acquisitions == 1);
  REQUIRE(c.acquisitions == 1);
  a.ready();
  steps(3);
  CHECK(a.requests == 0);
  b.ready();
  until(Phase::tick_fetch_wait);
  CHECK(a.acquisitionCountsAtFetch == std::vector<int>{ 1 });
  a.respond(255);
  steps(3);
  CHECK(b.requests == 0);
  a.respond();
  steps(2);
  REQUIRE(b.requests == 1);
  CHECK(a.publications == 0);
  b.respond();
  until(Phase::tick_wait_thermal);
  CHECK(a.publications == 1);
  CHECK(b.publications == 1);
  CHECK(c.requests == 0);
  c.ready();
  d.ready();
  until(Phase::tick_fetch_wait);
  CHECK(c.requests == 1);
  CHECK(d.requests == 0);
  c.respond(std::nullopt);
  steps(2);
  CHECK(d.requests == 1);
  d.respond(std::nullopt);
  nextTick();
  CHECK(c.publications == 1);
  CHECK(c.acquisitions == 1);
  CHECK(a.acquisitions == 2);
}

TEST_CASE_METHOD(MeasurementManagerTest, "All due depth types trigger before any fetch and interfaces advance independently") {
  Depth tmf(device::DeviceID{ device::DeviceType::TMF8829, 3 }, &bus, com::ComEndpoint{}, device::DepthSensorConfig{ 45, 45, 8, 8 });
  group(0).sensors = { &a, &e };
  group(1).type    = device::DeviceType::TMF8829;
  group(1).sensors = { &tmf };
  group(1).divisor = 1;
  start(true);
  a.ready();
  tmf.ready();
  until(Phase::tick_sleep);
  until(Phase::tick_wait_pending);
  steps(3);
  CHECK(a.acquisitions == 1);
  e.ready();
  until(Phase::tick_fetch_wait);
  CHECK(a.requests == 1);
  CHECK(e.requests == 1);
  CHECK(tmf.requests == 0);
  REQUIRE(bus.events.size() >= 3);
  CHECK(bus.events[bus.events.size() - 3] == "measure 0 1");
  CHECK(bus.events[bus.events.size() - 2] == "measure 3 1");
  CHECK(bus.events.back() == "fetch 0");
  const auto otherDeadline = deadline(1);
  a.respond();
  steps(2);
  CHECK(tmf.requests == 1);
  CHECK(deadline(1) == otherDeadline);
  tmf.respond();
  steps(3);
  CHECK(tmf.publications == 0);
  e.respond();
  until(Phase::tick_sleep);
  CHECK(tmf.publications == 1);
  CHECK(e.publications == 1);
}

TEST_CASE_METHOD(MeasurementManagerTest, "Thermal requests on an idle interface wait for all depth publications") {
  group(0).sensors = { &e };
  start();
  c.ready();
  d.ready();
  e.ready();
  until(Phase::tick_fetch_wait);
  CHECK(e.requests == 1);
  CHECK(c.requests == 0);
  e.respond();
  steps(2);
  REQUIRE(e.publications == 1);
  until(Phase::tick_fetch_wait);
  CHECK(c.requests == 1);
}

TEST_CASE_METHOD(MeasurementManagerTest, "Startup timing enables overlap even when subsequent rounds are faster") {
  depthOnly();
  group(0).sensors = { &a };
  setPeriod(100ms);
  std::vector<std::string> messages;
  auto subscription = logger::Logger::getInstance()->subscribe([&](logger::LogVerbosity level, const std::string& msg) {
    if (level == logger::LogVerbosity::Info && (msg.find("Depth pipelining") == 0 || msg.find("Estimated rate ") == 0)) {
      messages.push_back(msg);
    }
  });
  start();
  constexpr int rounds = DepthPipeline::startup_rounds;
  for (int i = 0; i < rounds; ++i) {
    REQUIRE(messages.empty());
    group(0).requested_at -= 65ms;
    a.ready();
    until(Phase::tick_fetch_wait);
    simulateTransfer(35ms);
    a.respond(i);
    nextTick();
    CHECK(a.publications == i + 1);
  }
  REQUIRE(pipelined());
  REQUIRE(messages.size() == 2);
  CHECK(messages[0] == "Depth pipelining enabled");
  CHECK(messages[1].find("Estimated rate ") == 0);
  CHECK(messages[1].find('\n') == std::string::npos);
  CHECK(messages[1].find(" Hz direct, ") != std::string::npos);
  CHECK(messages[1].find(" Hz pipelined, target 10.0 Hz.") != std::string::npos);
  CHECK(a.acquisitions == rounds + 1);
  CHECK(a.requests == rounds);
  constexpr int total = rounds + 8;
  for (int i = rounds; i < total; ++i) {
    group(0).requested_at -= 40ms;
    a.ready();
    nextTick();
    until(Phase::tick_fetch_wait);
    REQUIRE(a.acquisitions == i + 2);
    a.respond(i);
    until(Phase::tick_sleep);
  }
  CHECK(pipelined());
  CHECK(messages.size() == 2);
  CHECK(a.publications == total);
}

TEST_CASE("The fifth successful sample can arrive on the final calibration attempt") {
  DepthPipeline policy;
  for (unsigned int i = 0; i < DepthPipeline::max_attempts - DepthPipeline::startup_rounds; ++i) {
    policy.recordFailure();
  }
  for (unsigned int i = 0; i < DepthPipeline::startup_rounds; ++i) {
    REQUIRE(policy.calibrating());
    policy.observe(60ms, 40ms, 100ms);
  }
  CHECK_FALSE(policy.calibrating());
  CHECK(policy.enabled());
}

TEST_CASE_METHOD(MeasurementManagerTest, "Failed common rounds bound calibration and start a fresh watchdog window") {
  depthOnly();
  group(0).sensors        = { &a };
  const bool last_success = GENERATE(true, false);
  int warnings            = 0;
  auto subscription       = logger::Logger::getInstance()->subscribe([&](logger::LogVerbosity level, const std::string& msg) {
    if (level == logger::LogVerbosity::Warning && msg.find("Depth pipelining disabled") == 0) {
      ++warnings;
    }
  });
  start();
  for (unsigned int i = 0; i < DepthPipeline::max_attempts; ++i) {
    REQUIRE_FALSE(monitoring());
    a.ready();
    until(Phase::tick_fetch_wait);
    simulateOverrun();
    a.respond(i, i % 3 == (last_success ? 0u : 1u));
    nextTick();
  }
  REQUIRE(monitoring());
  CHECK_FALSE(pipelined());
  CHECK(warnings == 1);
  CHECK(a.publications == (last_success ? 4 : 3));
  CHECK(group(0).cycle_outcomes.empty());
  a.ready();
  until(Phase::tick_fetch_wait);
  simulateOverrun();
  a.respond(a.lastRequest);
  until(Phase::tick_sleep);
  CHECK(group(0).cycle_totals.completed == 1);
  CHECK(group(0).cycle_totals.skipped == 1);
  CHECK(group(0).cycle_totals.failed == 0);
}

TEST_CASE("Rate warnings require a full window after calibration and clear after recovery") {
  ManagerParams params;
  params.missed_cycle_warning_window     = 10s;
  params.rate_shortfall_warning_fraction = 0.1;
  MeasurementManagerTest t(params);
  t.depthOnly();
  t.group(0).sensors = { &t.a };
  t.start();
  for (unsigned int i = 0; i < DepthPipeline::startup_rounds; ++i) {
    t.a.ready();
    t.until(MeasurementManagerTest::Phase::tick_fetch_wait);
    t.a.respond(i);
    t.nextTick();
  }
  REQUIRE(t.monitoring());
  t.recordOutcomes(9s, 17, 2, 1);
  CHECK_FALSE(t.group(0).cycle_warning_active);
  t.recordOutcomes(10s, 1, 0, 0);
  CHECK(t.group(0).cycle_warning_active);
  t.recordOutcomes(11s, 19, 0, 0);
  CHECK(t.group(0).cycle_warning_active);
  t.recordOutcomes(20s, 1, 0, 0);
  CHECK_FALSE(t.group(0).cycle_warning_active);
}

TEST_CASE("The hard limit still rejects a failed calibration frame") {
  ManagerParams params;
  params.rate_shortfall_warning_fraction = 0.0;
  MeasurementManagerTest t(params);
  t.depthOnly();
  t.group(0).sensors = { &t.a };
  t.start();
  t.a.ready();
  t.until(MeasurementManagerTest::Phase::tick_fetch_wait);
  t.a.respond(0, false);
  t.steps(2);
  CHECK_FALSE(t.manager.measureSome());
  CHECK(t.manager.getManagerState() == ManagerState::Shutdown);
}

TEST_CASE_METHOD(MeasurementManagerTest, "Thermal-only schedules start the rate watchdog immediately") {
  depthOnly();
  group(0).type    = device::DeviceType::HTPA32;
  group(0).sensors = { &c };
  start();
  REQUIRE(monitoring());
  c.ready();
  until(Phase::tick_fetch_wait);
  simulateOverrun();
  c.respond();
  until(Phase::tick_sleep);
  CHECK(group(0).cycle_totals.skipped == 1);
}

TEST_CASE("Direct startup logs once and the hard slot limit starts after calibration") {
  ManagerParams params;
  params.rate_shortfall_warning_fraction = 0.0;
  MeasurementManagerTest t(params);
  using Phase = MeasurementManagerTest::Phase;
  t.depthOnly();
  t.group(0).sensors = { &t.a };
  int decisions      = 0;
  auto subscription  = logger::Logger::getInstance()->subscribe([&](logger::LogVerbosity level, const std::string& msg) {
    if (level == logger::LogVerbosity::Info && msg == "Depth pipelining disabled")
      ++decisions;
  });
  t.start();
  for (unsigned int i = 0; i < DepthPipeline::startup_rounds; ++i) {
    t.a.ready();
    t.until(Phase::tick_fetch_wait);
    t.simulateOverrun();
    t.a.respond(i);
    t.nextTick();
  }
  REQUIRE(decisions == 1);
  t.a.ready();
  t.until(Phase::tick_fetch_wait);
  t.simulateOverrun();
  t.a.respond(DepthPipeline::startup_rounds);
  t.until(Phase::tick_sleep);
  CHECK_FALSE(t.manager.measureSome());
  CHECK(decisions == 1);
}

TEST_CASE_METHOD(MeasurementManagerTest, "An unsafe last transfer offset prevents pipelining even under rate pressure") {
  depthOnly();
  setPeriod(100ms);
  start();
  for (unsigned int i = 0; i < DepthPipeline::startup_rounds + 2; ++i) {
    group(0).requested_at -= 50ms;
    a.ready();
    b.ready();
    until(Phase::tick_fetch_wait);
    simulateTransfer(60ms);
    a.respond(i);
    steps(2);
    b.respond(i);
    nextTick();
    CHECK_FALSE(pipelined());
  }
}

TEST_CASE_METHOD(MeasurementManagerTest, "A valid early result survives wraparound and is published only with its own round") {
  depthOnly();
  setDepthSequence(255);
  start(true);
  a.ready();
  b.ready();
  nextTick();
  until(Phase::tick_fetch_wait);
  a.respond(255);
  steps(2);
  a.ready();
  b.ready();
  b.respond(0);
  nextTick();
  CHECK(pipelined());
  CHECK(a.publications == 0);
  CHECK(b.publications == 0);
  CHECK(group(0).consecutive_failures == 1);
  until(Phase::tick_fetch_wait);
  a.respond(0);
  until(Phase::tick_sleep);
  CHECK(b.requests == 1);
  CHECK(b.publications == 1);
  CHECK(a.publications == 1);
  CHECK(b.accepted == 0);
  CHECK(group(0).consecutive_failures == 0);
  CHECK(a.lastRequest == 1);
}

TEST_CASE_METHOD(MeasurementManagerTest, "An isolated transfer failure drops one group and allows subsequent measurements") {
  depthOnly();
  group(0).sensors = { &a };
  start();
  a.ready();
  SECTION("timeout") {
    until(Phase::tick_fetch_wait);
    expire();
  }
  SECTION("broken promise") {
    until(Phase::tick_fetch_wait);
    a.cancelMeasurementWait();
  }
  SECTION("failed send") {
    a.send_ok = false;
    until(Phase::tick_fetch_wait);
    a.send_ok = true;
  }
  SECTION("invalid response") {
    until(Phase::tick_fetch_wait);
    a.respond(0, false);
  }
  until(Phase::tick_sleep);
  CHECK(a.publications == 0);
  CHECK(group(0).consecutive_failures == 1);
  CHECK(group(0).request_blocked_until == std::chrono::steady_clock::time_point{});
  nextTick();
  a.ready();
  until(Phase::tick_fetch_wait);
  a.respond(1);
  until(Phase::tick_sleep);
  CHECK(a.publications == 1);
  CHECK(group(0).consecutive_failures == 0);
}

TEST_CASE("Escalation drains other interfaces and verifies the recovery transfer before resuming") {
  ManagerParams params;
  params.consecutive_frame_failures_before_recovery = 1;
  MeasurementManagerTest t(params);
  using Phase = MeasurementManagerTest::Phase;
  t.depthOnly();
  t.group(0).sensors = { &t.a, &t.e };
  t.start(true);
  t.a.ready();
  t.e.ready();
  t.nextTick();
  t.until(Phase::tick_fetch_wait);
  t.expire();
  t.steps(4);
  CHECK(t.a.acquisitions == 2);
  t.e.respond();
  t.until(Phase::error_meas_retry);
  CHECK(t.manager.getManagerState() == ManagerState::Error);
  CHECK(t.group(0).request_blocked_until == std::chrono::steady_clock::time_point{});
  t.steps(1);
  t.a.ready();
  t.e.ready();
  t.until(Phase::tick_fetch_wait);
  t.a.respond(2);
  t.e.respond(2);
  CHECK(t.manager.getManagerState() == ManagerState::Error);
  t.until(Phase::tick_sleep);
  CHECK(t.manager.getManagerState() == ManagerState::Running);
  CHECK(t.a.publications == 1);
  CHECK(t.pipelined());
}
TEST_CASE_METHOD(MeasurementManagerTest, "Ready before a late fetch leaves the next result on the board") {
  depthOnly();
  start(true);
  a.ready();
  b.ready();
  nextTick();
  until(Phase::tick_fetch_wait);
  b.ready();
  a.respond(0);
  a.ready();
  until(Phase::tick_sleep);
  CHECK(b.requests == 0);
  CHECK(pipelined());
  nextTick();
  until(Phase::tick_fetch_wait);
  a.respond(1);
  steps(2);
  REQUIRE(b.requests == 1);
  b.respond(1);
  until(Phase::tick_sleep);
  CHECK(b.publications == 1);
  CHECK(a.publications == 1);
}

TEST_CASE_METHOD(MeasurementManagerTest, "Combined depth never pairs an incomplete round with the next one") {
  Depth tmf(device::DeviceID{ device::DeviceType::TMF8829, 3 }, &other, com::ComEndpoint{}, device::DepthSensorConfig{ 45, 45, 8, 8 });
  group(0).sensors = { &a };
  group(1).type    = device::DeviceType::TMF8829;
  group(1).sensors = { &tmf };
  group(1).divisor = 1;
  device::Group<device::DepthSensor> sensors({ &a, &tmf });
  std::vector<std::pair<unsigned int, unsigned int> > frames;
  auto subscription = sensors.subscribeAll([&](const auto& frame) {
    frames.emplace_back(frame.at(0).header.frame_id, frame.at(1).header.frame_id);
  });

  setDepthSequence(254);
  start();
  for (unsigned int round = 254; round <= 257; ++round) {
    const auto wire = static_cast<std::uint8_t>(round);
    REQUIRE(a.lastRequest == wire);
    REQUIRE(tmf.lastRequest == wire);
    a.ready();
    tmf.ready();
    until(Phase::tick_fetch_wait);
    a.respond(wire, round != 255);
    tmf.respond(wire);
    nextTick();
  }
  CHECK(a.publications == 3);
  CHECK(tmf.publications == 4);
  const std::vector<std::pair<unsigned int, unsigned int> > expected{
    { 254, 254 },
    { 256, 256 },
    { 257, 257 }
  };
  CHECK(frames == expected);
}

TEST_CASE_METHOD(MeasurementManagerTest, "Mixed depth rates preserve common calibration rounds despite overruns") {
  Depth tmf(device::DeviceID{ device::DeviceType::TMF8829, 3 }, &other, com::ComEndpoint{}, device::DepthSensorConfig{ 45, 45, 8, 8 });
  group(0).sensors = { &a };
  group(0).divisor = 3;
  group(1).type    = device::DeviceType::TMF8829;
  group(1).divisor = 1;
  group(1).sensors = { &tmf };
  device::Group<device::DepthSensor> sensors({ &a, &tmf });
  std::vector<unsigned int> frames;
  auto subscription = sensors.subscribeAll([&](const auto& frame) {
    CHECK(frame.at(0).header.frame_id == frame.at(1).header.frame_id);
    frames.push_back(frame.at(0).header.frame_id);
  });
  start();
  for (std::uint8_t round = 0; round < 13; ++round) {
    REQUIRE_FALSE(monitoring());
    simulateOverrun();
    if (round % 3 == 0) {
      REQUIRE(a.lastRequest == round);
      a.ready();
    }
    REQUIRE(tmf.lastRequest == round);
    tmf.ready();
    until(Phase::tick_fetch_wait);
    if (round % 3 == 0) {
      a.respond(round);
    }
    tmf.respond(round);
    nextTick();
  }
  REQUIRE(monitoring());
  CHECK(group(0).cycle_outcomes.empty());
  CHECK(group(1).cycle_outcomes.empty());
  CHECK(a.publications == 5);
  CHECK(tmf.publications == 13);
  CHECK(frames == std::vector<unsigned int>{ 0, 3, 6, 9, 12 });
}

TEST_CASE_METHOD(MeasurementManagerTest, "A slower depth type transfers alongside its original peers on the next base tick") {
  Depth tmf(device::DeviceID{ device::DeviceType::TMF8829, 3 }, &other, com::ComEndpoint{}, device::DepthSensorConfig{ 45, 45, 8, 8 });
  group(0).sensors = { &a };
  group(1).type    = device::DeviceType::TMF8829;
  group(1).sensors = { &tmf };
  start(true);
  group(0).requested_at -= 50ms;
  group(1).requested_at -= 50ms;
  a.ready();
  tmf.ready();
  nextTick();
  until(Phase::tick_fetch_wait);
  REQUIRE(a.acquisitions == 2);
  REQUIRE(tmf.acquisitions == 1);
  REQUIRE(tmf.requests == 1);
  a.respond(0);
  tmf.respond(0);
  a.ready();
  nextTick();
  until(Phase::tick_fetch_wait);
  CHECK(tmf.publications == 1);
  CHECK(tmf.acquisitions == 2);
  CHECK(tmf.lastRequest == a.lastRequest);
  CHECK(tmf.requests == 1);
  CHECK(a.acquisitions == 3);
}

TEST_CASE_METHOD(MeasurementManagerTest, "Acquisition timeout clears the wait and a stale notification cannot start a transfer") {
  depthOnly();
  group(0).sensors = { &a };
  start();
  group(0).requested_at -= 2s;
  nextTick();
  CHECK(group(0).consecutive_failures == 1);
  a.ready(0);
  steps(3);
  CHECK(a.requests == 0);
  a.ready(1);
  until(Phase::tick_fetch_wait);
  a.respond(1);
  until(Phase::tick_sleep);
  CHECK(group(0).consecutive_failures == 0);
}

TEST_CASE("Disabled repair still tolerates isolated errors before escalation") {
  ManagerParams params;
  params.consecutive_frame_failures_before_recovery = 2;
  params.repair_errors                              = false;
  MeasurementManagerTest t(params);
  using Phase = MeasurementManagerTest::Phase;
  t.depthOnly();
  t.group(0).sensors = { &t.a };
  t.start();
  t.a.send_ok = false;
  t.a.ready();
  t.nextTick();
  REQUIRE(t.group(0).consecutive_failures == 1);
  t.a.ready();
  t.until(Phase::error_meas_enter);
  CHECK_FALSE(t.manager.measureSome());
  CHECK(t.manager.getManagerState() == ManagerState::Shutdown);
}

TEST_CASE_METHOD(MeasurementManagerTest, "Worker publishes the next frame after a failed transfer without restarting") {
  struct WorkerSensor : Depth {
    using Depth::Depth;
    std::promise<void> published;
    bool sendMeasurementRequest(std::uint8_t sequence) override {
      Depth::sendMeasurementRequest(sequence);
      ready();
      return true;
    }
    bool sendMeasurementTransmissionRequest() override {
      Depth::sendMeasurementTransmissionRequest();
      if (requests == 1) {
        return false;
      }
      respond(lastRequest);
      return true;
    }
    void publishMeasurement() override {
      Depth::publishMeasurement();
      if (publications == 1) {
        published.set_value();
      }
    }
  };
  WorkerSensor sensor(device::DeviceID{ device::DeviceType::VL53L8CX, 0 }, &bus, com::ComEndpoint{}, device::DepthSensorConfig{ 45, 45, 8, 8 });
  depthOnly();
  group(0).sensors = { &sensor };
  setPeriod(20ms);
  buildOrder();
  auto published = sensor.published.get_future();
  REQUIRE(manager.startMeasuring());
  const auto status = published.wait_for(2s);
  REQUIRE(manager.stopMeasuring());
  CHECK(status == std::future_status::ready);
  CHECK(sensor.requests >= 2);
  CHECK(group(0).consecutive_failures == 0);
}

TEST_CASE("Fastest schedule respects group rate limits") {
  std::vector<SensorGroupSchedule> groups(3);
  groups[0].max_rate_hz = 14.0;
  groups[1].max_rate_hz = 10.0;
  groups[2].max_rate_hz = 5.0;
  CHECK(computeScheduleFastest(groups) == 14.0);
  CHECK(groups[0].effective_rate_hz == 14.0);
  CHECK(groups[1].effective_rate_hz == 7.0);
  CHECK(groups[2].divisor == 3);
  groups[0].max_rate_hz = 30.0;
  CHECK(computeScheduleFastest(groups) == 30.0);
  CHECK(groups[1].divisor == 3);
  CHECK(groups[2].divisor == 6);
  groups[0].max_rate_hz = 2.1;
  groups[1].max_rate_hz = 0.7;
  groups[2].max_rate_hz = 0.5;
  CHECK(computeScheduleFastest(groups) == 2.1);
  CHECK(groups[1].divisor == 3);
  CHECK(groups[2].divisor == 5);
}

TEST_CASE("Fractional base rates and limits just below a divisor boundary are preserved") {
  std::vector<SensorGroupSchedule> groups(3);
  groups[0].max_rate_hz = 14.96;
  groups[1].max_rate_hz = 7.48;
  groups[2].max_rate_hz = 7.479;
  CHECK(computeScheduleFastest(groups) == 14.96);
  CHECK(groups[1].divisor == 2);
  CHECK(groups[2].divisor == 3);
  for (const auto& group : groups) {
    CHECK(group.effective_rate_hz <= group.max_rate_hz);
  }
}

TEST_CASE("Unrepresentable rate ratios cannot wrap the scheduler divisor") {
  std::vector<SensorGroupSchedule> groups(2);
  groups[0].max_rate_hz = 15.0;
  groups[1].max_rate_hz = 1e-12;
  CHECK_THROWS_AS(computeScheduleFastest(groups), std::invalid_argument);
}

} // namespace eduart::sensorring::manager
