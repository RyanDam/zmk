/*
 * Copyright (c) 2020 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#define DT_DRV_COMPAT zmk_behavior_reset

#include <zephyr/device.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/logging/log.h>

#include <drivers/behavior.h>

#include <zmk/behavior.h>

#if IS_ENABLED(CONFIG_RETENTION_BOOT_MODE)

#include <zephyr/retention/bootmode.h>

#endif /* IS_ENABLED(CONFIG_RETENTION_BOOT_MODE) */

#if IS_ENABLED(CONFIG_SOC_FAMILY_ESPRESSIF_ESP32)

#include <zephyr/sys/sys_io.h>

#if IS_ENABLED(CONFIG_SHELL)
#include <zephyr/shell/shell.h>
#endif /* IS_ENABLED(CONFIG_SHELL) */

#include <dt-bindings/zmk/reset.h>

#endif /* IS_ENABLED(CONFIG_SOC_FAMILY_ESPRESSIF_ESP32) */

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)
struct behavior_reset_config {
#if IS_ENABLED(CONFIG_RETENTION_BOOT_MODE)
    enum BOOT_MODE_TYPES boot_mode;
#else
    int type;
#endif /* IS_ENABLED(CONFIG_RETENTION_BOOT_MODE) */
};

#if IS_ENABLED(CONFIG_SOC_FAMILY_ESPRESSIF_ESP32)
#include <zephyr/drivers/watchdog.h>

#include <soc/rtc_cntl_reg.h>

/*
 * Entering ROM download mode needs the OPTION1 force bit (RTC domain, so it
 * survives resets) to be set when the ROM starts, and the D+/D- pads to be
 * unclaimed: with the app's USB-OTG still driving them the ROM's download
 * CDC enumerates on no host. A soft reset alone shows busy pads; a watchdog
 * reset alone lets the app boot and reclaim them — so the entry is a
 * two-stage handshake. Stage A parks the pads with a watchdog reset and
 * leaves a token in the RTC-domain STORE0 register (not OPTION1: a hard
 * reset ignores the force bit anyway). Stage B, before any driver binds,
 * arms OPTION1 while the pads are still fresh and soft-resets; the ROM then
 * starts download mode with visible USB. If that reset also ignored the
 * bit, the stale token is cleared so the device keeps booting.
 */
#define ESPBOOT_STAGE_2_TOKEN 0xe5b007c0
#define ESPBOOT_WATCHED_TOKEN 0xe5b007c1

static int esp_download_boot_check(void) {
    uint32_t token = sys_read32(RTC_CNTL_STORE0_REG);

    if (token == ESPBOOT_STAGE_2_TOKEN) {
        sys_write32(ESPBOOT_WATCHED_TOKEN, RTC_CNTL_STORE0_REG);
        sys_write32(RTC_CNTL_FORCE_DOWNLOAD_BOOT, RTC_CNTL_OPTION1_REG);
        sys_reboot(SYS_REBOOT_WARM);
    }
    if (token != 0) {
        sys_write32(0, RTC_CNTL_STORE0_REG);
        sys_write32(0, RTC_CNTL_OPTION1_REG);
    }

    return 0;
}

SYS_INIT(esp_download_boot_check, PRE_KERNEL_1, 0);

static void esp_wdt_stage_noop(const struct device *dev, int channel_id) {
    ARG_UNUSED(dev);
    ARG_UNUSED(channel_id);
}

