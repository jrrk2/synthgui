synthgui for Linux
==================

The Qt front end for the open FPGA flow (Verilator mapper, nextpnr-himbaechel, prjxray bitstream, openFPGALoader),
for x86-64 Linux. It is one program, bin/synthgui: Qt and the tools are linked into it, with their libraries (Boost,
Tcl, libusb, libftdi, hidapi, zlib, the C++ runtime). Built on Ubuntu 24.04; it also runs on Ubuntu 26.04 and Debian 13
(the release is checked on all three), and should on any distribution of the last few years.

From the system it loads only the C library, libudev and the X11 libraries Qt draws the window with, which a desktop
install already has. On a minimal or server install (or in a container), Debian and Ubuntu name them:

RUNTIME: libxcb1 libxcb-cursor0 libxcb-icccm4 libxcb-image0 libxcb-keysyms1 libxcb-randr0 libxcb-render0 libxcb-render-util0 libxcb-shape0 libxcb-shm0 libxcb-sync1 libxcb-xfixes0 libxcb-xkb1 libx11-6 libx11-xcb1 libxkbcommon0 libxkbcommon-x11-0 libfontconfig1 libfreetype6 libudev1

so: sudo apt install <those names>. Fedora: libxcb xcb-util-cursor xcb-util-image xcb-util-keysyms xcb-util-renderutil
xcb-util-wm libX11-xcb libxkbcommon-x11 fontconfig freetype.

To put synthgui, with its icon, in your application menu, run ./install-desktop.sh once (it writes to ~/.local/share only).

Start bin/synthgui. The folder can live anywhere, but keep it together: synthgui finds the tools' data, the chip
databases and the example projects (projects/) relative to bin/. Headless batch runs work with QT_QPA_PLATFORM=offscreen:

    QT_QPA_PLATFORM=offscreen bin/synthgui --project projects/sonata_johnson.json --run all


Programming a board: one-off udev rule
--------------------------------------

openFPGALoader opens the board's FTDI USB chip directly, which Linux only lets root do until a udev rule gives it
to your user. Once per PC:

    sudo cp 99-openfpgaloader.rules /etc/udev/rules.d/
    sudo udevadm control --reload-rules && sudo udevadm trigger
    sudo usermod -a -G plugdev $USER          # then log out and back in

Check with

    bin/synthgui --tool openFPGALoader --scan-usb
    bin/synthgui --tool openFPGALoader -c ft4232 --detect          (Sonata: xc7a50t)
    bin/synthgui --tool openFPGALoader -c digilent --detect        (VC707: xc7vx485t)

(openFPGALoader is linked into synthgui; --tool runs it, as the flow does.)


Sonata: copying a UF2 instead
-----------------------------

The Sonata can also be programmed by copying the .uf2 file the "UF2" step writes (top.bit.slot1.uf2 in the
project's work directory) to the board's SONATA drive. The project's "Program (SONATA drive)" step copies to
/Volumes/SONATA, the macOS name of that drive; on Linux edit the step to use where the desktop mounts it (usually
/media/$USER/SONATA) or copy the file by hand.


Notes
-----

- Work directories default to ~/synthgui-work/<project>.
- The steps run through /bin/bash.
