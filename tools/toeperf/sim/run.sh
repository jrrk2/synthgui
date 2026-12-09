#!/bin/sh
# SPDX-License-Identifier: MIT
# Run iperf3 tests through the simulated engine.
#   UML=/path/to/uml-build sim/run.sh <build directory> <run directory> [toe_sim options] -- <iperf3 arguments>; ...
# Each ';'-separated group is one "iperf3 -c <board>" run.  SERVER= gives
# toeperf's options (default -v).  Results: <run directory>/peer.out, board.out.
set -e
build=$(cd "${1:?build directory}" && pwd)
mkdir -p "${2:?run directory}"
run=$(cd "$2" && pwd)
shift 2
simopts=
while [ $# -gt 0 ] && [ "$1" != "--" ]; do simopts="$simopts $1"; shift; done
[ $# -gt 0 ] && shift
rm -f "$run/done"
cat > "$run/board.sh" <<EOT
ifconfig lo 127.0.0.1 up
ifconfig vec0 10.0.0.2 netmask 255.255.255.0 up
toeperf ${SERVER:--v} &
while [ ! -e /host/done ]; do sleep 1; done
sleep 1
EOT
{
    echo "ifconfig lo 127.0.0.1 up"
    echo "ifconfig vec0 10.0.0.1 netmask 255.255.255.0 up"
    echo "sleep 2"
    echo "ping -c 2 10.0.0.2"
    echo "$*" | tr ';' '\n' | while read -r args; do
        [ -n "$args" ] && echo "echo '== iperf3 $args'; iperf3 -c 10.0.0.2 $args; sleep 1"
    done
    echo "touch /host/done"
} > "$run/peer.sh"
"$build/obj/toe_sim" --uml "${UML:?UML build directory}/linux" --initrd "$build/initramfs.cpio.gz" --dir "$run" $simopts
