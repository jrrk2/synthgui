# vc707_romlinux_toe: ROM-Linux with a TCP/UDP offload engine

`projects/vc707_romlinux_toe.json` is the ROM-Linux SoC (`vc707_romlinux`: VexRiscv, DDR3, LiteEth over SGMII, Linux
from the BIOS ROM) with a hardware TCP and UDP engine above the Ethernet MAC.  A stock `iperf3` on a PC measures the
link at wire speed against it, where the same test through Linux's network stack on the 100 MHz soft core gives a few
tens of Mbit/s.

## Where it sits

LiteEth's MAC has two halves: the *core* (preamble, FCS, padding, the crossing from the PHY's clocks) and the
*wishbone interface* (the packet slots Linux's driver reads and writes).  LiteX joins them with two packet streams in
the system clock: 32-bit words, valid/ready/last, `last_be`, `error`.  `eth_toe` is inserted there.  The PHY, the MAC,
the clocks and the constraints are as LiteX generated them.

                MAC core                                  wishbone interface
                               +----------------------+
    rx  core.source  --------> | parse --+--> FIFO ---+--> interface.sink      (to Linux)
                               |         |            ^
                               |      events       replies
                               |         v            |
                               |       flows <--- registers
                               |         |            ^
                               |      requests     commands
                               |         v            |
    tx  core.sink    <-------- | datagram gen. <-+--- toe_ltx <-- interface.source   (from Linux)
                               +----------------------+

It works on IPv4 datagrams.  A received datagram whose protocol, addresses and ports match an offloaded flow is
checked (IP header checksum, TCP/UDP checksum, lengths) and consumed in logic; the engine's own datagrams are built
in logic.  Everything else passes through to Linux untouched: ARP, ICMP, the connections Linux keeps.  The network
interface is still Linux's.

| File | |
|---|---|
| `eth_toe.sv` | top level, the microsecond clock |
| `toe_rxparse.sv` | IPv4/TCP/UDP header parsing, flow lookup, checksums |
| `toe_pktfifo.sv` | store-and-forward frame FIFO to Linux; a claimed or bad frame is dropped from it |
| `toe_flow.sv` | one flow: TCP sequence, acknowledgement, window, retransmission and close; UDP counting and pacing |
| `toe_txgen.sv` | Ethernet + IPv4 + TCP/UDP header generation, checksums |
| `toe_ltx.sv` | Linux's transmit stream and the control channel in it |
| `toe_reply.sv` | state read-back to Linux |
| `toe_dma.sv` | DMA master: a flow's payload written to, or read from, DDR memory |
| `toe_ddr_arb.sv` | shares LiteDRAM's one native port between the CPU's bridge and the DMA master |

In `xilinx_vc707.v` the changes are the `eth_toe` instance in place of the fourteen `assign`s that joined
`main_romlinuxsoc_core_*` to `main_romlinuxsoc_wishbone_interface_*`; `toe_ddr_arb` between the wishbone bridge
(now `main_romlinuxsoc_brport_*`) and LiteDRAM's port (`main_romlinuxsoc_port_*`); and the ROM's size.  The netlist was edited, not
regenerated: the generator script is not in this repository.  In LiteX the same insertion is in `LiteEthMAC`, where
`interface.source` is connected to `core.sink` and `core.source` to `interface.sink`.

## What is offloaded

Four flows (`NFLOWS`).  A flow is a connection's steady state, not its setup:

**TCP.**  Linux does the handshake.  The server program then freezes the socket with `TCP_REPAIR`, reads its sequence
numbers, window and options, loads them into a flow, and drops the socket without a FIN or RST.  The engine carries on
from the same sequence numbers and the peer sees one continuous connection.

* receiving: in-order segments are counted and acknowledged; anything else gets a duplicate ACK
* sending: full segments inside min(peer window, congestion window); slow start and congestion avoidance; three
  duplicate ACKs or the retransmission timer go back to the first unacknowledged byte, with a NewReno recovery point
* closing: the peer's FIN is acknowledged and answered with a FIN once sending has stopped and all is acknowledged

**UDP.**  Datagrams in iperf3's format: received ones are counted, and loss, reordering and RFC 1889 jitter are
computed from their header as iperf3 computes them; sent ones are paced at a programmed rate.

For an iperf3 test the payload is not carried anywhere: received data is checked and discarded, sent data is zeros,
which lets retransmission work with no buffer and the TCP checksum be known before the header goes out.

## Data to and from memory

One TCP flow each way can instead be bound to the DMA master (`toe_dma.sv`), which moves the payload between the
network and DDR memory without the CPU:

* receiving: each accepted segment's payload is written at the buffer's next offset.  The advertised window is the
  buffer's free space, so the peer is held back when the buffer fills and released when it is emptied.
* sending: segments are read from the buffer ahead of need, with their real checksum.  The buffer is also the
  retransmission store: when the flow goes back, reading restarts from there.

A buffer is a list of 4 KB pages, up to 4 MB each way: what Linux user space can pin (`mlock`) and name
(`/proc/self/pagemap`); this kernel has no `/dev/mem`.  The master reaches memory through LiteDRAM's native port,
512-bit lines, which this SoC gives to the wishbone bridge alone; `toe_ddr_arb` shares it, the CPU and the engine
taking turns a line at a time.

The CPU's caches know nothing of this.  Memory is behind the SoC's 128 KB direct-mapped L2 cache and the CPU's data
cache, so before the engine reads a buffer the CPU's writes must have left the L2 cache, and before the CPU reads what
the engine wrote its stale lines must go.  `toexfer` does both by reading a page of each of the L2 cache's 32
"colours" (`scrub()`), which evicts every other line.

`tools/toeperf/toexfer.cpp` is the program: `toexfer recv -p 5001 -o file` receives a stream of any length through a
buffer that is emptied and reused, `toexfer send -p 5002 -i file` sends up to 4 MB.  Against it, on a PC:

    nc 192.168.1.50 5001 < file            # into the board's memory, then its /tmp
    nc 192.168.1.50 5002 > copy            # back out of the board's memory

Taking over a connection whose peer is already sending (as `nc` does, and iperf3 does not) needs one more step, which
`toe::takeover` in `toe.h` does for both programs: the flow is first put on *hold*, claiming and dropping the
connection's segments, until what Linux had already received has been read out of the socket; only then are the
sequence numbers taken.  The peer retransmits what was dropped.

### Receiving into the file itself: the `toepages` kernel driver

With the buffer in the program, a received stream still has to be copied into the file, and on this CPU that copy
is the whole cost of a download.  `tools/toeperf/kernel/` is a small kernel driver that gives the engine the pages
of the (tmpfs) file instead, so that what the engine writes is the file:

* `TOEPAGES_GET` on `/dev/toepages` takes a range of a tmpfs file, adds the pages it lacks, holds them all and
  returns their frame numbers.  New pages are not cleared, and they are added many at a time
  (`shmem_add_new_folios()`, which the driver's `install.sh` appends to `mm/shmem.c`): one at a time tmpfs takes
  about 90 microseconds a page here, whoever asks (`write()`, `fallocate()`), which alone would hold a download to
  some 190 Mbit/s.
* the driver then makes memory and the caches agree, as `scrub()` does, with a block of its own the size of the L2
  cache;
* `TOEPAGES_DONE` says how many bytes the engine wrote: they become the file's contents, and unused pages leave it.

`toexfer recv -o <file on tmpfs>` uses the driver when it is there (`--copy` does not), 4 MB of the file at a time.
A stream rarely starts on a page boundary of the file, since Linux has usually received something before the
engine takes over, so the DMA master has a start offset (`RX_START`): receiving begins part way into the first page,
and the bytes before are left alone (the writes to memory have byte enables).

Measured on the board (Vivado build, 100 MHz), 100 MB from `nc` on a PC into a file in `/tmp`, SHA-256 compared:

| | time | rate |
|---|---|---|
| `wget`, Linux's TCP (20 MB) | 22.4 s | 7 Mbit/s |
| `toexfer recv --copy`: the engine, then a copy into the file | 7.9 s | 101 Mbit/s |
| `toexfer recv`: the engine writing the file's pages | 2.5 s | 317 Mbit/s |

Of the 2.5 s, 0.6 s is getting pages from the kernel and 0.3 s loading their addresses into the engine, during
which the engine is stopped; it receives at wire speed in between.  The page tables hold 4 MB, so this happens 25
times in 100 MB.

The driver is for the 6.9 kernel the ROM's was built from (`https://github.com/jrrk2/linux.git`, branch
`rv32-sonata-litex`); `kernel/vc707.config` is a configuration for this SoC on top of `tinyconfig`:

    kernel/install.sh <linux tree>
    make ARCH=riscv CROSS_COMPILE=riscv32-buildroot-linux-gnu- tinyconfig
    scripts/kconfig/merge_config.sh -m .config <tools/toeperf>/kernel/vc707.config && make ... olddefconfig Image

The ROM in this project still holds the original kernel, which has no such driver: there `toexfer` copies.

Not handled, by design: IPv6, IP options and fragments (such datagrams go to Linux), TCP timestamps (the program turns
them off in Linux before the connection is made), SACK (the peer's SACK blocks are skipped), `iperf3 --bidir`, 64-bit
UDP counters, segments over 1460 and datagrams over 1472 bytes.  A test that cannot be offloaded runs through Linux's
sockets instead and says so.

## Control

No bus interface, no driver, no device tree node.  Linux sends Ethernet frames of type 0x88B5 that begin "TO" through
the ordinary interface (a packet socket); `toe_ltx` takes them out of the transmit stream, so they never reach the MAC,
and each is answered by one frame of the same type on the receive path with a flow's state.  The frame formats are in
`toe_ltx.sv` and `toe_reply.sv`, the registers in `toe_flow.sv`.

## Using it

The ROM starts `toeperf`, an iperf3-compatible server, at boot (`/etc/init.d/rcS`; log in `/tmp/toeperf.log`).  From a
PC on the same network (the board is 192.168.1.50):

    iperf3 -c 192.168.1.50              # TCP, PC sends, the engine receives
    iperf3 -c 192.168.1.50 -R           # TCP, the engine sends
    iperf3 -c 192.168.1.50 -P 4 [-R]    # four streams, one flow each
    iperf3 -c 192.168.1.50 -u -b 0      # UDP at full rate; add -R for the engine to send

On the board, `toeperf --soft` is the same server through Linux's sockets: the figure to compare against.
`toeperf -v` logs each flow's counters; `--flows n` limits the flows used, `--rto` sets the retransmission timeout.

## Building

The project runs like the others (Synthesize, Place & Route, ...).  "Timing analysis against the XDC" is off in the
synthesis options: the XDC defines the Ethernet clocks with `get_nets`, which the mapper's reader does not take.

`tools/toeperf/` holds the software:

* `toeperf.cpp`: the server.  For the board: an RV32IMA, ilp32 (soft float) Linux compiler with a glibc no newer than
  the root filesystem's 2.43, e.g. Buildroot with `BR2_riscv_custom`, `BR2_RISCV_ISA_RVM`, `BR2_RISCV_ISA_RVA`,
  `BR2_RISCV_32`, `BR2_RISCV_ABI_ILP32`, glibc and C++:

      riscv32-buildroot-linux-gnu-g++ -std=c++17 -Os -fno-exceptions -fno-rtti -static-libstdc++ -static-libgcc \
          -Wl,--gc-sections,--as-needed -ffunction-sections -fdata-sections -o toeperf toeperf.cpp

* `rompack.cpp` (`g++ -std=c++17 -O2 -o rompack rompack.cpp -llzma`): puts files into the ROM's root filesystem and
  moves the device tree's `linux,initrd-end`.  This project's ROM is `vc707_romlinux`'s with two files:

      rompack ../vc707_romlinux-src/xilinx_vc707_rom.init xilinx_vc707_rom.init toeperf:/bin/toeperf:755 rcS:/etc/init.d/rcS:755

  It prints the ROM's size in words; `rom[0:N-1]` in `xilinx_vc707.v` must agree.  The ROM's 640 block RAMs hold
  655360 words, so there is room for about 10 KB more before it grows.

* `toexfer.cpp`: the memory transfer program above; `toe.h` is what the two programs share.  The ROM has no room
  for it beside `toeperf` in Vivado's block RAM budget, so fetch it: `wget http://<pc>:8000/toexfer`.

* `sim/`: the engine's RTL between two real Linux kernels, see below.

## Verification

`tools/toeperf/sim/toe_sim.cpp` Verilates `eth_toe` and puts a user-mode Linux instance on each side: one is the PC,
running the stock iperf3 client; the other is the board's Linux, running `toeperf` with real `TCP_REPAIR` and packet
sockets.  The MAC is modelled at line rate, and frames can be dropped on the wire.  Memory is a model of LiteDRAM's port on a
file that the board's side can read (`toexfer --mem-file`), with a stand-in for the CPU doing random reads and writes
through the arbiter all the while and checking them.  With `--mem uml` the memory is instead the board kernel's own
(user-mode Linux keeps its physical memory in a file), so the engine writes into pages that kernel names: that is how
the `toepages` driver is tested, built into the user-mode kernel (`toexfer --ram-base 0`).  No privileges and no
board are needed:

    UML=<uml build> sim/build.sh <build>
    UML=<uml build> SERVER="-v --rto 5000" sim/run.sh <build> <run> --loss-in 0.01 --loss-out 0.01 -- "-t 3 ; -t 3 -R ; -u -b 0 -t 2"

The simulation runs some 36 times slower than real time, so iperf3's own figures there are that much lower; the
engine's clock gives the rate it would see (`toeperf -v`).
