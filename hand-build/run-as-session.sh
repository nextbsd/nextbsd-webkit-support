#!/bin/sh
# Run a command as the desktop user with Workspace's environment plus the
# hand-built WebKit paths: run-as-session.sh cmd args...
P=$(pgrep -x Workspace | head -1)
U=$(ps -o user= -p $P)
E=$(procstat -e $P | sed 1d | sed -E "s/^ *[0-9]+ +[^ ]+ +//")
exec env -i $E \
  LD_LIBRARY_PATH=/usr/local/lib:/System/Library/Libraries:/usr/lib/system \
  GIO_MODULE_DIR=/usr/local/lib/gio/modules \
  GST_PLUGIN_SYSTEM_PATH=/usr/local/lib/gstreamer-1.0 \
  su -m $U -c "$*"
