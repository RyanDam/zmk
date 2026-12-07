/*
 * Fixed-address PSRAM placement for the UI (secondary) image.
 *
 * This panel ignores RASET, so LVGL must emit whole frames; the render buffers
 * cannot fit the ~92 KiB core-1 internal block and the secondary image's
 * linker defines no external-memory region. An explicit section address needs
 * no region, so no RTOS linker patch. Unclaimed, `ld` parks them in IDT_LIST
 * and the byte counts in the same log describe an image that cannot boot.
 *
 * Keep CONFIG_ESP_SPIRAM off this image: with it, __esp_platform_app_start()
 * runs esp_init_psram() on core 1, reprogramming the MSPI clock and flash
 * tuning while core 0 executes XIP from that bus (soc/espressif/esp32s3/soc.c:62).
 * Core 0 owns the controller; this image only touches a core-0-mapped address.
 *
 * The address is a contract: above everything the primary image places in
 * PSRAM, below the end of its mapping. Wrong is loud: first write faults on
 * core 1, reported by fatal relay + `crash`.
 *
 * This snippet is included just before `.flash.rodata_end`, whose symbols are
 * the primary image's DROM reservation size: the location counter MUST be
 * handed back, hence the save/restore.
 */

#if defined(CONFIG_ZMK_TAB1A_APPCPU_PSRAM_LINK)

__appcpu_dram_loc = .;

.appcpu_ext_ram CONFIG_ZMK_TAB1A_APPCPU_PSRAM_VADDR (NOLOAD) :
{
	__appcpu_ext_ram_start = .;
	*(.ext_ram_noinit.*)
	*(.ext_ram.bss*)
	KEEP(*(.lvgl_heap*))
	KEEP(*(.lvgl_buf*))
	. = ALIGN(16);
	__appcpu_ext_ram_end = .;
}

. = __appcpu_dram_loc;

#endif /* CONFIG_ZMK_TAB1A_APPCPU_PSRAM_LINK */
