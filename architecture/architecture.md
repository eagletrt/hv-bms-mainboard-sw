# HV BMS mainboard: software architecture

This document explains how the mainboard firmware is organized, who owns what, and
why. It is written for people who work on the firmware. Exact thresholds and
timeouts live in [`mainboard-conf.h`](../Core/Inc/common/mainboard-conf.h), which is
the reference if a number here disagrees.

The same design is drawn in [`mainboard_logic.png`](mainboard_logic.png). The diagram is
simplified in a few places, see [Reading the diagram](#reading-the-diagram).

## Core rules

1. **`mainboard-status` is the single source of truth** for faults, requests and conditions.
2. **Every flag has exactly one writer**, named next to the flag in `mainboard-status.h`.
3. **Faults are never cleared at runtime.** Only a reset of the MCU leaves `FATAL`.
4. **The FSM is the only decision point.** Other modules publish state, or do what the FSM asks.
5. **Applications work with physical values** (V, A, °C). Conversion belongs to `sensing`.
6. **`bms/` contains no HAL code.** The hardware is reached through callbacks given at init.

## Layers

| Layer | Folder | Modules |
| --- | --- | --- |
| Platform | `Core/Src/*.c` | CubeMX and HAL code, interrupts, `main.c` |
| Interfaces | `bms/interfaces` | `sensing`, drivers (`max22530`, `ir1553204`, `tdsr0760`), CAN, `mainboard-logger` |
| Applications | `bms/applications` | value modules, `feedback`, `phc`, `mainboard-status`, `request-control`, `bal-control`, `flash-control`, `cellboards-monitor`, `display`, `led` |
| Control | `bms/control` | `mainboard-fsm`, `pcu`, `post`, `mainboard-tasks`, `mainboard-watchdogs` |

The layers describe responsibility, not a strict include order. For example, `sensing`
pushes values into the applications, `flash-control` calls `pcu` to reset the MCU, and
the logger and watchdog wrappers are used everywhere.

## Data flow

```mermaid
flowchart TD
    HW[GPIO, ADC, SPI, IMD PWM] --> SENSING[sensing]
    CANRX[CAN RX queues] --> BRIDGE[can-bridge] --> ROUTER[CAN router]
    SENSING -->|physical values| VALUES[value modules]
    SENSING -->|levels and voltages| FEEDBACK[feedback]
    ROUTER --> VALUES
    ROUTER --> REQ[request-control]
    ROUTER -->|reception times| INFO[can-communication-info]
    VALUES --> PHC[phc]
    FEEDBACK -->|conditions, feedback fault| STATUS[(mainboard-status)]
    PHC -->|faults, conditions| STATUS
    REQ -->|requests| STATUS
    INFO -->|stale data faults| STATUS
    INFO -->|request timeouts| REQ
    SENSING -->|stale data faults| STATUS
    STATUS --> FSM[mainboard-fsm]
    FSM --> PCU[pcu: relays, AMS]
    FSM --> BAL[bal-control]
    FSM --> FLASH[flash-control]
    VALUES --> SER[serializer]
    STATUS --> SER
    BAL --> SER
    SER --> CANTX[CAN TX queues]
```

## Startup and main loop

`main.c` initializes the logger, then the primary CAN (the bit rate depends on whether
the handcart is connected), then `pcu`. The PCU comes before the POST because the GPIO
initialization leaves the lines low, which means relays closed and AMS active, so the
relays must be opened as soon as possible.

`post_api_run` then initializes every other module. The order matters:

1. `mainboard-status`, because its init clears every flag
2. `mainboard-watchdogs`, before any module that uses a watchdog
3. CAN, then the applications
4. `sensing`, after the modules that receive its values
5. serializer tasks, FSM and mainboard tasks

A failed init sets `POST_FAILED` and the FSM goes from `INIT` to `FATAL`. The AMS output
is kept active for a startup delay so that the cockpit POST can see it.

The main loop is cooperative, without an RTOS, and runs three routines:

- `serializer_tasks_api_routine`: periodic CAN transmission
- `mainboard_tasks_api_routine`: sensing, feedback, FSM, CAN queues, PHC, display, LED, console
- `mainboard_watchdogs_api_routine`: timeouts, kept outside the tasks so that they do not
  depend on the scheduler

### Interrupts

Interrupts only store data: CAN frames go into the RX queue, ADC completion changes a
state, an IMD capture sets a flag and updates the driver. Everything else happens in the
main loop. **Never log and never touch a watchdog from an interrupt**: liblog uses one
static buffer and the watchdog pool is not interrupt safe.

## Sensing and values

`sensing` reads the hardware, applies dividers, calibration and the NTC polynomial, and
pushes the result:

| Source | Destination |
| --- | --- |
| GPIO | `feedback` (digital) |
| MCU ADCs | `feedback` (line voltage) and `internal-temperatures` (cooling) |
| External ADC (MAX22530) | `internal-voltages` (TS, pack) and `internal-temperatures` (linear regulator, precharge) |
| IMD PWM | `ir1553204` driver, held by `sensing` |

Cell voltages and temperatures come from the cellboards over CAN, and the current from
the IVT.

Each module keeps its own storage, processing and getters. This is deliberately not
abstracted into a shared pipeline. The value modules only store the last value received
and offer getters (min, max, average, sum), while the limits are checked by the PHC. Only
`feedback` filters its samples. Modules that can be read before their data
arrives offer an `is_ready` getter.

### Feedback

`feedback` handles the shutdown circuit, AIRs, precharge, IMD, TSAL, latches and supplies.
Digital and analog signals are an internal split of the same module, and both are filtered:

- digital: majority vote over the buffer
- analog: each sample is classified as high, low or error, then a majority vote gives the
  status. The reported voltage is the mean of the buffer

An analog signal between its low and high thresholds is in error. Edges cross that band
normally, so the module sets `FEEDBACK_ERROR` only if the error lasts longer than
`FEEDBACK_MAX_ERROR_TIME_MS`.

## Mainboard status

| Group | Meaning | Written by |
| --- | --- | --- |
| Faults | Something is wrong, latched until reset | the owner of each fault |
| Requests | What the outside asked for | `request-control` only |
| Conditions | The current state of the hardware | `feedback`, except the two below |

`PACK_BALANCED` and `PRECHARGE_COMPLETE` are written by `phc`. A condition is true when
the fact in its name is true, so signals with the opposite polarity are inverted inside
`feedback`.

### Fault ownership

| Owner | Faults |
| --- | --- |
| `post` | `POST_FAILED` |
| `phc` | cell, discharge and cooling limits, over current, over power, cellboard fault, IMD fault, voltage indicator disconnected, `PHC_FAULT` |
| `feedback` | `FEEDBACK_ERROR` |
| `sensing` | `STALE_ADC`, `STALE_EXTERNAL_ADC`, `STALE_IMD` |
| `can-communication-info` | `STALE_CELL_VOLTAGES`, `STALE_CELL_TEMPERATURES`, `STALE_CELLBOARD_STATUS`, `STALE_CURRENT` |
| `mainboard-watchdogs` | `WATCHDOGS` |

There is no error module and no shared debounce or latch layer: each owner makes sure its
data is good before it sets a fault.

## Pack Health Controller (PHC)

The value modules publish values, and the PHC decides whether they are acceptable. Each
check runs as its own task and returns one of three results:

- **OK**: nothing to report
- **failed**: sets its fault, or clears its condition
- **not ready**: the data has not arrived, so the check counts as not run

The PHC also supervises itself. `PHC_FAULT` is set if an enabled check has never run
within `PHC_MAX_STARTUP_INTERVAL_MS`, or stops running for `PHC_MAX_CHECK_INTERVAL_MS`.
This is how data that never arrives is caught. A check is disabled by removing its entry
from the `phc_checks` table.

## Finite state machine

```mermaid
stateDiagram-v2
    [*] --> INIT
    INIT --> IDLE
    IDLE --> WAIT_OK: TS on request
    WAIT_OK --> AIRN_CHECK
    AIRN_CHECK --> PRECHARGE_CHECK
    PRECHARGE_CHECK --> AIRP_CHECK
    AIRP_CHECK --> TS_ON
    WAIT_OK --> DISCHARGE_TS
    AIRN_CHECK --> DISCHARGE_TS
    PRECHARGE_CHECK --> DISCHARGE_TS
    AIRP_CHECK --> DISCHARGE_TS
    TS_ON --> DISCHARGE_TS
    DISCHARGE_TS --> IDLE: relays open, TS below 60 V
    DISCHARGE_TS --> FATAL: timeout
    IDLE --> BALANCING_READ: balancing request, pack not balanced
    BALANCING_READ --> BALANCING_DISCHARGE: settled, not balanced
    BALANCING_DISCHARGE --> BALANCING_READ: time elapsed or request cleared
    BALANCING_READ --> IDLE: balanced or request cleared
    IDLE --> FLASH: flash request
    FLASH --> IDLE: request cleared
```

Any fault moves any state to `FATAL`, which is not drawn for readability. `FATAL` stops
the balancing, opens every relay, activates the AMS and has no exit.

### TS on procedure

Each step compares the conditions with a mask and an expected value
(`MAINBOARD_FSM_*_MASK` and `*_EXPECTED` in `mainboard-fsm.h`). The checks run in this order:

1. any fault: `FATAL`
2. TS off request: `DISCHARGE_TS`
3. shutdown circuit open, from `AIRN_CHECK` onwards: `DISCHARGE_TS`
4. timeout of the step: `DISCHARGE_TS`, and the unmet conditions are logged
5. every condition matches: next state

In `TS_ON` the conditions must keep matching, otherwise the FSM goes to `DISCHARGE_TS`.
There is no timeout in this state.

`WAIT_OK` is a double door: after the TS on request the ECU should send a separate
"keep TS on" request, so that a TS off decided by the BMS does not start a loop.

### PCU

`pcu` drives the relays and the AMS output, and takes no decisions. The outputs are active
low: a low line closes a relay or activates the AMS. The "close commanded" conditions come
from the GPIO feedback, not from the state kept by the PCU.

## Requests

`request-control` is the only writer of the requests, whether they come from CAN, from a
timeout or from the logger console. For flash and balancing, the target module validates
the parameters first and the request is set only if they are accepted. TS on, TS off and
keep TS on are mutually exclusive, and anything that is not an explicit "on" means off.

## Balancing

The FSM drives the cycle and `bal-control` is passive state:

- `BALANCING_READ` stops the discharge, lets the cells settle and updates the target,
  which is the minimum cell voltage of the pack, clamped.
- `BALANCING_DISCHARGE` starts the discharge and goes back to read after a fixed time.

Decisions worth knowing before changing this code:

- `bal-control` has no routine, and never stops the discharge by itself.
- The "balancing set" message to the cellboards is always periodic and reads the
  `bal-control` getters. No task is started or stopped for it.
- Valid parameters are accepted and stored even when balancing is off.
- The start flag belongs to the request (`RequestControlBalancingRequest.start`), not to
  `BalancingControlParameters`.
- `request-control` includes `bal-control`, never the opposite.

## CAN

There are two networks: `PRIMARY` (the car) and `BMS` (cellboards and IVT).

**Reception:** interrupt, RX queue, `can-bridge`, router. The router checks the ID, and the
length of the messages whose payload it uses, then calls the module that owns the data.
A wrong length means that the sender uses a different libcan version.

**Transmission:** each entry of the `serializer_tasks` table builds one message from the
getters and queues it. If the queue is full the frame is dropped, since the next period
sends newer data anyway.

**Monitoring:** `can-communication-info` times each monitored message from its first
reception. After too many consecutive drops:

- on `BMS`, the stale fault of that data is set
- on `PRIMARY`, the request carried by the message is cleared through `request-control`

Each message group has its own `*_ENABLE_WATCHDOGS` switch.

## Flashing

Flash requests are served only from `IDLE`. While flashing, the low priority messages are
suppressed and the safety ones keep being sent.

| Target | Action |
| --- | --- |
| Mainboard | Reset the MCU |
| Cellboard | Enable the CAN bridge, which forwards the flashing frames between the networks |
| Another board | Only suppress the low priority messages |

If no flashing message arrives within `FLASH_CONTROL_MAX_MESSAGE_INTERVAL_MS`, the request
is dropped and the FSM goes back to `IDLE`.

The `release-bootloader` environment builds the image that runs after the OpenBLT
bootloader.

## Watchdogs and time

All timeouts use one software pool, wrapped by `mainboard-watchdogs`. The wrapper sets the
`WATCHDOGS` fault on any pool error, so callers can ignore the return code. Never zero a
structure that holds a running watchdog: the pool still points to it. This is why several
modules refuse a second init.

There is no timebase module: time is a millisecond counter given as a callback.

## Logger

`mainboard-logger` wraps liblog and adds timestamps. Code that runs periodically logs only
changes. The same serial line is a console: `h` lists the commands. Commands that act on
the car go through `request-control`, so the FSM checks still apply, and they can be
compiled out with `MAINBOARD_LOGGER_ENABLE_ACTIONS`.

## Conventions

- A module has `<name>.h` (types), `<name>-api.h` (public functions) and `<name>-api.c`.
- Public functions are named `<module>_api_*`, private ones `prv_*`.
- Project types have no `_t` suffix (`volt`, `milliseconds`), because POSIX reserves it.
- Fixed definitions go in `mainboard-def.h`, tunable values in `mainboard-conf.h`.
- Relations between settings are enforced with `static_assert` where possible.
- CubeMX files such as `main.c` and `usart.h` contain CRLF line endings. Keep them, or
  the diff covers the whole file.

### Common changes

**Add a module:** add its folder to `[bms] include_flags` in `platformio.ini` and
initialize it in `post-api.c`.

**Add a PHC check:** add the fault and its name to `mainboard-status`, the control to
`phc.h`, an entry to `phc_checks` and a task to `mainboard-tasks`. The PHC tasks must stay
in the same order as `PHCControl`, because the task ID is converted to the control.

**Receive a message:** add it to the router and, if its loss matters, to
`can-communication-info`. For the primary network also update `primary_rx_ranges`,
otherwise the hardware filters discard it.

**Send a message:** add a function to `serializer` and an entry to `serializer_tasks`.

## Known limitations

Temporary or incomplete behavior in the current code:

- **Keep TS on is not used.** The router does not handle the "keep" status yet, so
  `MAINBOARD_FSM_WAIT_OK_ACCEPT_TS_ON` lets `WAIT_OK` continue on the TS on request alone.
- **Losing the ECU message does not turn the TS off.**
  `PRIMARY_BMS_SET_ENABLE_WATCHDOGS` is 0, so the last TS request stays active.
- **Cooling temperatures are not checked.** The loops over the cooling sensors in
  `phc-api.c` skip every entry.
- **Linear regulator and precharge temperatures are placeholders**, so their limits are
  not effective.
- **Discharge resistor temperatures are not checked**, because the cellboards do not send
  them yet. Their CAN monitoring is disabled too, as is that of the cellboard versions.
- **The cell under voltage check starts 2 s late**, until the cellboards send only valid values.
- **The V5 feedback threshold with the handcart connected** still has to be tested.

## Reading the diagram

Where the diagram simplifies or differs from the code:

| Diagram | Code |
| --- | --- |
| Serializer and `can-communication-info` in the application layer | Located in `bms/interfaces/CAN` |
| The bridge forwards only to the BMS TX queue | It forwards in both directions, and sends directly without using the TX queues |
| `can-communication-info` is connected only to `request-control` | It also sets the stale data faults |
| Faults come from the PHC and `feedback` | `sensing`, `can-communication-info`, `post` and `mainboard-watchdogs` set faults too |
| The PHC reads only the value modules | It also reads the IMD and voltage indicator conditions, and `bal-control` |
| Dotted line between the FSM and the PHC | They are not connected directly, only through `mainboard-status` |
| Balancing updates the threshold only when not discharging | That applies to the target. The threshold is updated by every accepted request |
| Flashing suppresses CAN messages only for other boards | Low priority messages are suppressed for every target |
| Every handler has init, start, stop and routine | `bal-control` has no routine |
