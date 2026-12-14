# Devpost submission text (draft)

Fill in every `TODO` with measured numbers before submitting. Never submit a number you did not measure.

**Category:** Robotics & Medical
**Also eligible for:** Best use of QNX-specific Technologies

## Tagline
AI advises, the deterministic core decides: a ventilator safety supervisor where a crash, a hang or a misbehaving AI can never stop a breath.

## Inspiration
Medical devices increasingly want on-device intelligence that can tell a failing sensor from a leaking tube before a nurse can. But that code is big, changes often and has no timing guarantees, while a ventilator's control loop must never miss a beat. We wanted to show how a microkernel RTOS lets both share one processor without the smart part ever endangering the patient.

## What it does
Lifeline runs a simulated pressure-controlled ventilator on QNX 8.0 as six isolated processes:
- a 1 kHz control loop,
- a sensor driver written as a resource manager,
- a lung model,
- a safety supervisor,
- an anomaly-detection advisor,
- a live dashboard.

A fault-injection tool lets you attack it live:
- kill the sensor driver,
- freeze the control loop,
- slow the sensor bus,
- inject drift, spikes or a stuck sensor,
- open a leak,
- flood every core with a hostile priority-59 load.

In every case the patient keeps breathing:
- The loop rides through or falls back to replaying the learned breath.
- The supervisor takes the valve within milliseconds and restarts what failed.
- The advisor names the cause ("valve effort +12% for same pressure: check circuit for leak").

## How we built it (where QNX matters)
- **Resource manager** `/dev/lifeline/pressure` (`src/sensord.c`). Normal POSIX `open`/`read`/`devctl`, custom `DCMD_LL_READ` / `DCMD_LL_FAULT`.
- **Priority inheritance through message passing.** The driver's base priority is 10, but it serves the 60-priority loop at 60, so there is no priority inversion and no need to run drivers hot.
- **Kernel-enforced IPC deadlines.** Every sensor read is wrapped in `TimerTimeout(_NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY)`. The driver's channel is created *without* `_NTO_CHF_UNBLOCK`, so the kernel releases the loop at the deadline even if the driver is stuck (`src/controld.c`, `src/sensord.c`).
- **Timer pulses** drive the loop and the supervisor watchdog (`SIGEV_PULSE_INIT`, `MsgReceivePulse`). The period is aligned to the real tick with `ClockPeriod()`, and jitter is measured with `ClockCycles()`.
- **Supervisor channel with `_NTO_CHF_FIXED_PRIORITY`**, so messages from the lowest-priority process (the AI advisor) can never lower the supervisor's priority (`src/supervisor.c`).
- **Microkernel fault isolation:** every component is its own process, restarted with back-off by the supervisor. Events go to the QNX system logger (`slog2`).

## The AI part
The advisor (`src/advisor.c`) learns a per-phase template of this patient's breath: measured pressure and the valve effort needed to make it. It then scores every sample for:
- spikes,
- stuck signal,
- drift,
- leak.

Leak detection catches a fault a pressure threshold can not see, because the controller hides it. The advisor runs at priority 8, below everything. Under load it is starved and the supervisor logs "advisor starved (by design: control unaffected)". It sends advice by `MsgSend` and has no path to the actuator.

## Results (QNX 8.0, QEMU x86_64, TODO cores, KVM: TODO)
| Scenario | Worst jitter | Deadline misses | Recovery |
|---|---|---|---|
| Idle, 10 min | TODO µs | TODO | n/a |
| Hog prio 59 on all cores, 10 s | TODO µs | TODO | n/a |
| Sensor driver killed | TODO | TODO | driver back in TODO ms, breathing never stopped |
| Control loop hung | TODO | n/a | supervisor took valve in TODO ms |
| Same POSIX benchmark on Linux TODO under stress-ng | TODO µs | | |

## Challenges
TODO (write the real ones: setting up QEMU, tick alignment, unblock semantics...)

## What's next
- Run on a Raspberry Pi 5 with a real pressure sensor (I2C driver built with the QNX DDK).
- Adaptive partitioning to give the advisor a guaranteed CPU budget instead of none.
- A formal safety argument for the supervisor's backup mode.

## Built with
QNX SDP 8.0 (QNX Everywhere), qcc, QEMU, C11, POSIX.

## Where reviewers can verify the QNX connection
See the "Where QNX is used" table in README.md. Every row links to the file and function.
