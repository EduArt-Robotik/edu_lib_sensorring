# Developer Documentation

## Architecture Overview

The Sensor Ring library uses a layered architecture that separates the public
API, internal implementation, and hardware abstraction. It is organized from
high-level measurement management down to individual sensor hardware interfaces.

## Component Hierarchy

The runtime object hierarchy is:

```
SensorRingFactory
    └── SensorRing
        └── SensorBus (one per communication interface)
            └── SensorBoard (one per physical board)
                └── Device

MeasurementManager (public API)
    └── MeasurementManagerImpl (scheduler and state machine)
        └── SensorRing
```

### Component Responsibilities

- **SensorRingFactory**: Configures interfaces and optional board/device expectations, enumerates hardware, and builds a ring.
- **MeasurementManager**: Public measurement-control interface. It can build a ring from a configured factory or take ownership of a pre-built ring.
- **MeasurementManagerImpl**: Internal scheduler and state-machine implementation.
- **SensorRing**: Top-level container that manages multiple sensor buses.
- **SensorBus**: Manages sensor boards on a single communication interface.
- **SensorBoard**: Represents a physical board and owns its configured devices.
- **Device**: Base class for concrete devices, including VL53L8CX, TMF8829, HTPA32, and WS2812b.

## Directory Structure

```
include/sensorring/          # Public API headers
    ├── SensorRingFactory.hpp
    ├── SensorRing.hpp
    ├── SensorBus.hpp
    ├── board/
    ├── device/
    ├── firmware/
    ├── interface/
    ├── logger/
    ├── manager/
    ├── math/
    ├── measurement/
    └── subscription/

src/                         # Implementation
    ├── SensorRing.cpp
    ├── SensorBus.cpp
    ├── SensorRingFactory.cpp
    ├── board/
    ├── device/
    ├── factory/
    ├── firmware/
    ├── interface/
    ├── logger/
    ├── manager/
    ├── math/
    ├── measurement/
    └── utils/
```

## Design Patterns

### Publisher / Subscription Pattern

The library uses a token-based publish-subscribe pattern for decoupled communication:

- **Publisher<Args...>**: A template that allows any component to publish typed events. Subscribers receive a `Subscription` RAII handle — the callback is automatically unregistered when the handle is destroyed.
- **MeasurementManager**: Publishes per-device measurements via typed accessors (`depthSensors()`, `thermalSensors()`, `lights()`) and state changes via `subscribeToStateChanges()`.
- **Logger**: Publishes log messages via `Logger::getInstance()->subscribe()`.
- **Endpoint-filtered communication**: Internally, sensor boards and devices receive CAN messages through endpoint-filtered subscriptions on the communication interface.

### PIMPL Idiom

The `MeasurementManager` uses the PIMPL (Pointer to Implementation) pattern to hide implementation details:

```cpp
class MeasurementManager {
private:
    std::unique_ptr<MeasurementManagerImpl> _mm_impl;
};
```

This keeps the public API stable while allowing the implementation to evolve.

### Singleton Pattern

- **Logger**: Centralized logging system accessed through `Logger::getInstance()`.

## State Machine

The measurement process is orchestrated by a state machine implemented in `MeasurementManagerImpl`. The state machine handles initialization, measurement requests, data fetching, and error recovery.

### State Flow

The state machine initializes the system and then runs a recurring, tick-based measurement loop:

1. **Initialization**: Reset boards, synchronize lights, configure interfaces and devices, then prepare the scheduler.
2. **Measurement ticks**: Trigger due sensors, transfer and publish depth before thermal, execute queued device actions, and advance to the next tick.
3. **Recovery**: Handle measurement or communication errors and attempt recovery when enabled by `ManagerParams::repair_errors`.

The state machine can run either:
- In an internal thread via `startMeasuring()` / `stopMeasuring()`
- In the user's thread via repeated calls to `measureSome()`

## Communication Architecture

The library uses a communication interface abstraction to support multiple transport protocols:

- **SocketCAN**: Linux CAN FD interface
- **USBtingo**: USB-to-CAN converter interface

### Communication Flow

Messages flow through the communication layer using endpoint-filtered subscriptions:

1. `ComInterface` receives messages from hardware
2. Registered callbacks for the destination endpoint are notified
3. Board or device code processes the command and payload

