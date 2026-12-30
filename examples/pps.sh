#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Jaume Puig
#
# Discipline the PHY's clock by the pulses on SYNC_OUT with ts2phc, for
# $1 seconds, and check that the last ten are within $2 nanoseconds.
set -eu

ptp=/sys/class/ptp/ptp0

# ts2phc takes the second from the system's clock when it gets to know of a
# pulse, up to a quarter of a second after it: put that clock's second just
# before a pulse
phc_ctl /dev/ptp0 freq 0 set
echo 1 0 > $ptp/pins/SYNC_OUT
echo 0 1 > $ptp/extts_enable
while [ -z "$(cat $ptp/fifo)" ]; do
    sleep 0.01
done
date -s "@$(date +%s).225"
echo 0 0 > $ptp/extts_enable

cat > /tmp/ts2phc.conf <<EOF
[global]
use_syslog 0
verbose 1
leapfile /usr/share/zoneinfo/leap-seconds.list
[/dev/ptp0]
ts2phc.pin_index 0
ts2phc.extts_polarity rising
EOF
timeout "$1" ts2phc -f /tmp/ts2phc.conf -s generic -c /dev/ptp0 |
    grep --line-buffered offset | tee /tmp/ts2phc.log

tail -n 10 /tmp/ts2phc.log | awk -v limit="$2" '
    { for (i = 1; i < NF; i++) if ($i == "offset") off = $(i + 1)
      if (off < -limit || off > limit) bad++ }
    END { exit NR < 10 || bad }'
