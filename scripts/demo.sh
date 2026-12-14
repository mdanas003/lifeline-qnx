#!/bin/sh
# Scripted fault sequence for the demo video. Run in a SECOND terminal while
# ./run.sh shows the dashboard in the first one.
cd "$(dirname "$0")"
step() { echo; echo "=== $1"; sleep "${2:-1}"; }

step "Baseline: let the advisor learn the patient's breath" 15
./faultctl reset-stats

step "1. Crash the sensor driver (SIGKILL). Control loop goes open-loop, supervisor restarts the driver." 1
./faultctl kill sensord
sleep 8

step "2. Hang the control loop (SIGSTOP). Supervisor takes the valve within ms and restarts it." 1
./faultctl hang controld
sleep 10

step "3. Slow sensor: driver takes 2 ms per reply. Kernel timeout keeps the loop on time." 1
./faultctl sensor slow 2000
sleep 6
./faultctl sensor none
sleep 4

step "4. Sensor drift: advisor flags it, controller keeps breathing." 1
./faultctl sensor drift 1.0
sleep 10
./faultctl sensor none
sleep 6

step "5. Circuit leak: pressure looks fine, advisor notices extra valve effort." 1
./faultctl leak 400
sleep 12
./faultctl leak 0
sleep 6

step "6. Stuck sensor: controller is fooled, independent pressure limit trips safe state." 1
./faultctl sensor stuck
sleep 4
./faultctl sensor none
sleep 10

step "7. Hostile load at priority 59 on every core for 10 s. Shell and dashboard freeze; control loop does not." 1
./hog -n 4 -p 59 -s 10
./faultctl status
echo; echo "Demo done. Full log: /tmp/lifeline.log"
