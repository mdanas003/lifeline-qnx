# HANDOFF

## Laptop

### 2026-12-14
- **Done (later):** Created the public repo https://github.com/mdanas003/lifeline-qnx (user approved making it public) and pushed `main`. GitHub detects the MIT license. Added the project to the global CLAUDE.md list.
- **Done:** Wrote the whole project in `D:\Hackathons\lifeline-qnx` (local git repo, branch `main`): supervisor, controld, sensord (resource manager), lungsim, advisor, dashboard, faultctl, hog, jitterbench, Makefile, scripts (deploy/run/demo/plot), README, docs (SUBMISSION, VIDEO_SCRIPT, RESULTS).
- **Found:** The laptop has no QNX SDP 8.0, no QEMU, and no working Docker or WSL distro. The code has only been syntax-checked with MinGW gcc against stub QNX headers. It has **never been compiled with qcc or run**. Expect a round of compile fixes on the first real build.
- **Decided:** The user chose the safety-supervisor idea (Robotics & Medical, also aiming at the "Best use of QNX-specific Technologies" bonus).
- **Next:** (1) User gets a QNX Everywhere licence and installs SDP 8.0 (lab Ubuntu preferred: QEMU with KVM). (2) `make`, fix compile errors. (3) Make a QEMU image with mkqnximage (check the exact flags in the SDP docs), deploy, run `./run.sh` + `./demo.sh`. (4) Fill docs/RESULTS.md and docs/SUBMISSION.md with measured numbers. (5) Record the video. (6) Submit on Devpost (repo is already public) before Dec 16 00:30 IST.
