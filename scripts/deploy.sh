#!/bin/sh
# Copy the build to a QNX target over ssh.
#   scripts/deploy.sh <target-ip> [arch] [user]
# Default: x86_64 build, user root, installed to /data/home/root/lifeline
set -e
IP=${1:?usage: deploy.sh <target-ip> [x86_64|aarch64] [user]}
ARCH=${2:-x86_64}
USER=${3:-root}
DIR=/data/home/$USER/lifeline
ssh "$USER@$IP" "mkdir -p $DIR"
scp build/$ARCH/supervisor build/$ARCH/controld build/$ARCH/sensord \
    build/$ARCH/lungsim build/$ARCH/advisor build/$ARCH/dashboard \
    build/$ARCH/faultctl build/$ARCH/hog build/$ARCH/jitterbench \
    scripts/run.sh scripts/demo.sh "$USER@$IP:$DIR/"
ssh "$USER@$IP" "chmod +x $DIR/*"
echo "deployed to $USER@$IP:$DIR"
