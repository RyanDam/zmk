# SPDX-License-Identifier: MIT
#
# a19: replacement "signing" script for cobantab1a APPCPU images, passed
# as -DSIGNING_SCRIPT so Zephyr skips cmake/mcuboot.cmake.
#
# The ESP32-S3 appcpu linker (soc/espressif/esp32s3/default_appcpu.ld)
# requires CONFIG_BOOTLOADER_MCUBOOT=y for its 0x20 header pad, which
# drags in the imgtool sign step — but the AMP loader (esp32s3-mp.c)
# reads the linker-emitted load header at 0x20, not an MCUboot
# signature, and this workspace has no mcuboot/imgtool at all. The
# plain zephyr.bin is final; an imgtool header in front of it would in
# fact push the load header past the loader's magic check. Hence: a
# deliberately empty signing script.
