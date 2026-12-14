# Demo video script (under 3:00, judges stop at 3:00)

Record two terminals side by side: left `./run.sh` (dashboard), right `./demo.sh`. Use no music, or only royalty-free music. Speak over the recording or add captions.

| Time | Screen | Say |
|---|---|---|
| 0:00-0:15 | Title card: "Lifeline - AI advises, the deterministic core decides" | "Ventilators must never miss a breath. Smart features have no timing guarantees. On QNX 8.0 they can share one CPU safely. Here's how." |
| 0:15-0:35 | Architecture diagram from README | "Six processes. The control loop runs at 1 kHz on timer pulses. The sensor driver is a resource manager. A supervisor at the highest priority owns the valve whenever anything is unhealthy. The AI advisor sits at the lowest priority and can only advise." |
| 0:35-0:45 | `uname -a` and `pidin` on the target | "This is QNX 8.0 on QEMU." |
| 0:45-1:05 | Dashboard, normal breathing, advisor LEARNING then NORMAL | "The advisor learns this patient's breath." |
| 1:05-1:25 | Kill sensord | "I kill the sensor driver. The loop replays the learned breath open-loop, the supervisor restarts the driver, and the loop reconnects. Breathing never stopped." |
| 1:25-1:45 | Hang controld | "Now I freeze the control loop. Within milliseconds the supervisor takes the valve, runs backup ventilation, restarts the loop and hands control back." |
| 1:45-2:05 | Leak 400 | "A leak. Pressure looks fine because the controller compensates, so a threshold alarm sees nothing. The advisor notices the extra valve effort and says check the circuit." |
| 2:05-2:20 | Stuck sensor -> overpressure trip | "A stuck sensor fools the controller. The supervisor's independent pressure limit trips safe state." |
| 2:20-2:45 | Hog prio 59 on all cores | "Last: a hostile load just below the control loop on every core. Even this dashboard freezes. When it comes back: zero deadline misses, worst jitter X µs." |
| 2:45-2:58 | Results table / jitter plot | "Same benchmark on Linux: Y µs. That's why this belongs on a real-time microkernel." |
