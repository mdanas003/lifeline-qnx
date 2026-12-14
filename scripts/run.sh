#!/bin/sh
# Run on the QNX target (as root): start Lifeline in the background, logging
# to /tmp/lifeline.log, then show the live dashboard.
#   ./run.sh            start + dashboard
#   ./run.sh stop       stop everything
cd "$(dirname "$0")"
if [ "$1" = "stop" ]; then
    slay -f supervisor controld sensord advisor lungsim hog 2>/dev/null
    echo "stopped"
    exit 0
fi
slay -f supervisor controld sensord advisor lungsim 2>/dev/null
sleep 1
./supervisor "$@" > /tmp/lifeline.log 2>&1 &
sleep 1
echo "Lifeline started; log: /tmp/lifeline.log   (slog2info -b supervisor)"
exec ./dashboard
