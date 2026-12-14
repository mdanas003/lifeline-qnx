# Lifeline

**A mixed-criticality safety supervisor for a ventilator, built on QNX 8.0.**

> Simulation and research software. **Not a medical device.** The patient is a lung model.

A ventilator is a hard real-time system that can kill someone if it stalls for a few hundred milliseconds. Modern devices also want "smart" features, such as on-device anomaly detection that spots a failing sensor or a leaking circuit before a nurse would. Those two worlds normally do not mix. The smart code is large, changes often and has no timing guarantees.

Lifeline shows how QNX 8.0 lets them live on one processor safely:

- The **control loop** runs at 1 kHz, tick-aligned, with priority 60, and is woken by a timer *pulse*.
- The **sensor driver** is an ordinary user-space **resource manager**. Thanks to priority inheritance it runs at the control loop's priority only while serving it.
- Every sensor read is bounded by a **kernel-enforced deadline** (`TimerTimeout`). A slow or stuck driver can not stall the loop.
- The **safety supervisor** (priority 62) watches heartbeats, restarts crashed processes and takes over the valve within milliseconds if the control loop hangs.
- The **AI advisor** learns this patient's normal breath and flags spikes, stuck or drifting sensors and circuit leaks. It runs at the **lowest** priority and can only *advise*. AI advises, the deterministic core decides.

## What the demo shows

| Fault injected | What happens |
|---|---|
| Sensor driver killed (`SIGKILL`) | Control loop switches to open-loop replay of the learned breath. The supervisor restarts the driver, the loop re-opens `/dev/lifeline/pressure` and closes the loop again. Breathing never stops. |
| Control loop hung (`SIGSTOP`) | The supervisor sees the missing heartbeat (15 ms limit), takes the valve, runs fixed backup ventilation, kills and restarts the loop, and hands the valve back after 500 ms of healthy operation. |
| Sensor 2 ms slow | Each read is cut off by the kernel after 300 µs. The loop rides through with the last command and keeps its period. |
| Sensor drift / spikes | The advisor reports the anomaly with a cause and a suggested action. |
| Circuit leak | Pressure still looks normal, so a threshold alarm sees nothing. The advisor notices the controller needs more valve effort than the learned breath. |
| Stuck sensor | The controller is fooled. The supervisor's independent pressure limit (30 cmH2O) trips the safe state. |
| CPU hog at priority 59 on every core | Shell, ssh and dashboard freeze for 10 s. The control loop keeps its period with zero deadline misses. |

Measured results go in [docs/RESULTS.md](docs/RESULTS.md).

## Architecture

```
            priority
  supervisor   62  ── watchdog timer pulse every 2 ms, owns the valve in safe state
  lungsim      61  ── "the physics": lung + valve model at 1 kHz (stands in for hardware)
  controld     60  ── timer pulse 1 kHz → devctl(sensor, deadline 300 µs) → PI → valve
                         │  MsgSendPulse heartbeat ──────────────► supervisor
                         ▼
  sensord      10* ── resource manager /dev/lifeline/pressure  (*runs at 60 while serving)
  dashboard    12  ── terminal UI (shared memory, read only)
  hog           9  ── optional background load
  advisor       8  ── learns the breath, MsgSend(advisory) ─────► supervisor (logs, alarms)
```

The processes share one read-mostly telemetry block in POSIX shared memory (`/lifeline`), and each field has exactly one writer. All control traffic is QNX message passing.

## Where QNX is used (for reviewers)

