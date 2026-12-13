/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 *
 * Structural GIF validation for the upload path. Mirrors the checks the Tab's
 * AnimatedGIF decoder applies, so a gif it would reject is refused at upload
 * instead of surfacing later as a black background.
 */

#include <errno.h>
#include <string.h>

#include <zmk/assets.h>

#include "gif_validate.h"

/* AnimatedGIF is built for 480x320 panels: it rejects a canvas wider than 480
 * outright (GIF_TOO_WIDE), and a taller gif could only render off this panel. */
#define GIF_MAX_W 480
#define GIF_MAX_H 320

/* Window the structural walk pulls the blob through. Small on purpose: the
 * flush work runs on a 16 KiB stack. */
#define GIF_CHUNK 512

struct gif_reader {
    const struct zmk_asset_info *asset;
    uint32_t base; /* asset offset of buf[0]      */
    uint32_t fill; /* valid bytes in buf          */
    uint32_t off;  /* next byte offset within buf */
    uint8_t buf[GIF_CHUNK];
};

/* Next byte, or -1 at EOF / read error. zmk_asset_read() fills exactly what is
 * asked or fails, so the window only ever shrinks at the end of the blob. */
static int gr_byte(struct gif_reader *r) {
    uint32_t next, want;

    if (r->off < r->fill) {
        return r->buf[r->off++];
    }
    next = r->base + r->fill;
    if (next >= r->asset->len) {
        return -1;
    }
    want = r->asset->len - next;
    if (want > sizeof(r->buf)) {
        want = sizeof(r->buf);
    }
    if (zmk_asset_read(r->asset, next, r->buf, want) != 0) {
        return -1;
    }
    r->base = next;
    r->fill = want;
    r->off = 0;
    return r->buf[r->off++];
}

/* Advance past @p n bytes; the window is re-anchored when the skip leaves it. */
static int gr_skip(struct gif_reader *r, uint32_t n) {
    uint32_t cur = r->base + r->off;
    uint32_t target;

    if (n > r->asset->len - cur) {
        return -1;
    }
    target = cur + n;
    if (target >= r->base + r->fill) {
        r->base = target;
        r->fill = 0;
        r->off = 0;
    } else {
        r->off = target - r->base;
    }
    return 0;
}

static int gr_read(struct gif_reader *r, uint8_t *out, uint32_t n) {
    uint32_t i;
    int b;

    for (i = 0; i < n; i++) {
        b = gr_byte(r);
        if (b < 0) {
            return -1;
        }
        out[i] = (uint8_t)b;
    }
    return 0;
}

/* One data sub-block chain ([len][data])*[0]; -1 on truncation. */
static int gr_subblocks(struct gif_reader *r) {
    for (;;) {
        int len = gr_byte(r);

        if (len < 0) {
            return -1;
        }
        if (len == 0) {
            return 0;
        }
        if (gr_skip(r, (uint32_t)len) != 0) {
            return -1;
        }
    }
}

static void fail(char *reason, size_t reason_len, const char *msg) {
    strncpy(reason, msg, reason_len - 1);
    reason[reason_len - 1] = '\0';
}

int zmk_gif_validate(const struct zmk_asset_info *asset, char *reason, size_t reason_len) {
    struct gif_reader r = {.asset = asset};
    uint8_t hdr[13];
    uint16_t width, height;
    uint32_t gct;

    if (asset == NULL || reason == NULL || reason_len == 0) {
        return -EINVAL;
    }
    reason[0] = '\0';

    if (asset->len < 13) {
        fail(reason, reason_len, "gif too short");
        return -EINVAL;
    }
    if (gr_read(&r, hdr, sizeof(hdr)) != 0) {
        fail(reason, reason_len, "gif truncated");
        return -EINVAL;
    }
    if (memcmp(hdr, "GIF87a", 6) != 0 && memcmp(hdr, "GIF89a", 6) != 0) {
        fail(reason, reason_len, "not a gif (bad header)");
        return -EINVAL;
    }
    width = hdr[6] | (hdr[7] << 8);
    height = hdr[8] | (hdr[9] << 8);
    if (width == 0 || height == 0) {
        fail(reason, reason_len, "gif has zero dimensions");
        return -EINVAL;
    }
    if (width > GIF_MAX_W) {
        fail(reason, reason_len, "gif too wide (max 480)");
        return -EINVAL;
    }
    if (height > GIF_MAX_H) {
        fail(reason, reason_len, "gif too tall (max 320)");
        return -EINVAL;
    }

    gct = (hdr[10] & 0x80) ? 3u << ((hdr[10] & 0x07) + 1) : 0;
    if (gr_skip(&r, gct) != 0) {
        fail(reason, reason_len, "gif truncated");
        return -EINVAL;
    }

    for (;;) {
        int b = gr_byte(&r);

        if (b < 0) {
            fail(reason, reason_len, "gif missing trailer");
            return -EINVAL;
        }
        if (b == 0x3b) { /* trailer: must be the final byte */
            if (gr_byte(&r) >= 0) {
                fail(reason, reason_len, "gif has trailing data");
                return -EINVAL;
            }
            return 0;
        }
        if (b == 0x21) { /* extension: label + sub-blocks */
            uint8_t label;

            if (gr_read(&r, &label, 1) != 0) {
                fail(reason, reason_len, "gif truncated");
                return -EINVAL;
            }
            if (gr_subblocks(&r) != 0) {
                fail(reason, reason_len, "gif truncated");
                return -EINVAL;
            }
        } else if (b == 0x2c) { /* image descriptor + LCT + LZW + sub-blocks */
            uint8_t idesc[9];
            uint32_t lct;
            uint16_t fx, fy, fw, fh;

            if (gr_read(&r, idesc, sizeof(idesc)) != 0) {
                fail(reason, reason_len, "gif truncated");
                return -EINVAL;
            }
            fx = idesc[0] | (idesc[1] << 8);
            fy = idesc[2] | (idesc[3] << 8);
            fw = idesc[4] | (idesc[5] << 8);
            fh = idesc[6] | (idesc[7] << 8);
            /* AnimatedGIF rejects a frame that falls outside the canvas. */
            if ((uint32_t)fx + fw > width || (uint32_t)fy + fh > height) {
                fail(reason, reason_len, "gif frame outside canvas");
                return -EINVAL;
            }
            lct = (idesc[8] & 0x80) ? 3u << ((idesc[8] & 0x07) + 1) : 0;
            if (gr_skip(&r, lct) != 0) {
                fail(reason, reason_len, "gif truncated");
                return -EINVAL;
            }
            if (gr_byte(&r) < 0) { /* LZW minimum code size */
                fail(reason, reason_len, "gif truncated");
                return -EINVAL;
            }
            if (gr_subblocks(&r) != 0) {
                fail(reason, reason_len, "gif truncated");
                return -EINVAL;
            }
        } else {
            fail(reason, reason_len, "unknown gif block");
            return -EINVAL;
        }
    }
}