### Endpoint System

Communication messages carry endpoints used to route requests and responses between the host, boards, and devices.

## Sensor Data Processing

### Measurement Flow

1. **Request**: MeasurementManager requests measurements from SensorRing.
2. **Command**: SensorRing sends commands via SensorBus to SensorBoard.
3. **Hardware**: Sensor boards execute measurements.
4. **Receive**: Boards and devices receive data through communication subscriptions.
5. **Process**: Sensors parse and transform measurement data.
6. **Notify**: MeasurementManager publishes to subscribed callbacks.

### Coordinate Transformation

Sensors support pose-based placement. Device poses combine the board pose with
the device's pose offset, using `Vector3` translation and Euler-angle rotation
values.

## Threading Model

`startMeasuring()` runs the state machine on a dedicated worker thread.
Alternatively, the application can drive it by repeatedly calling
`measureSome()`; stop the worker before using this mode. Subscriptions are RAII
handles and should remain alive for as long as their callbacks are needed.

## Key Implementation Details

### Sensor Board Management

Board expectations and device configuration are declared through
`SensorRingFactory::expectBoard()`, `expectDevice()`, and
`setDefaultDeviceParams()`. The factory matches these settings against the
enumerated board and device types.

### Parameter Cascading

Parameters are supplied to the component they configure: `ManagerParams` to
the `MeasurementManager`, communication-interface parameters to
`SensorRingFactory::addInterface()`, board parameters to `expectBoard()`, and
device parameters to `expectDevice()` or `setDefaultDeviceParams()`.

### Measurement Transfers

The worker and `measureSome()` use the same non-blocking state machine.
Each tick sends all due depth triggers in one pass across sensor types and
interfaces. Commands still take time to reach the boards. No transfer or
ready wait separates these triggers.

Each communication interface has an ordered list of sensors, one active
transfer future, and an interface-specific deadline. An idle interface can advance from
VL53L8CX to TMF8829 while another interface is still transferring VL53L8CX.
Within a type, sensors follow ring order. The manager waits for all active
depth transfers to finish, then publishes each successful type through its
sensor callbacks. This lets `depthSensors().subscribeAll()` receive a combined
measurement before any HTPA32 transfer starts. Thermal acquisition can run
alongside depth work. A late thermal ready notice delays only the thermal
phase of that tick.

### Choosing when to acquire depth

The scheduler starts in direct mode and makes one decision for all depth types.

| Mode | Work in one tick |
| --- | --- |
| Direct | Trigger N, wait for N, fetch and publish N. |
| Pipelined | Wait for N, trigger N+1, fetch and publish N while N+1 runs. |

Entering pipelined mode takes one trigger-only depth round. Results are
collected on the next base tick, including those from slower groups that
are not due for another trigger yet. When overlap ends, the manager fetches
the outstanding depth round without retriggering depth. Due depth slots
during that drain count as skipped. Thermal keeps its own divisor.

`DepthPipeline` uses successful rounds containing all configured depth types.
The sample is the longest observed depth acquisition plus elapsed time for
the depth transfer pass across all interfaces. The receive callback records
the ready time, so sleeping until the next tick does not inflate acquisition
time.

At startup and after a measurement reset, the manager collects five such
rounds in direct mode and publishes their results as usual. It enables
pipelining if at least four samples reach 95% of the base period and all
five have a safe transfer margin. One info message reports the decision.
A second reports the initial rate estimate and target tick rate. The estimate
is the reciprocal of the mean combined depth acquisition and transfer time.
It excludes thermal work, publication callbacks, and scheduled idle time.
Subsequent info messages report mode changes and their cause.

After startup, two consecutive samples at or above 95% of the base period
enable overlap. Eight consecutive samples at or below 80% disable it.
A sample outside the applicable range resets the corresponding counter.

For each type, the last fetch request must start before 90% of the earliest
observed ready time for that type. Otherwise the scheduler stays in direct
mode or drains the pipeline immediately. A detected frame replacement also
resets the policy. Other isolated failures do not change the mode. This margin
reduces the chance of firmware replacing an unfetched frame. It cannot guarantee
timing on a busy bus.

### Sequence checks and recovery

