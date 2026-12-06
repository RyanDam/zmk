/*
 * Fixed-address PSRAM placement for the UI (secondary) image — a19 WP1b.
 *
 * Why this exists: the UI image's linker defines no external-memory region, so the
 * render buffers that the product image puts in PSRAM have nowhere to go here. They are
 * not merely large — `.ext_ram.bss` holds `axs_rotate_frame` (307,200 B) and `.lvgl_buf`
 * holds a full frame, because this panel ignores RASET and so LVGL must emit whole frames.
 * A core-1 block of 512 KiB total, ~92 KiB of which is all it gets, cannot hold them.
 * Unclaimed, `ld` parks them in `IDT_LIST` and reports an overflow there; the byte count
 * it prints for `dram0_1_seg` in the same log then describes an image that cannot boot.
 *
 * Why an address instead of a region: `ext_dram_seg`/`ext_iram_seg` are defined only in
 * the primary image's view of the external window (`zephyr/soc/espressif/esp32s3/default.ld`
 * gates them, and the secondary image's MEMORY ends up with iram0_1/dram0_1/irom0_1/drom0_1
 * only), and giving the secondary image one would mean patching the RTOS linker. Naming an
 * explicit address on the section does not need a region at all, so the whole thing lives
 * in this repo. It also keeps `CONFIG_ESP_SPIRAM` off this image on purpose: with it set,
 * `__esp_platform_app_start()` would run `esp_init_psram()` on core 1
 * (`zephyr/soc/espressif/esp32s3/soc.c:62`), reprogramming the MSPI clock and flash tuning
 * registers while core 0 is executing from that same bus — see the header of
 * `esp-port/bringup/tab1a-appcpu-psram.conf`. Core 0 owns the controller; this image only
 * ever touches an address core 0 has already mapped (a19 P0.5 M1–M4, `psram_probe.c`).
 *
 * The address is a contract with the primary image, not a free choice. `CONFIG_ESP_SPIRAM`
 * maps the whole PSRAM as one contiguous block starting just after the primary image's
 * reserved rodata, so this slice has to sit above everything the primary image places in
 * PSRAM and below the end of its mapping; `esp-port/bringup/tab1a-sram-budget.py` checks
 * the first half of that against the primary image's link. Getting it wrong is loud and
 * survivable: the first write faults on core 1, which the fatal relay and `crash` report,
 * and core 0 keeps its console.
 *
 * `snippets-sections.ld` is included just before `.flash.rodata_end`, whose symbols are
 * the primary image's DROM reservation size, so the location counter MUST be handed back
 * when this section is done. Hence the save/restore around it.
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
