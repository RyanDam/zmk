/*
 * Copyright (c) 2020 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#define RST_WARM 0x00
#define RST_COLD 0x01

// AdaFruit nrf52 Bootloader Specific. See
// https://github.com/adafruit/Adafruit_nRF52_Bootloader/blob/d6b28e66053eea467166f44875e3c7ec741cb471/src/main.c#L107

#define RST_UF2 0x57

// ESP32 (ROM download mode): set the RTC-domain force-download bit, then
// reboot — the ROM enters the serial/JTAG bootloader regardless of the BOOT
// strap. esptool clears the bit before its post-flash reset; a power cycle
// clears it too.
#define RST_ESP_DOWNLOAD 0x5C