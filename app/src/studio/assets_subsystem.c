/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

/*
 * Studio `assets` subsystem: manifest list/activate, chunked upload and
 * delete. Maps proto <-> the plain-C seams (zmk_anim_*, asset_upload.h)
 * and encodes — never touches flash or store internals directly.
 */

#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(zmk_studio, CONFIG_ZMK_STUDIO_LOG_LEVEL);

#include <pb_encode.h>

#include <zmk/assets.h>
#include <zmk/events/anim_config_changed.h>
#include <zmk/studio/rpc.h>

#if IS_ENABLED(CONFIG_ZMK_STUDIO_ASSET_UPLOAD)
#include "asset_upload.h"
#endif

#if IS_ENABLED(CONFIG_ZMK_DISPLAY_ANIM)
#include "../display/anim.h"
#endif

#include "../ui_link/state.h"

ZMK_RPC_SUBSYSTEM(assets)

#define ASSETS_RESPONSE(type, ...) ZMK_RPC_RESPONSE(assets, type, __VA_ARGS__)

#define ZMK_RPC_SUBSYSTEM_HANDLER_EX(prefix, request, func_name, _security)                        \
    STRUCT_SECTION_ITERABLE(zmk_rpc_subsystem_handler, prefix##_subsystem_handler_##request) = {   \
        .func = func_name,                                                                         \
        .subsystem_choice = zmk_studio_Request_##prefix##_tag,                                     \
        .request_choice = zmk_##prefix##_Request_##request##_tag,                                  \
        .security = _security,                                                                     \
    };

static bool encode_asset_list(pb_ostream_t *stream, const pb_field_t *field, void *const *arg) {
    for (int i = 0; i < zmk_asset_count(); i++) {
        const struct zmk_asset_info *a = zmk_asset_get(i);

        if (a == NULL) {
            continue;
        }

        zmk_assets_AssetInfo info = zmk_assets_AssetInfo_init_zero;

        info.kind = a->kind;
        info.fps = a->fps;
        info.len = a->len;
        snprintk(info.name, sizeof(info.name), "%s", a->name);

        if (!pb_encode_tag_for_field(stream, field)) {
            return false;
        }
        if (!pb_encode_submessage(stream, &zmk_assets_AssetInfo_msg, &info)) {
            return false;
        }
    }
    return true;
}

zmk_studio_Response assets_list_assets(const zmk_studio_Request *req) {
    zmk_assets_ListAssetsResponse resp = zmk_assets_ListAssetsResponse_init_zero;

    resp.assets.funcs.encode = encode_asset_list;
    resp.ready = zmk_asset_ready();
    resp.generation = zmk_assets_generation(); /* 0 = factory image */
    (void)zmk_assets_free_bytes(&resp.free_bytes);
#if IS_ENABLED(CONFIG_ZMK_DISPLAY_ANIM)
    snprintk(resp.active, sizeof(resp.active), "%s", zmk_anim_active_get());
#elif IS_ENABLED(CONFIG_ZMK_UI_REMOTE_CLIENT)
    /* No anim engine here: report the active asset the UI core mirrored up. */
    snprintk(resp.active, sizeof(resp.active), "%s", zmk_ui_state_client_active_asset());
#endif

    return ASSETS_RESPONSE(list_assets, resp);
}

zmk_studio_Response assets_activate_asset(const zmk_studio_Request *req) {
#if IS_ENABLED(CONFIG_ZMK_DISPLAY_ANIM)
    const char *name = req->subsystem.assets.request_type.activate_asset.name;
    int err = zmk_anim_active_set(name);

    if (err != 0) {
        LOG_WRN("assets RPC: cannot activate \"%s\" (not an available GIF)", name);
        return ZMK_RPC_SIMPLE_ERR(GENERIC);
    }

    return ASSETS_RESPONSE(activate_asset, true);
#else
    return ZMK_RPC_SIMPLE_ERR(GENERIC);
#endif
}

