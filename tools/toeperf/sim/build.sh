#!/bin/sh
# SPDX-License-Identifier: MIT
# Build toe_sim and the test initramfs.  Needs Verilator, a user-mode Linux
# kernel (make ARCH=um, with UML_NET_VECTOR, PACKET, BLK_DEV_INITRD, HOSTFS and
# DEVTMPFS; UML= its build directory), a static busybox, and iperf3.
#   UML=/path/to/uml-build sim/build.sh <output directory>
set -e
here=$(cd "$(dirname "$0")" && pwd)
rtl=$here/../../../projects/vc707_romlinux_toe-src
out=${1:?output directory}
mkdir -p "$out"
out=$(cd "$out" && pwd)
verilator --cc --exe -O3 --x-assign fast --x-initial fast -Wno-fatal -CFLAGS "-O2 -std=c++17" \
    --top-module toe_sim_top --Mdir "$out/obj" "$here/toe_sim_top.sv" "$rtl"/eth_toe.sv "$rtl"/toe_*.sv "$here/toe_sim.cpp" -o toe_sim
make -C "$out/obj" -f Vtoe_sim_top.mk -j"$(nproc)" >/dev/null
${CXX:-g++} -std=c++17 -O2 -Wall -Wextra -o "$out/toeperf" "$here/../toeperf.cpp"
${CXX:-g++} -std=c++17 -O2 -Wall -Wextra -o "$out/toexfer" "$here/../toexfer.cpp"

cat > "$out/init" <<'EOT'
#!/bin/sh
/bin/busybox mount -t proc proc /proc
/bin/busybox mount -t sysfs sysfs /sys
/bin/busybox mount -t devtmpfs devtmpfs /dev
/bin/busybox --install -s /bin
mount -t hostfs none /host -o "$hostdir"
sh /host/$role.sh > /host/$role.out 2>&1
poweroff -f
EOT
busybox=${BUSYBOX:-$(command -v busybox)}
iperf3=${IPERF3:-$(command -v iperf3)}
{
    echo "dir /dev 755 0 0"
    echo "nod /dev/console 600 0 0 c 5 1"
    for d in /bin /proc /sys /host /tmp /lib /lib64 /lib/x86_64-linux-gnu /etc; do echo "dir $d 755 0 0"; done
    echo "file /init $out/init 755 0 0"
    echo "file /bin/busybox $busybox 755 0 0"
    echo "slink /bin/sh busybox 777 0 0"
    echo "file /bin/iperf3 $iperf3 755 0 0"
    echo "file /bin/toeperf $out/toeperf 755 0 0"
    echo "file /bin/toexfer $out/toexfer 755 0 0"
    { ldd "$iperf3"; ldd "$out/toeperf"; } | awk '{for (i = 1; i <= NF; i++) if ($i ~ /^\//) print $i}' | sort -u |
        while read -r l; do
            case $l in
                /lib64/*) echo "file $l $(readlink -f "$l") 755 0 0" ;;
                *) echo "file /lib/x86_64-linux-gnu/$(basename "$l") $(readlink -f "$l") 755 0 0" ;;
            esac
        done
} > "$out/initramfs.txt"
"${UML:?UML build directory}/usr/gen_init_cpio" "$out/initramfs.txt" | gzip > "$out/initramfs.cpio.gz"
echo "built $out/obj/toe_sim, $out/initramfs.cpio.gz"
