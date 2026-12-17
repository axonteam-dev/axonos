#!/bin/sh
# Invoked under the unmodified Debian cdebconf frontend. Never touches disks.
. /usr/share/debconf/confmodule
db_settitle axonos-installer/title
db_input critical axonos-installer/welcome || true
db_go || true
db_stop