zmk_studio_Response assets_delete_asset(const zmk_studio_Request *req) {
#if IS_ENABLED(CONFIG_ZMK_STUDIO_ASSET_UPLOAD)
    const char *name = req->subsystem.assets.request_type.delete_asset.name;
    bool deleted = false;
    int err = zmk_asset_store_delete(name, &deleted);

    if (err != 0) {
        LOG_WRN("assets RPC: delete \"%s\" failed (err %d)", name, err);
        return ZMK_RPC_SIMPLE_ERR(GENERIC);
    }
    if (!deleted) {
        /* Not in the manifest: built-in or unknown name. */
        LOG_INF("assets RPC: delete \"%s\" - no manifest entry", name);
        return ZMK_RPC_SIMPLE_ERR(GENERIC);
    }
    LOG_INF("assets RPC: deleted \"%s\"", name);
    return ASSETS_RESPONSE(delete_asset, true);
#else
    return ZMK_RPC_SIMPLE_ERR(GENERIC);
#endif
}

/* Background art settings (pad10a's raw 0x63 switch, plus the readability
 * scrim). zmk_anim_bg_set/enabled and zmk_anim_tint_set/get are the persist +
 * apply choke points: both live in the animation engine and take effect within
 * one 200 ms tick. */

#if IS_ENABLED(CONFIG_ZMK_DISPLAY_ANIM)

static zmk_assets_BackgroundConfig background_to_proto(void) {
    zmk_assets_BackgroundConfig out = zmk_assets_BackgroundConfig_init_zero;

    out.enabled = zmk_anim_bg_enabled();
    out.tint_opa = zmk_anim_tint_get();

    return out;
}

zmk_studio_Response assets_get_background(const zmk_studio_Request *req) {
    return ASSETS_RESPONSE(get_background, background_to_proto());
}

zmk_studio_Response assets_set_background(const zmk_studio_Request *req) {
    const zmk_assets_SetBackgroundRequest *in =
        &req->subsystem.assets.request_type.set_background;

    if (in->has_enabled) {
        zmk_anim_bg_set(in->enabled.value);
    }
    if (in->has_tint_opa) {
        zmk_anim_tint_set((uint8_t)CLAMP(in->tint_opa.value, 0u, 255u));
    }

    return ASSETS_RESPONSE(set_background, background_to_proto());
}

#endif /* CONFIG_ZMK_DISPLAY_ANIM */

/* Chunked upload: thin maps onto asset_upload.h (SECURED writes; one
 * session at a time; the handler never blocks on flash). */

#if IS_ENABLED(CONFIG_ZMK_STUDIO_ASSET_UPLOAD)

zmk_studio_Response assets_upload_begin(const zmk_studio_Request *req) {
    const zmk_assets_UploadBeginRequest *b = &req->subsystem.assets.request_type.upload_begin;
    zmk_assets_UploadBeginResponse resp = zmk_assets_UploadBeginResponse_init_zero;
    const char *err;

    int rc = zmk_asset_upload_begin(b->name, b->size, b->crc32, (uint16_t)b->kind,
                                    (uint16_t)b->fps, &resp.free_bytes, &err);

    resp.accepted = rc == 0;
    if (err != NULL) {
        snprintk(resp.error, sizeof(resp.error), "%s", err);
    }

    return ASSETS_RESPONSE(upload_begin, resp);
}

zmk_studio_Response assets_upload_data(const zmk_studio_Request *req) {
    const zmk_assets_UploadDataRequest *d = &req->subsystem.assets.request_type.upload_data;
    zmk_assets_UploadDataResponse resp = zmk_assets_UploadDataResponse_init_zero;
    const char *err;

    int rc = zmk_asset_upload_data(d->seq, (const uint8_t *)d->data.bytes, d->data.size,
                                   &resp.accepted, &err);

    if (rc != 0 && err != NULL) {
        snprintk(resp.error, sizeof(resp.error), "%s", err);
    }

    return ASSETS_RESPONSE(upload_data, resp);
}

zmk_studio_Response assets_upload_end(const zmk_studio_Request *req) {
    zmk_assets_UploadEndResponse resp = zmk_assets_UploadEndResponse_init_zero;
    const char *err;

    int rc = zmk_asset_upload_end(&resp.free_bytes, &resp.committed, &err);

    if (err != NULL) {
        snprintk(resp.error, sizeof(resp.error), "%s", err);
    }
    if (rc != 0 && !resp.committed && resp.error[0] == '\0') {
        snprintk(resp.error, sizeof(resp.error), "upload end failed (%d)", rc);
    }

    return ASSETS_RESPONSE(upload_end, resp);
}

