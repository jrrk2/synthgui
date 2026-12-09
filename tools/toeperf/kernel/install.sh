#!/bin/sh
# SPDX-License-Identifier: MIT
# Put the toepages driver into a Linux source tree (6.9 or later; it is built
# in, with a function of its own appended to mm/shmem.c):
#   kernel/install.sh <linux tree>      then CONFIG_TOEPAGES=y
set -e
here=$(cd "$(dirname "$0")" && pwd)
tree=${1:?linux source tree}
cp "$here/toepages.c" "$tree/drivers/misc/toepages.c"
cp "$here/toepages.h" "$tree/include/uapi/linux/toepages.h"
sed -i '/^\/\* toepages (drivers\/misc\/toepages.c)/,$d' "$tree/mm/shmem.c"
cat "$here/toepages_shmem.c" >> "$tree/mm/shmem.c"
grep -q toepages "$tree/drivers/misc/Makefile" || echo 'obj-$(CONFIG_TOEPAGES)	+= toepages.o' >> "$tree/drivers/misc/Makefile"
grep -q 'config TOEPAGES' "$tree/drivers/misc/Kconfig" || sed -i '0,/^config /s//config TOEPAGES\
	bool "A tmpfs file\x27s pages for a DMA master to fill (VC707 offload engine)"\
	depends on SHMEM\
	help\
	  \/dev\/toepages: hands out the page frames of a range of a tmpfs file,\
	  not cleared, for a device that writes memory directly, and makes what\
	  it wrote the file\x27s contents.  See drivers\/misc\/toepages.c.\
\
config /' "$tree/drivers/misc/Kconfig"
echo "toepages installed in $tree"
