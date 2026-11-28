#!/bin/sh
export PATH=/usr/local/bin:/System/Library/Tools:$PATH LANG=C.UTF-8 LC_ALL=C.UTF-8
cd /root/wk && echo "start $(date +%T)" && ninja -C webkit-build -j16 -k 50 && echo "BUILD-OK $(date +%T)" || echo "BUILD-FAILED $(date +%T)"
