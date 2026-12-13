/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 *
 * Pre-flight structural check for uploaded GIFs.
 *
 * The Tab's gif widget is AnimatedGIF (the decoder behind LVGL's lv_gif). It
 * only opens a GIF with a valid block structure, a GIF87a/GIF89a header and a
 * canvas no wider than 480 px; anything else fails at render time as a black
 * background with no cause. Validating the blob at upload_end turns that into
 * a specific error and keeps art that could only ever render black out of the
 * manifest.
 */

#pragma once

#include <stddef.h>

#include <zmk/assets.h>

/** True when @p asset is a GIF this device's decoder can open. On failure
 *  @p reason gets a short human-readable cause (truncated to @p reason_len).
 *  @retval 0 / -EINVAL */
int zmk_gif_validate(const struct zmk_asset_info *asset, char *reason, size_t reason_len);