| QNX feature | Where |
|---|---|
| Resource manager (`resmgr_attach`, `iofunc_*`, `dispatch_*`) registering `/dev/lifeline/pressure` | [src/sensord.c](src/sensord.c) `main`, `io_read`, `io_devctl` |
| Custom `devctl()` commands (`__DIOF` / `__DIOT`) | [include/lifeline.h](include/lifeline.h), [src/controld.c](src/controld.c), [src/faultctl.c](src/faultctl.c) |
| Channel created without `_NTO_CHF_UNBLOCK` so client deadlines are enforced by the kernel | [src/sensord.c](src/sensord.c) `main` |
| Kernel timeouts on blocking IPC: `TimerTimeout(_NTO_TIMEOUT_SEND \| _NTO_TIMEOUT_REPLY)` | [src/controld.c](src/controld.c) step 2 |
| Timer delivering **pulses** (`SIGEV_PULSE_INIT`, `timer_create`, `MsgReceivePulse`) | [src/controld.c](src/controld.c), [src/supervisor.c](src/supervisor.c) |
| Priority inheritance through message passing (driver at prio 10 serves at 60) | [src/sensord.c](src/sensord.c) header comment, observe with `pidin` |
| `_NTO_CHF_FIXED_PRIORITY` channel so a low-priority sender can not lower the supervisor | [src/supervisor.c](src/supervisor.c) `main` |
| `ChannelCreate` / `ConnectAttach` / `MsgSend` / `MsgReceive` / `MsgReply` / `MsgError` / `MsgSendPulse` | [src/supervisor.c](src/supervisor.c), [src/advisor.c](src/advisor.c), [src/common.c](src/common.c) |
| `ClockCycles()` + `SYSPAGE_ENTRY(qtime)` for jitter measurement | [src/controld.c](src/controld.c) step 1 |
| `ClockPeriod()`: period aligned to the real tick size | [src/common.c](src/common.c) `ll_round_to_tick` |
| System logger `slog2` (see `slog2info -b supervisor`) | [src/supervisor.c](src/supervisor.c) `slog_init`, `ev` |
| Process isolation + restart (`posix_spawn`, `waitpid`, `SIGKILL`) | [src/supervisor.c](src/supervisor.c) |
| `mlockall`, `SCHED_FIFO` priorities | every program |

## Build

Requirements: **QNX SDP 8.0** (free through [QNX Everywhere](https://qnx.software/en/developers/get-started/qnx-everywhere)), toolchain `qcc` (gcc 12 based), GNU make.

```sh
source ~/qnx800/qnxsdp-env.sh        # Windows: %USERPROFILE%\qnx800\qnxsdp-env.bat
make                                 # x86_64 for QEMU   -> build/x86_64/
make ARCH=aarch64                    # Raspberry Pi 4/5  -> build/aarch64/
```

## Run

Tested target: **QNX 8.0 on QEMU x86_64**, image made with `mkqnximage` from the SDP.

```sh
# on the host: make a QEMU target (once)
mkdir -p ~/qnx-vm && cd ~/qnx-vm
mkqnximage --type=qemu --ssh-ident=none --hostname=lifeline --run
# in another terminal, from this repository
scripts/deploy.sh <target-ip>        # copies binaries + scripts to /data/home/root/lifeline
```

On the target (as root, because `resmgr_attach` needs path-space rights):

```sh
cd /data/home/root/lifeline
./run.sh                 # terminal 1: start everything and show the dashboard
./demo.sh                # terminal 2: scripted fault sequence used in the video
./faultctl status        # one-line status
cat /dev/lifeline/pressure
slog2info -b supervisor  # the supervisor's event log in the QNX system logger
pidin -p sensord         # watch the driver's priority float while it serves the loop
./run.sh stop
```

Options: `./run.sh -p 500` runs the loop at 500 µs. `LIFELINE_HB_MS=50 ./run.sh` loosens the heartbeat limit for slow emulation (QEMU without KVM).

### Comparing with Linux

`bench/jitterbench.c` is plain POSIX, so the same code builds for both systems:

```sh
./jitterbench -p 1000 -n 60000 -o qnx.csv        # on QNX, while ./hog -n 4 -p 59 -s 70 runs
make linux-bench && sudo build/linux/jitterbench -p 1000 -n 60000 -o linux.csv   # on Linux under stress-ng
python3 scripts/plot_jitter.py qnx.csv linux.csv
```

## Repository layout

```
include/lifeline.h   shared memory layout, pulse codes, devctl commands, priorities
src/supervisor.c     safety supervisor
src/controld.c       real-time control loop
src/sensord.c        sensor resource manager
src/lungsim.c        lung model (simulated hardware)
src/advisor.c        anomaly-detection advisor
src/dashboard.c      terminal UI
src/faultctl.c       fault injection
src/hog.c            CPU load generator
bench/jitterbench.c  portable latency benchmark (QNX and Linux)
scripts/             deploy, run, demo, plot
docs/                results, submission text, video script
```

## License

MIT, see [LICENSE](LICENSE).