All depth types triggered together share one acquisition sequence. Slower
types skip the intervening numbers. The protocol carries the low eight bits.
The manager checks depth replies against those bits and publishes the full
host sequence in `header.frame_id`. An all-zero VL53L8CX payload fails the
fetch, even when the expected sequence byte is zero. A frame with no valid
points and a matching nonzero sequence remains valid.
For example, wire IDs 255 and 0 correspond to host IDs 255 and 256 on the
first wrap. The host counter continues across measurement retries.

`depthSensors().subscribeAll()` discards an incomplete frame as soon as the
sequence changes. Combined callbacks run only for successful rounds shared
by all subscribed depth sensors. Individual subscriptions continue receiving
the successful types even when another type misses a frame. Thermal groups
retain their existing untagged aggregation behavior.

### Low-level C++ sensor API

`Sensor::measure(sequence)` returns a future of `Sensor::AcquisitionResult`.
Check `success` before using `ready_at`, the steady-clock timestamp recorded
when the wait completed. `Sensor::fetch(expected, pending)` returns a future
of `Sensor::TransferResult`. Pass the pending sequence only when overlapping
acquisitions. For untagged thermal transfers use `fetch()`.

| `success` | `replaced` | Meaning |
| --- | --- | --- |
| true | false | The requested measurement was decoded. |
| true | true | The next measurement was decoded. Keep it for its own round. |
| false | false | The transfer failed. |
| false | true | The requested frame was replaced and no valid successor was decoded. |

When migrating from boolean futures, read the result once with `get()` and
check its fields. For pipelined transfers, only `success && !replaced`
identifies a valid result for the requested round. The passive waits
`beginDataAvailableWait()` and `beginMeasurementWait()` return the same
acquisition and transfer result types respectively, without sending requests.
Cancelling or replacing a pending wait breaks its promise.

### Transfer recovery

Depth fetch requests select the board's available buffer. The manager checks
the returned sequence independently of the next acquisition's ready notice.

- If N+1 is already ready before the fetch of N, leave N+1 on the board.
- If the board swaps buffers during the request and returns a valid N+1,
  keep the decoded measurement on that sensor. Skip its transfer when
  draining N+1 and publish it only with its own group.
- In both cases the affected group loses N. Unrelated sequence numbers leave
  the wait active. Thermal replies have no sequence tag.

An isolated failure drops the affected group frame. The manager finishes
outstanding transfers before escalating a fetch failure. A failed send,
broken future or transfer timeout follows the same group recovery policy as
an invalid frame. Abandoning a wait does not stop transmission on the board.
After abandoning a thermal acquisition or transfer, the manager delays new
operations for the thermal group by one timeout interval.
Very late untagged replies can still be mistaken for current ones.

Measurement recovery verifies both acquisition and fetch before reporting a
successful restart. The retry budget is replenished when normal
fetches clear the outstanding group failure counts. After ten recovery attempts
without that confirmation, the manager resets and reconfigures the boards.
Another ten unsuccessful attempts after that reset shut down the scheduler.

See [Measurement Manager](04_parameters.md#measurement-manager) for warning,
hard-limit, and recovery parameters.

## Getting Started

### For New Developers

1. **Start with the public API**: Understand `MeasurementManager`, `SensorRingFactory`, and the subscription mechanism
2. **Study the scheduler**: Review `src/manager/MeasurementManagerImpl.cpp` and `MeasurementManagerImpl.hpp` to understand measurement phases.
3. **Explore device implementations**: Look under `src/device/` and the corresponding public headers under `include/sensorring/device/`.
4. **Review communication**: Explore `src/interface/` and the factory wiring when adding a transport.

### Common Extension Points

- **New Communication Interface**: Add a transport implementation under `src/interface/` and connect it through the factory.
- **New Sensor Type**: Implement a `Device` and the appropriate typed interface (`DepthSensor`, `ThermalSensor`, or `Light`), then wire discovery and construction through the factory.
- **New Board Type**: Add the board type and enumeration/configuration handling in `board/` and `factory/`.
- **Custom Processing**: Subscribe to a typed device group on `MeasurementManager` and retain the returned `Subscription`.

<div class="section_buttons"> 

| Read Previous | |
|:--|--:|
| [Software](03_software.md) | |

</div>