static void esp_download_reboot(void) {
    struct wdt_timeout_cfg cfg = {
        .window.min = 0,
        .window.max = 200, /* ms per stage; the reset bites ~400 ms in */
        .callback = esp_wdt_stage_noop,
        .flags = WDT_FLAG_RESET_SOC,
    };
    /* `okay` status is not enough to have a device object: it exists only when
     * the driver for this node's compatible is configured too, and referencing
     * the node without it is a link error.
     */
#if DT_NODE_HAS_STATUS(DT_NODELABEL(wdt0), okay) && IS_ENABLED(CONFIG_WDT_ESP32)
    const struct device *const wdt = DEVICE_DT_GET(DT_NODELABEL(wdt0));
#else
    const struct device *const wdt = NULL;
#endif

    LOG_INF("espboot: watchdog-resetting into download mode");
    if (device_is_ready(wdt) && wdt_install_timeout(wdt, &cfg) >= 0 && wdt_setup(wdt, 0) == 0) {
        sys_write32(ESPBOOT_STAGE_2_TOKEN, RTC_CNTL_STORE0_REG);
        while (true) {
        } /* spin: keeps USB drivers from feeding the watchdog */
    }
    sys_reboot(SYS_REBOOT_WARM); /* no watchdog: plain reboot (stage B still runs) */
}

#if IS_ENABLED(CONFIG_SHELL)
/* The same entry a keymap's `&espboot` gives, for a shell session: once the
 * app owns the USB pins there is no other way back to the ROM loader without
 * touching the board.
 */
static int espboot_shell(const struct shell *shell, size_t argc, void **argv) {
    ARG_UNUSED(argc);
    ARG_UNUSED(argv);
    shell_print(shell, "espboot: entering download mode");
    esp_download_reboot();
    return 0; /* never reached */
}

SHELL_CMD_REGISTER(espboot, NULL, "Reboot into the ESP download loader (USB/UART)", espboot_shell);
#endif /* IS_ENABLED(CONFIG_SHELL) */
#endif /* IS_ENABLED(CONFIG_SOC_FAMILY_ESPRESSIF_ESP32) */

static int on_keymap_binding_pressed(struct zmk_behavior_binding *binding,
                                     struct zmk_behavior_binding_event event) {
    const struct device *dev = zmk_behavior_get_binding(binding->behavior_dev);
    const struct behavior_reset_config *cfg = dev->config;

#if IS_ENABLED(CONFIG_RETENTION_BOOT_MODE)
    int ret = bootmode_set(cfg->boot_mode);
    if (ret < 0) {
        LOG_ERR("Failed to set the bootloader mode (%d)", ret);
        return ZMK_BEHAVIOR_OPAQUE;
    }

    sys_reboot(SYS_REBOOT_WARM);
#else
#if IS_ENABLED(CONFIG_SOC_FAMILY_ESPRESSIF_ESP32)
    if (cfg->type == RST_ESP_DOWNLOAD) {
        esp_download_reboot();
    } else
#endif /* IS_ENABLED(CONFIG_SOC_FAMILY_ESPRESSIF_ESP32) */
    {
        // See
        // https://github.com/adafruit/Adafruit_nRF52_Bootloader/blob/d6b28e66053eea467166f44875e3c7ec741cb471/src/main.c#L107
        sys_reboot(cfg->type);
    }
#endif /* IS_ENABLED(CONFIG_RETENTION_BOOT_MODE) */

    return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api behavior_reset_driver_api = {
    .binding_pressed = on_keymap_binding_pressed,
    .locality = BEHAVIOR_LOCALITY_EVENT_SOURCE,
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
    .get_parameter_metadata = zmk_behavior_get_empty_param_metadata,
#endif // IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
};

#define RST_INST(n)                                                                                \
    static const struct behavior_reset_config behavior_reset_config_##n = {                        \
        COND_CODE_1(                                                                               \
            IS_ENABLED(CONFIG_RETENTION_BOOT_MODE),                                                \
            (DT_INST_PROP(n, bootloader) ? BOOT_MODE_TYPE_BOOTLOADER : BOOT_MODE_TYPE_NORMAL),     \
            (.type = DT_INST_PROP(n, type))),                                                      \
    };                                                                                             \
    BEHAVIOR_DT_INST_DEFINE(n, NULL, NULL, NULL, &behavior_reset_config_##n, POST_KERNEL,          \
                            CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &behavior_reset_driver_api);

DT_INST_FOREACH_STATUS_OKAY(RST_INST)

#endif /* DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT) */