zmk_studio_Response assets_upload_abort(const zmk_studio_Request *req) {
    bool had_session = zmk_asset_upload_abort() == 0;

    return ASSETS_RESPONSE(upload_abort, had_session);
}

zmk_studio_Response assets_upload_status(const zmk_studio_Request *req) {
    zmk_assets_UploadStatusResponse resp = zmk_assets_UploadStatusResponse_init_zero;

    (void)zmk_asset_upload_status(&resp.active, resp.name, sizeof(resp.name), &resp.accepted);

    return ASSETS_RESPONSE(upload_status, resp);
}

zmk_studio_Response assets_upload_gc(const zmk_studio_Request *req) {
    zmk_assets_UploadGcResponse resp = zmk_assets_UploadGcResponse_init_zero;

    int rc = zmk_asset_upload_gc(&resp.free_bytes);

    resp.ran = rc == 0;

    return ASSETS_RESPONSE(upload_gc, resp);
}

#endif /* CONFIG_ZMK_STUDIO_ASSET_UPLOAD */

ZMK_RPC_SUBSYSTEM_HANDLER_EX(assets, list_assets, assets_list_assets,
                             ZMK_STUDIO_RPC_HANDLER_UNSECURED);
ZMK_RPC_SUBSYSTEM_HANDLER_EX(assets, activate_asset, assets_activate_asset,
                             ZMK_STUDIO_RPC_HANDLER_SECURED);
ZMK_RPC_SUBSYSTEM_HANDLER_EX(assets, delete_asset, assets_delete_asset,
                             ZMK_STUDIO_RPC_HANDLER_SECURED);
#if IS_ENABLED(CONFIG_ZMK_DISPLAY_ANIM)
ZMK_RPC_SUBSYSTEM_HANDLER_EX(assets, get_background, assets_get_background,
                             ZMK_STUDIO_RPC_HANDLER_UNSECURED);
ZMK_RPC_SUBSYSTEM_HANDLER_EX(assets, set_background, assets_set_background,
                             ZMK_STUDIO_RPC_HANDLER_SECURED);
#endif
#if IS_ENABLED(CONFIG_ZMK_STUDIO_ASSET_UPLOAD)
ZMK_RPC_SUBSYSTEM_HANDLER_EX(assets, upload_begin, assets_upload_begin,
                             ZMK_STUDIO_RPC_HANDLER_SECURED);
ZMK_RPC_SUBSYSTEM_HANDLER_EX(assets, upload_data, assets_upload_data,
                             ZMK_STUDIO_RPC_HANDLER_SECURED);
ZMK_RPC_SUBSYSTEM_HANDLER_EX(assets, upload_end, assets_upload_end,
                             ZMK_STUDIO_RPC_HANDLER_SECURED);
ZMK_RPC_SUBSYSTEM_HANDLER_EX(assets, upload_abort, assets_upload_abort,
                             ZMK_STUDIO_RPC_HANDLER_SECURED);
ZMK_RPC_SUBSYSTEM_HANDLER_EX(assets, upload_status, assets_upload_status,
                             ZMK_STUDIO_RPC_HANDLER_SECURED);
ZMK_RPC_SUBSYSTEM_HANDLER_EX(assets, upload_gc, assets_upload_gc, ZMK_STUDIO_RPC_HANDLER_SECURED);
#endif

#if IS_ENABLED(CONFIG_ZMK_DISPLAY_ANIM)
static int anim_config_event_mapper(const zmk_event_t *eh, zmk_studio_Notification *n) {
    const struct zmk_display_anim_config_changed *ev = as_zmk_display_anim_config_changed(eh);

    if (!ev) {
        return -ENOTSUP;
    }

    zmk_assets_BackgroundConfig msg = zmk_assets_BackgroundConfig_init_zero;

    msg.enabled = ev->background_enabled;
    msg.tint_opa = ev->tint_opa;

    *n = ZMK_RPC_NOTIFICATION(assets, background_changed, msg);
    return 0;
}

ZMK_RPC_EVENT_MAPPER(assets_background, anim_config_event_mapper,
                     zmk_display_anim_config_changed);
#endif
