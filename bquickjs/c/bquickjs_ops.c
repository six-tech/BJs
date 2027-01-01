/*
 * Native C23 Zero-JSON Binary Op Writer for QuickJS-NG (`BJs/bquickjs`).
 *
 * Exposes `globalThis.__bjs_ops` so `core_rt.js` writes binary DOM ops directly
 * into a C-side growable buffer with ZERO coroutine swaps per op, ZERO JS
 * `charCodeAt` UTF-8 loops, ZERO `JSON.stringify`, and ONE zero-copy flush
 * through `BQS_APP_CALL_PACKED_OP`.
 */

#include "bquickjs_ops.h"
#include "bquickjs_rx.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Op tags matching `pkg/tinto_js/src/dom_bridge.blood`. */
enum {
    BQS_OP_CREATE            = 1,
    BQS_OP_CREATE_TEMPLATE   = 2,
    BQS_OP_CREATE_TEXT       = 3,
    BQS_OP_SET_TEXT          = 4,
    BQS_OP_SET_STYLE_JSON    = 5,
    BQS_OP_SET_PROP_JSON     = 6,
    BQS_OP_LISTEN            = 7,
    BQS_OP_SET_LISTENED      = 8,
    BQS_OP_INSERT            = 9,
    BQS_OP_PLACEHOLDER       = 10,
    BQS_OP_REMOVE            = 11,
    BQS_OP_RELEASE           = 12,
    BQS_OP_DRAW              = 13,
    BQS_OP_ANIMATION         = 14,
    BQS_OP_COMMAND_JSON      = 15,
    /* High-speed zero-JSON op tags (22..32) */
    BQS_OP_SET_CLASS_FAST       = 22,
    BQS_OP_SET_STYLE_BIN        = 23,
    BQS_OP_SET_PROP_BIN         = 24,
    BQS_OP_COMMAND_BIN          = 25,
    BQS_OP_REGISTER_TEMPLATE    = 26,
    BQS_OP_CLONE_TEMPLATE       = 27,
    BQS_OP_SET_NATIVE_PROP      = 28,
    BQS_OP_CANVAS_DRAW_JSON     = 29,
    BQS_OP_SET_NATIVE_STYLE     = 30,
    BQS_OP_COMP_HANDLED         = 31,
    BQS_OP_SET_PSEUDO_STYLE     = 32,
    BQS_OP_PLACEHOLDER_INSERTED = 33,
    BQS_OP_SET_PROP_ATOM        = 34,
    BQS_OP_CREATE_TAG           = 35,
    BQS_OP_CREATE_COMP          = 36,
    BQS_OP_CREATE_TEXT_INSERTED = 37
};

#define BQS_TAG_NAME_COUNT 15
#define BQS_TAG_HT_SIZE 32

static const char *const BQS_TAG_NAMES[BQS_TAG_NAME_COUNT] = {
    "view", "text", "image", "scroll",
    "input", "canvas", "screen", "stack",
    "modal", "overlay", "list", "cell",
    "webview", "video", "shader"
};

#define BQS_STYLE_KEY_COUNT 64
#define BQS_STYLE_HT_SIZE 128

#define BQS_PROP_KEY_COUNT 36
#define BQS_PROP_HT_SIZE 64

static const char *const BQS_PROP_KEY_NAMES[BQS_PROP_KEY_COUNT] = {
    "testID", "component", "componentSlot", "componentRender",
    "accessibilityLabel", "accessibilityRole", "role", "disabled",
    "pointerEvents", "cursor", "focusable", "hitSlop",
    "value", "placeholder", "multiline", "horizontal",
    "open", "passive", "escapeOnly", "closing",
    "href", "src", "userSelect", "caretHidden",
    "headerClass", "contentClass", "slot", "viewport",
    "estimatedItemSize", "loadMoreThreshold", "loadMoreAtStartThreshold", "tabIndex",
    "cellIndex", "count", "maxLength", "html"
};

static const char *const BQS_STYLE_KEY_NAMES[BQS_STYLE_KEY_COUNT] = {
    "display", "position", "flexDirection", "flexWrap",
    "flex", "flexGrow", "flexShrink", "flexBasis",
    "justifyContent", "alignItems", "alignSelf", "width",
    "height", "minWidth", "minHeight", "maxWidth",
    "top", "right", "bottom", "left",
    "padding", "paddingHorizontal", "paddingVertical", "paddingTop",
    "paddingRight", "paddingBottom", "paddingLeft", "margin",
    "marginHorizontal", "marginVertical", "marginTop", "marginRight",
    "marginBottom", "marginLeft", "backgroundColor", "borderRadius",
    "borderCurve", "borderColor", "borderWidth", "borderTopWidth",
    "borderBottomWidth", "borderLeftWidth", "borderRightWidth", "boxShadow",
    "backgroundImage", "transform", "translate", "color",
    "fontSize", "fontWeight", "lineHeight", "fontFamily",
    "letterSpacing", "textAlign", "numberOfLines", "fontVariant",
    "opacity", "overflow", "zIndex", "pointerEvents",
    "cursor", "gap", "rowGap", "columnGap"
};

/* Binary typed value tags (decoded directly in `dom_bridge.blood` without JSON). */
enum {
    BQS_VAL_NULL    = 0,
    BQS_VAL_FALSE   = 1,
    BQS_VAL_TRUE    = 2,
    BQS_VAL_I32     = 3,
    BQS_VAL_F64     = 4,
    BQS_VAL_STR     = 5,
    BQS_VAL_ANIM_ID = 6,
    BQS_VAL_NODE_ID = 7,
    BQS_VAL_ARRAY   = 8,
    BQS_VAL_OBJECT  = 9,
    BQS_VAL_BYTES   = 10
};

#define BQS_OPS_MAX_DEPTH 48

struct BqsOpWriter {
    uint8_t *data;
    size_t len;
    size_t cap;
    uint32_t count;
    uint32_t flush_count;
    uint64_t last_hash;

    JSAtom atom_tinto_anim;
    JSAtom atom_id;
    JSAtom atom_av;
    JSAtom atom_node_id;
    JSAtom atom_node;
    JSAtom atom_cursor;
    JSAtom atom_user_select;
    JSAtom atom_pointer_events;
    JSAtom atom_length;

    JSAtom style_atoms[BQS_STYLE_KEY_COUNT];
    JSAtom style_ht_atoms[BQS_STYLE_HT_SIZE];
    uint8_t style_ht_ids[BQS_STYLE_HT_SIZE];

    JSAtom prop_atoms[BQS_PROP_KEY_COUNT];
    JSAtom prop_ht_atoms[BQS_PROP_HT_SIZE];
    uint8_t prop_ht_ids[BQS_PROP_HT_SIZE];

    JSAtom tag_atoms[BQS_TAG_NAME_COUNT];
    JSAtom tag_ht_atoms[BQS_TAG_HT_SIZE];
    uint8_t tag_ht_ids[BQS_TAG_HT_SIZE];
};

static inline uint8_t bqs_ops_lookup_tag_id(const BqsOpWriter *w, JSAtom atom) {
    uint32_t mask = BQS_TAG_HT_SIZE - 1u;
    uint32_t idx = ((uint32_t)atom * 2654435761u) & mask;
    for (;;) {
        JSAtom cur = w->tag_ht_atoms[idx];
        if (cur == atom) return w->tag_ht_ids[idx];
        if (cur == JS_ATOM_NULL) return 0u;
        idx = (idx + 1u) & mask;
    }
}

static inline uint8_t bqs_ops_lookup_prop_key_id(const BqsOpWriter *w, JSAtom atom) {
    uint32_t mask = BQS_PROP_HT_SIZE - 1u;
    uint32_t idx = ((uint32_t)atom * 2654435761u) & mask;
    for (;;) {
        JSAtom cur = w->prop_ht_atoms[idx];
        if (cur == atom) return w->prop_ht_ids[idx];
        if (cur == JS_ATOM_NULL) return 0u;
        idx = (idx + 1u) & mask;
    }
}

static inline uint8_t bqs_ops_lookup_style_key_id(const BqsOpWriter *w, JSAtom atom) {
    uint32_t mask = BQS_STYLE_HT_SIZE - 1u;
    uint32_t idx = ((uint32_t)atom * 2654435761u) & mask;
    for (;;) {
        JSAtom cur = w->style_ht_atoms[idx];
        if (cur == atom) return w->style_ht_ids[idx];
        if (cur == JS_ATOM_NULL) return 0u;
        idx = (idx + 1u) & mask;
    }
}

static inline BqsOpWriter *bqs_ops_of_ctx(JSContext *ctx, struct BqsAppVm **out_vm) {
    struct BqsAppVm *vm = (struct BqsAppVm *)JS_GetContextOpaque(ctx);
    if (out_vm) *out_vm = vm;
    return vm ? bqs_app_vm_ops(vm) : NULL;
}

static bool bqs_ops_reserve(BqsOpWriter *w, size_t extra) {
    if (extra > SIZE_MAX - w->len) return false;
    size_t need = w->len + extra;
    if (need <= w->cap) return true;
    size_t nc = w->cap ? w->cap : 16384u;
    while (nc < need) {
        if (nc > SIZE_MAX / 2u) { nc = need; break; }
        nc *= 2u;
    }
    uint8_t *np = (uint8_t *)realloc(w->data, nc);
    if (!np) return false;
    w->data = np;
    w->cap = nc;
    return true;
}

static inline bool bqs_ops_u8(BqsOpWriter *w, uint8_t v) {
    if (!bqs_ops_reserve(w, 1u)) return false;
    w->data[w->len++] = v;
    return true;
}

static inline bool bqs_ops_u32(BqsOpWriter *w, uint32_t v) {
    if (!bqs_ops_reserve(w, 4u)) return false;
    uint8_t *p = w->data + w->len;
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
    w->len += 4u;
    return true;
}

static inline bool bqs_ops_u64(BqsOpWriter *w, uint64_t v) {
    return bqs_ops_u32(w, (uint32_t)(v & 0xFFFFFFFFu))
        && bqs_ops_u32(w, (uint32_t)(v >> 32));
}

static inline bool bqs_ops_f32(BqsOpWriter *w, float f) {
    uint32_t bits = 0;
    memcpy(&bits, &f, 4u);
    return bqs_ops_u32(w, bits);
}

static inline bool bqs_ops_f64(BqsOpWriter *w, double d) {
    uint64_t bits = 0;
    memcpy(&bits, &d, 8u);
    return bqs_ops_u64(w, bits);
}

static inline void bqs_ops_patch_u32(BqsOpWriter *w, size_t off, uint32_t v) {
    uint8_t *p = w->data + off;
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline uint64_t bqs_ops_hash53(const uint8_t *p, size_t len) {
    uint64_t h = 14695981039346656037ULL ^ ((uint64_t)len * 1099511628211ULL);
    for (size_t i = 0; i < len; i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    h = (h ^ (h >> 27)) & 0x1FFFFFFFFFFFFFULL;
    return h == 0ULL ? 1ULL : h;
}

static bool bqs_ops_bytes(BqsOpWriter *w, const uint8_t *src, size_t len) {
    if (!bqs_ops_reserve(w, len)) return false;
    if (len > 0 && src) memcpy(w->data + w->len, src, len);
    w->len += len;
    return true;
}

static bool bqs_ops_str_raw(BqsOpWriter *w, const char *s, size_t len) {
    if (len > 0xFFFFFFFFu) return false;
    if (!bqs_ops_reserve(w, 4u + len)) return false;
    bqs_ops_u32(w, (uint32_t)len);
    if (len > 0) memcpy(w->data + w->len, s, len);
    w->len += len;
    return true;
}

static bool bqs_ops_js_str(BqsOpWriter *w, JSContext *ctx, JSValueConst val) {
    if (JS_IsNull(val) || JS_IsUndefined(val)) {
        return bqs_ops_u32(w, 0u);
    }
    size_t slen = 0;
    const char *s = JS_ToCStringLen(ctx, &slen, val);
    if (!s) {
        if (JS_HasException(ctx)) JS_FreeValue(ctx, JS_GetException(ctx));
        return bqs_ops_u32(w, 0u);
    }
    bool ok = bqs_ops_str_raw(w, s, slen);
    JS_FreeCString(ctx, s);
    return ok;
}

static bool bqs_ops_atom_str(BqsOpWriter *w, JSContext *ctx, JSAtom atom) {
    size_t slen = 0;
    const char *s = JS_AtomToCStringLen(ctx, &slen, atom);
    if (!s) {
        if (JS_HasException(ctx)) JS_FreeValue(ctx, JS_GetException(ctx));
        return bqs_ops_u32(w, 0u);
    }
    bool ok = bqs_ops_str_raw(w, s, slen);
    JS_FreeCString(ctx, s);
    return ok;
}

/* ---------- Generic Zero-JSON Binary Value Encoder ---------- */

/* Returns: 0 = ok, -1 = error/oom, -2 = encountered JS-only anim (no native id) */
static int bqs_ops_write_val(BqsOpWriter *w, JSContext *ctx, JSValueConst v, int depth, bool detect_anim) {
    if (depth >= BQS_OPS_MAX_DEPTH) {
        return bqs_ops_u8(w, BQS_VAL_NULL) ? 0 : -1;
    }
    int tag = JS_VALUE_GET_TAG(v);
    if (tag == JS_TAG_NULL || tag == JS_TAG_UNDEFINED) {
        return bqs_ops_u8(w, BQS_VAL_NULL) ? 0 : -1;
    }
    if (tag == JS_TAG_BOOL) {
        return bqs_ops_u8(w, JS_VALUE_GET_BOOL(v) ? BQS_VAL_TRUE : BQS_VAL_FALSE) ? 0 : -1;
    }
    if (tag == JS_TAG_INT) {
        int32_t iv = JS_VALUE_GET_INT(v);
        if (!bqs_ops_u8(w, BQS_VAL_I32)) return -1;
        return bqs_ops_u32(w, (uint32_t)iv) ? 0 : -1;
    }
    if (JS_TAG_IS_FLOAT64(tag)) {
        double dv = JS_VALUE_GET_FLOAT64(v);
        if (!isfinite(dv)) {
            return bqs_ops_u8(w, BQS_VAL_NULL) ? 0 : -1;
        }
        if (!bqs_ops_u8(w, BQS_VAL_F64)) return -1;
        return bqs_ops_f64(w, dv) ? 0 : -1;
    }
    if (JS_IsString(v)) {
        if (!bqs_ops_u8(w, BQS_VAL_STR)) return -1;
        return bqs_ops_js_str(w, ctx, v) ? 0 : -1;
    }
    if (!JS_IsObject(v) || JS_IsFunction(ctx, v)) {
        return bqs_ops_u8(w, BQS_VAL_NULL) ? 0 : -1;
    }

    /* Check Array first (avoids non-TypedArray checks on every array). */
    if (JS_IsArray(v)) {
        int64_t alen = 0;
        if (JS_GetLength(ctx, v, &alen) < 0) {
            if (JS_HasException(ctx)) JS_FreeValue(ctx, JS_GetException(ctx));
            alen = 0;
        }
        if (alen < 0) alen = 0;
        if (alen > 1048576) alen = 1048576;
        if (!bqs_ops_u8(w, BQS_VAL_ARRAY)) return -1;
        if (!bqs_ops_u32(w, (uint32_t)alen)) return -1;
        for (int64_t i = 0; i < alen; i++) {
            JSValue elem = JS_GetPropertyUint32(ctx, v, (uint32_t)i);
            if (JS_IsException(elem)) {
                JS_FreeValue(ctx, JS_GetException(ctx));
                elem = JS_NULL;
            }
            int rc = bqs_ops_write_val(w, ctx, elem, depth + 1, detect_anim);
            JS_FreeValue(ctx, elem);
            if (rc != 0) return rc;
        }
        return 0;
    }

    /* Check Uint8Array WITHOUT throwing a TypeError on plain objects! */
    if (JS_GetTypedArrayType(v) == JS_TYPED_ARRAY_UINT8) {
        size_t blen = 0;
        uint8_t *bptr = JS_GetUint8Array(ctx, &blen, v);
        if (bptr) {
            if (!bqs_ops_u8(w, BQS_VAL_BYTES) || !bqs_ops_u32(w, (uint32_t)blen)) return -1;
            return bqs_ops_bytes(w, bptr, blen) ? 0 : -1;
        }
        if (JS_HasException(ctx)) JS_FreeValue(ctx, JS_GetException(ctx));
    }

    /* Check AnimatedValue (`__tintoAnim === true`) or `{ __av: id }` */
    if (detect_anim) {
        JSValue ta = JS_GetProperty(ctx, v, w->atom_tinto_anim);
        bool is_anim = JS_IsBool(ta) && JS_VALUE_GET_BOOL(ta);
        JS_FreeValue(ctx, ta);
        if (is_anim) {
            JSValue idv = JS_GetProperty(ctx, v, w->atom_id);
            double idd = 0;
            bool ok_id = JS_IsNumber(idv) && JS_ToFloat64(ctx, &idd, idv) == 0 && idd > 0;
            JS_FreeValue(ctx, idv);
            if (ok_id) {
                if (!bqs_ops_u8(w, BQS_VAL_ANIM_ID)) return -1;
                return bqs_ops_u32(w, (uint32_t)idd) ? 0 : -1;
            }
            return -2; /* Needs JS animated listener fallback! */
        }
        JSValue av = JS_GetProperty(ctx, v, w->atom_av);
        if (JS_IsNumber(av)) {
            double avd = 0;
            if (JS_ToFloat64(ctx, &avd, av) == 0 && avd > 0) {
                JS_FreeValue(ctx, av);
                if (!bqs_ops_u8(w, BQS_VAL_ANIM_ID)) return -1;
                return bqs_ops_u32(w, (uint32_t)avd) ? 0 : -1;
            }
        }
        JS_FreeValue(ctx, av);
    }

    /* Check TintoNode (`__nodeId > 0`) */
    {
        JSValue nid = JS_GetProperty(ctx, v, w->atom_node_id);
        if (JS_IsNumber(nid)) {
            double nd = 0;
            if (JS_ToFloat64(ctx, &nd, nid) == 0 && nd > 0) {
                JS_FreeValue(ctx, nid);
                if (!bqs_ops_u8(w, BQS_VAL_NODE_ID)) return -1;
                return bqs_ops_u32(w, (uint32_t)nd) ? 0 : -1;
            }
        }
        JS_FreeValue(ctx, nid);
    }

    /* Generic plain object: own enumerable string properties. */
    JSPropertyEnum *tab = NULL;
    uint32_t plen = 0;
    if (JS_GetOwnPropertyNames(ctx, &tab, &plen, v, JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) < 0) {
        if (JS_HasException(ctx)) JS_FreeValue(ctx, JS_GetException(ctx));
        if (!bqs_ops_u8(w, BQS_VAL_OBJECT)) return -1;
        return bqs_ops_u32(w, 0u) ? 0 : -1;
    }
    if (!bqs_ops_u8(w, BQS_VAL_OBJECT)) {
        JS_FreePropertyEnum(ctx, tab, plen);
        return -1;
    }
    size_t cnt_off = w->len;
    if (!bqs_ops_u32(w, 0u)) {
        JS_FreePropertyEnum(ctx, tab, plen);
        return -1;
    }
    uint32_t written = 0;
    for (uint32_t i = 0; i < plen; i++) {
        JSValue pv = JS_GetProperty(ctx, v, tab[i].atom);
        if (JS_IsException(pv)) {
            JS_FreeValue(ctx, JS_GetException(ctx));
            continue;
        }
        if (JS_IsUndefined(pv) || JS_IsFunction(ctx, pv)) {
            JS_FreeValue(ctx, pv);
            continue;
        }
        if (!bqs_ops_atom_str(w, ctx, tab[i].atom)) {
            JS_FreeValue(ctx, pv);
            JS_FreePropertyEnum(ctx, tab, plen);
            return -1;
        }
        int rc = bqs_ops_write_val(w, ctx, pv, depth + 1, detect_anim);
        JS_FreeValue(ctx, pv);
        if (rc != 0) {
            JS_FreePropertyEnum(ctx, tab, plen);
            return rc;
        }
        written++;
    }
    bqs_ops_patch_u32(w, cnt_off, written);
    JS_FreePropertyEnum(ctx, tab, plen);
    return 0;
}

/* Flattens a JS style object or nested array of style objects directly into
 * a binary key-value stream (last write wins in Blood `dom_apply_style_bin`!).
 * Returns: 0 = ok, -1 = oom, -2 = needs JS anim fallback. */
static int bqs_ops_write_style_entries(
    BqsOpWriter *w,
    JSContext *ctx,
    JSValueConst style_val,
    int depth,
    uint32_t *out_count,
    int *out_flags) {
    if (depth >= 16 || JS_IsNull(style_val) || JS_IsUndefined(style_val) || JS_IsBool(style_val)) {
        return 0;
    }
    if (!JS_IsObject(style_val)) return 0;

    if (JS_IsArray(style_val)) {
        int64_t alen = 0;
        if (JS_GetLength(ctx, style_val, &alen) < 0) {
            if (JS_HasException(ctx)) JS_FreeValue(ctx, JS_GetException(ctx));
            return 0;
        }
        for (int64_t i = 0; i < alen; i++) {
            JSValue elem = JS_GetPropertyUint32(ctx, style_val, (uint32_t)i);
            if (JS_IsException(elem)) {
                JS_FreeValue(ctx, JS_GetException(ctx));
                continue;
            }
            int rc = bqs_ops_write_style_entries(w, ctx, elem, depth + 1, out_count, out_flags);
            JS_FreeValue(ctx, elem);
            if (rc != 0) return rc;
        }
        return 0;
    }

    JSPropertyEnum *tab = NULL;
    uint32_t plen = 0;
    if (JS_GetOwnPropertyNames(ctx, &tab, &plen, style_val, JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) < 0) {
        if (JS_HasException(ctx)) JS_FreeValue(ctx, JS_GetException(ctx));
        return 0;
    }
    if (plen > 0u) {
        if (!bqs_ops_reserve(w, (size_t)plen * 12u)) {
            JS_FreePropertyEnum(ctx, tab, plen);
            return -1;
        }
    }
    for (uint32_t i = 0; i < plen; i++) {
        JSAtom ka = tab[i].atom;
        JSValue pv = JS_GetProperty(ctx, style_val, ka);
        int ptag = JS_VALUE_GET_TAG(pv);
        if (ptag == JS_TAG_EXCEPTION) {
            JS_FreeValue(ctx, JS_GetException(ctx));
            continue;
        }
        if (ptag == JS_TAG_UNDEFINED || (ptag == JS_TAG_OBJECT && JS_IsFunction(ctx, pv))) {
            JS_FreeValue(ctx, pv);
            continue;
        }
        if (ka == w->atom_cursor) *out_flags |= 1;
        else if (ka == w->atom_user_select && JS_IsString(pv)) *out_flags |= 2;
        else if (ka == w->atom_pointer_events && JS_IsString(pv)) *out_flags |= 4;

        uint8_t skid = bqs_ops_lookup_style_key_id(w, ka);
        if (!bqs_ops_u8(w, skid)) {
            JS_FreeValue(ctx, pv);
            JS_FreePropertyEnum(ctx, tab, plen);
            return -1;
        }
        if (skid == 0u && !bqs_ops_atom_str(w, ctx, ka)) {
            JS_FreeValue(ctx, pv);
            JS_FreePropertyEnum(ctx, tab, plen);
            return -1;
        }
        int rc = 0;
        if (ptag == JS_TAG_INT) {
            int32_t iv = JS_VALUE_GET_INT(pv);
            rc = (bqs_ops_u8(w, BQS_VAL_I32) && bqs_ops_u32(w, (uint32_t)iv)) ? 0 : -1;
        } else if (JS_TAG_IS_FLOAT64(ptag)) {
            double dv = JS_VALUE_GET_FLOAT64(pv);
            if (!isfinite(dv)) {
                rc = bqs_ops_u8(w, BQS_VAL_NULL) ? 0 : -1;
            } else {
                rc = (bqs_ops_u8(w, BQS_VAL_F64) && bqs_ops_f64(w, dv)) ? 0 : -1;
            }
        } else if (JS_IsString(pv)) {
            rc = (bqs_ops_u8(w, BQS_VAL_STR) && bqs_ops_js_str(w, ctx, pv)) ? 0 : -1;
        } else if (ptag == JS_TAG_NULL) {
            rc = bqs_ops_u8(w, BQS_VAL_NULL) ? 0 : -1;
        } else {
            rc = bqs_ops_write_val(w, ctx, pv, 0, true);
        }
        JS_FreeValue(ctx, pv);
        if (rc != 0) {
            JS_FreePropertyEnum(ctx, tab, plen);
            return rc;
        }
        (*out_count)++;
    }
    JS_FreePropertyEnum(ctx, tab, plen);
    return 0;
}

/* ---------- Native JS Methods on `globalThis.__bjs_ops` ---------- */

static inline void bqs_ops_maybe_auto_flush(struct BqsAppVm *vm, BqsOpWriter *w, JSContext *ctx) {
    if (!w || !vm || w->count < 8192u) return;
    BqsRxGraph *rx = bqs_app_vm_rx(vm);
    if (bqs_rx_is_busy_c(rx)) return;
    uint32_t cnt = w->count;
    size_t send_len = w->len;
    bqs_ops_patch_u32(w, 0u, cnt);
    w->flush_count++;
    JSValue ret = bqs_app_dispatch_packed_ops_raw(vm, ctx, w->data, send_len);
    JS_FreeValue(ctx, ret);
    w->len = 4u;
    w->count = 0u;
}

static inline bool bqs_ops_write_create_op(BqsOpWriter *w, JSContext *ctx, uint32_t id, JSValueConst tag_val) {
    uint8_t tid = 0u;
    if (JS_IsString(tag_val)) {
        JSAtom ta = JS_ValueToAtom(ctx, tag_val);
        if (ta != JS_ATOM_NULL) {
            tid = bqs_ops_lookup_tag_id(w, ta);
            JS_FreeAtom(ctx, ta);
        }
    }
    if (tid > 0u) {
        return bqs_ops_u8(w, BQS_OP_CREATE_TAG) && bqs_ops_u32(w, id) && bqs_ops_u8(w, tid);
    }
    return bqs_ops_u8(w, BQS_OP_CREATE) && bqs_ops_u32(w, id) && bqs_ops_js_str(w, ctx, tag_val);
}

static JSValue bqs_ops_js_create_tracked(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    struct BqsAppVm *vm = NULL;
    BqsOpWriter *w = bqs_ops_of_ctx(ctx, &vm);
    if (!w || argc < 3) return JS_UNDEFINED;
    uint32_t id = 0;
    JS_ToUint32(ctx, &id, argv[0]);
    size_t save = w->len;
    if (!bqs_ops_write_create_op(w, ctx, id, argv[1])) {
        w->len = save;
        return JS_ThrowOutOfMemory(ctx);
    }
    w->count++;
    if (vm) {
        BqsRxGraph *rx = bqs_app_vm_rx(vm);
        bqs_rx_track_node_c(rx, ctx, argv[2]);
        bqs_ops_maybe_auto_flush(vm, w, ctx);
    }
    return JS_UNDEFINED;
}

static JSValue bqs_ops_js_create_text_tracked(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    struct BqsAppVm *vm = NULL;
    BqsOpWriter *w = bqs_ops_of_ctx(ctx, &vm);
    if (!w || argc < 3) return JS_UNDEFINED;
    uint32_t id = 0;
    JS_ToUint32(ctx, &id, argv[0]);
    size_t save = w->len;
    if (!bqs_ops_u8(w, BQS_OP_CREATE_TEXT) || !bqs_ops_u32(w, id) || !bqs_ops_js_str(w, ctx, argv[1])) {
        w->len = save;
        return JS_ThrowOutOfMemory(ctx);
    }
    w->count++;
    if (vm) {
        BqsRxGraph *rx = bqs_app_vm_rx(vm);
        bqs_rx_track_node_c(rx, ctx, argv[2]);
        bqs_ops_maybe_auto_flush(vm, w, ctx);
    }
    return JS_UNDEFINED;
}

static JSValue bqs_ops_js_create_comp(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    struct BqsAppVm *vm = NULL;
    BqsOpWriter *w = bqs_ops_of_ctx(ctx, &vm);
    if (!w || argc < 4) return JS_UNDEFINED;
    uint32_t id = 0;
    JS_ToUint32(ctx, &id, argv[0]);
    uint8_t listened = JS_ToBool(ctx, argv[3]) > 0 ? 1u : 0u;
    size_t save = w->len;
    if (!bqs_ops_u8(w, BQS_OP_CREATE_COMP) || !bqs_ops_u32(w, id)
        || !bqs_ops_js_str(w, ctx, argv[1]) || !bqs_ops_u8(w, listened)) {
        w->len = save;
        return JS_ThrowOutOfMemory(ctx);
    }
    w->count++;
    if (vm) {
        BqsRxGraph *rx = bqs_app_vm_rx(vm);
        bqs_rx_track_node_c(rx, ctx, argv[2]);
        bqs_ops_maybe_auto_flush(vm, w, ctx);
    }
    return JS_UNDEFINED;
}

static JSValue bqs_ops_js_create_text_appended(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    struct BqsAppVm *vm = NULL;
    BqsOpWriter *w = bqs_ops_of_ctx(ctx, &vm);
    if (!w || argc < 4) return JS_UNDEFINED;
    uint32_t id = 0, parent_id = 0;
    JS_ToUint32(ctx, &id, argv[0]);
    JS_ToUint32(ctx, &parent_id, argv[1]);
    size_t save = w->len;
    if (!bqs_ops_u8(w, BQS_OP_CREATE_TEXT_INSERTED) || !bqs_ops_u32(w, id)
        || !bqs_ops_u32(w, parent_id) || !bqs_ops_js_str(w, ctx, argv[2])) {
        w->len = save;
        return JS_ThrowOutOfMemory(ctx);
    }
    w->count++;
    if (vm) {
        BqsRxGraph *rx = bqs_app_vm_rx(vm);
        bqs_rx_track_node_c(rx, ctx, argv[3]);
        bqs_ops_maybe_auto_flush(vm, w, ctx);
    }
    return JS_UNDEFINED;
}

static JSValue bqs_ops_js_create(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsOpWriter *w = bqs_ops_of_ctx(ctx, NULL);
    if (!w || argc < 2) return JS_UNDEFINED;
    uint32_t id = 0;
    JS_ToUint32(ctx, &id, argv[0]);
    size_t save = w->len;
    if (!bqs_ops_write_create_op(w, ctx, id, argv[1])) {
        w->len = save;
        return JS_ThrowOutOfMemory(ctx);
    }
    w->count++;
    return JS_UNDEFINED;
}

static JSValue bqs_ops_js_create_text(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsOpWriter *w = bqs_ops_of_ctx(ctx, NULL);
    if (!w || argc < 2) return JS_UNDEFINED;
    uint32_t id = 0;
    JS_ToUint32(ctx, &id, argv[0]);
    size_t save = w->len;
    if (!bqs_ops_u8(w, BQS_OP_CREATE_TEXT) || !bqs_ops_u32(w, id) || !bqs_ops_js_str(w, ctx, argv[1])) {
        w->len = save;
        return JS_ThrowOutOfMemory(ctx);
    }
    w->count++;
    return JS_UNDEFINED;
}

static JSValue bqs_ops_js_set_text(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsOpWriter *w = bqs_ops_of_ctx(ctx, NULL);
    if (!w || argc < 2) return JS_UNDEFINED;
    uint32_t id = 0;
    JS_ToUint32(ctx, &id, argv[0]);
    size_t save = w->len;
    if (!bqs_ops_u8(w, BQS_OP_SET_TEXT) || !bqs_ops_u32(w, id) || !bqs_ops_js_str(w, ctx, argv[1])) {
        w->len = save;
        return JS_ThrowOutOfMemory(ctx);
    }
    w->count++;
    return JS_UNDEFINED;
}

bool bqs_ops_write_class_c(BqsOpWriter *w, JSContext *ctx, uint32_t id, JSValueConst cls_val) {
    if (!w) return false;
    size_t save = w->len;
    if (!bqs_ops_u8(w, BQS_OP_SET_CLASS_FAST) || !bqs_ops_u32(w, id) || !bqs_ops_js_str(w, ctx, cls_val)) {
        w->len = save;
        return false;
    }
    w->count++;
    return true;
}

int64_t bqs_ops_write_style_c(BqsOpWriter *w, JSContext *ctx, uint32_t id, JSValueConst style_val, int64_t prev_hash) {
    if (!w) return -1;
    size_t save = w->len;
    if (!bqs_ops_u8(w, BQS_OP_SET_STYLE_BIN) || !bqs_ops_u32(w, id)) {
        w->len = save;
        return -1;
    }
    size_t cnt_off = w->len;
    if (!bqs_ops_u32(w, 0u)) {
        w->len = save;
        return -1;
    }
    uint32_t pair_count = 0;
    int flags = 0;
    int rc = bqs_ops_write_style_entries(w, ctx, style_val, 0, &pair_count, &flags);
    if (rc != 0) {
        w->len = save;
        return -1;
    }
    bqs_ops_patch_u32(w, cnt_off, pair_count);
    uint64_t h = bqs_ops_hash53(w->data + cnt_off, w->len - cnt_off);
    uint64_t h50 = h & 0x3FFFFFFFFFFFFULL;
    if (h50 == 0ULL) h50 = 1ULL;
    uint64_t packed = (h50 << 3) | (uint64_t)(flags & 7);
    w->last_hash = packed;
    if (prev_hash > 0 && ((uint64_t)prev_hash >> 3) == h50) {
        w->len = save;
        return -2;
    }
    w->count++;
    return (int64_t)packed;
}

static JSValue bqs_ops_js_set_class(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsOpWriter *w = bqs_ops_of_ctx(ctx, NULL);
    if (!w || argc < 2) return JS_UNDEFINED;
    uint32_t id = 0;
    JS_ToUint32(ctx, &id, argv[0]);
    size_t save = w->len;
    if (!bqs_ops_u8(w, BQS_OP_SET_CLASS_FAST) || !bqs_ops_u32(w, id) || !bqs_ops_js_str(w, ctx, argv[1])) {
        w->len = save;
        return JS_ThrowOutOfMemory(ctx);
    }
    w->count++;
    return JS_UNDEFINED;
}

static JSValue bqs_ops_js_set_style(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsOpWriter *w = bqs_ops_of_ctx(ctx, NULL);
    if (!w || argc < 2) return JS_NewInt32(ctx, -1);
    uint32_t id = 0;
    JS_ToUint32(ctx, &id, argv[0]);
    size_t save = w->len;
    if (!bqs_ops_u8(w, BQS_OP_SET_STYLE_BIN) || !bqs_ops_u32(w, id)) {
        w->len = save;
        return JS_ThrowOutOfMemory(ctx);
    }
    size_t cnt_off = w->len;
    if (!bqs_ops_u32(w, 0u)) {
        w->len = save;
        return JS_ThrowOutOfMemory(ctx);
    }
    uint32_t pair_count = 0;
    int flags = 0;
    int rc = bqs_ops_write_style_entries(w, ctx, argv[1], 0, &pair_count, &flags);
    if (rc == -2) {
        w->len = save;
        return JS_NewInt32(ctx, -1); /* JS animated listener fallback */
    }
    if (rc != 0) {
        w->len = save;
        return JS_ThrowOutOfMemory(ctx);
    }
    bqs_ops_patch_u32(w, cnt_off, pair_count);
    if (argc < 3) {
        w->count++;
        return JS_NewInt32(ctx, flags & 7);
    }
    uint64_t h = bqs_ops_hash53(w->data + cnt_off, w->len - cnt_off);
    uint64_t h50 = h & 0x3FFFFFFFFFFFFULL;
    if (h50 == 0ULL) h50 = 1ULL;
    uint64_t packed = (h50 << 3) | (uint64_t)(flags & 7);
    w->last_hash = packed;
    if (JS_IsNumber(argv[2])) {
        int64_t prev_h = 0;
        if (JS_ToInt64(ctx, &prev_h, argv[2]) == 0 && prev_h > 0 && ((uint64_t)prev_h >> 3) == h50) {
            w->len = save;
            return JS_NewInt32(ctx, -2); /* Unchanged style deduped (0 ops emitted!) */
        }
    }
    w->count++;
    return JS_NewInt64(ctx, (int64_t)packed);
}

static JSValue bqs_ops_js_last_hash(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val; (void)argc; (void)argv;
    BqsOpWriter *w = bqs_ops_of_ctx(ctx, NULL);
    return JS_NewInt64(ctx, w ? (int64_t)w->last_hash : 0);
}

static JSValue bqs_ops_js_set_style_json(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsOpWriter *w = bqs_ops_of_ctx(ctx, NULL);
    if (!w || argc < 2) return JS_UNDEFINED;
    uint32_t id = 0;
    JS_ToUint32(ctx, &id, argv[0]);
    size_t save = w->len;
    if (!bqs_ops_u8(w, BQS_OP_SET_STYLE_JSON) || !bqs_ops_u32(w, id) || !bqs_ops_js_str(w, ctx, argv[1])) {
        w->len = save;
        return JS_ThrowOutOfMemory(ctx);
    }
    w->count++;
    return JS_UNDEFINED;
}

static JSValue bqs_ops_js_set_prop(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsOpWriter *w = bqs_ops_of_ctx(ctx, NULL);
    if (!w || argc < 3) return JS_NewInt32(ctx, -1);
    uint32_t id = 0;
    JS_ToUint32(ctx, &id, argv[0]);
    size_t save = w->len;
    uint8_t pid = 0u;
    if (JS_IsString(argv[1])) {
        JSAtom ka = JS_ValueToAtom(ctx, argv[1]);
        if (ka != JS_ATOM_NULL) {
            pid = bqs_ops_lookup_prop_key_id(w, ka);
            JS_FreeAtom(ctx, ka);
        }
    }
    bool hdr_ok = pid > 0u
        ? (bqs_ops_u8(w, BQS_OP_SET_PROP_ATOM) && bqs_ops_u32(w, id) && bqs_ops_u8(w, pid))
        : (bqs_ops_u8(w, BQS_OP_SET_PROP_BIN) && bqs_ops_u32(w, id) && bqs_ops_js_str(w, ctx, argv[1]));
    if (!hdr_ok) {
        w->len = save;
        return JS_ThrowOutOfMemory(ctx);
    }
    size_t val_off = w->len;
    int rc = bqs_ops_write_val(w, ctx, argv[2], 0, true);
    if (rc != 0) {
        w->len = save;
        if (rc == -2) return JS_NewInt32(ctx, -1);
        return JS_ThrowOutOfMemory(ctx);
    }
    if (argc < 4) {
        w->count++;
        return JS_NewInt32(ctx, 1);
    }
    uint64_t h = bqs_ops_hash53(w->data + val_off, w->len - val_off);
    w->last_hash = h;
    if (JS_IsNumber(argv[3])) {
        int64_t prev_h = 0;
        if (JS_ToInt64(ctx, &prev_h, argv[3]) == 0 && prev_h > 0 && (uint64_t)prev_h == h) {
            w->len = save;
            return JS_NewInt32(ctx, 0); /* Unchanged prop deduped */
        }
    }
    w->count++;
    return JS_NewInt64(ctx, (int64_t)h);
}

static JSValue bqs_ops_js_set_prop_json(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsOpWriter *w = bqs_ops_of_ctx(ctx, NULL);
    if (!w || argc < 3) return JS_UNDEFINED;
    uint32_t id = 0;
    JS_ToUint32(ctx, &id, argv[0]);
    size_t save = w->len;
    if (!bqs_ops_u8(w, BQS_OP_SET_PROP_JSON) || !bqs_ops_u32(w, id)
        || !bqs_ops_js_str(w, ctx, argv[1]) || !bqs_ops_js_str(w, ctx, argv[2])) {
        w->len = save;
        return JS_ThrowOutOfMemory(ctx);
    }
    w->count++;
    return JS_UNDEFINED;
}

static JSValue bqs_ops_js_listen(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsOpWriter *w = bqs_ops_of_ctx(ctx, NULL);
    if (!w || argc < 3) return JS_UNDEFINED;
    uint32_t id = 0;
    JS_ToUint32(ctx, &id, argv[0]);
    uint8_t en = JS_ToBool(ctx, argv[2]) > 0 ? 1u : 0u;
    size_t save = w->len;
    if (!bqs_ops_u8(w, BQS_OP_LISTEN) || !bqs_ops_u32(w, id)
        || !bqs_ops_js_str(w, ctx, argv[1]) || !bqs_ops_u8(w, en)) {
        w->len = save;
        return JS_ThrowOutOfMemory(ctx);
    }
    w->count++;
    return JS_UNDEFINED;
}

static JSValue bqs_ops_js_set_listened(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsOpWriter *w = bqs_ops_of_ctx(ctx, NULL);
    if (!w || argc < 2) return JS_UNDEFINED;
    uint32_t host = 0;
    JS_ToUint32(ctx, &host, argv[0]);
    uint8_t listened = JS_ToBool(ctx, argv[1]) > 0 ? 1u : 0u;
    size_t save = w->len;
    if (!bqs_ops_u8(w, BQS_OP_SET_LISTENED) || !bqs_ops_u32(w, host) || !bqs_ops_u8(w, listened)) {
        w->len = save;
        return JS_ThrowOutOfMemory(ctx);
    }
    w->count++;
    return JS_UNDEFINED;
}

static JSValue bqs_ops_js_set_native_prop(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsOpWriter *w = bqs_ops_of_ctx(ctx, NULL);
    if (!w || argc < 3) return JS_NewInt32(ctx, -1);
    uint32_t id = 0;
    JS_ToUint32(ctx, &id, argv[0]);
    size_t save = w->len;
    if (!bqs_ops_u8(w, BQS_OP_SET_NATIVE_PROP) || !bqs_ops_u32(w, id) || !bqs_ops_js_str(w, ctx, argv[1])) {
        w->len = save;
        return JS_ThrowOutOfMemory(ctx);
    }
    size_t val_off = w->len;
    int rc = bqs_ops_write_val(w, ctx, argv[2], 0, true);
    if (rc != 0) {
        w->len = save;
        if (rc == -2) return JS_NewInt32(ctx, -1);
        return JS_ThrowOutOfMemory(ctx);
    }
    if (argc < 4) {
        w->count++;
        return JS_NewInt32(ctx, 1);
    }
    uint64_t h = bqs_ops_hash53(w->data + val_off, w->len - val_off);
    w->last_hash = h;
    if (JS_IsNumber(argv[3])) {
        int64_t prev_h = 0;
        if (JS_ToInt64(ctx, &prev_h, argv[3]) == 0 && prev_h > 0 && (uint64_t)prev_h == h) {
            w->len = save;
            return JS_NewInt32(ctx, 0); /* Unchanged native prop deduped */
        }
    }
    w->count++;
    return JS_NewInt64(ctx, (int64_t)h);
}

static JSValue bqs_ops_js_set_native_style_prop(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    struct BqsAppVm *vm = NULL;
    BqsOpWriter *w = bqs_ops_of_ctx(ctx, &vm);
    if (!w || argc < 3) return JS_NewInt32(ctx, -1);
    uint32_t id = 0;
    JS_ToUint32(ctx, &id, argv[0]);
    size_t save = w->len;
    if (!bqs_ops_u8(w, BQS_OP_SET_NATIVE_STYLE) || !bqs_ops_u32(w, id) || !bqs_ops_js_str(w, ctx, argv[1])) {
        w->len = save;
        return JS_ThrowOutOfMemory(ctx);
    }
    size_t cnt_off = w->len;
    if (!bqs_ops_u32(w, 0u)) {
        w->len = save;
        return JS_ThrowOutOfMemory(ctx);
    }
    uint32_t pair_count = 0;
    int flags = 0;
    int rc = bqs_ops_write_style_entries(w, ctx, argv[2], 0, &pair_count, &flags);
    if (rc == -2) {
        w->len = save;
        return JS_NewInt32(ctx, -1); /* JS animated listener fallback */
    }
    if (rc != 0) {
        w->len = save;
        return JS_ThrowOutOfMemory(ctx);
    }
    bqs_ops_patch_u32(w, cnt_off, pair_count);
    uint64_t h = bqs_ops_hash53(w->data + cnt_off, w->len - cnt_off);
    w->last_hash = h;
    if (argc >= 4 && JS_IsNumber(argv[3])) {
        int64_t prev_h = 0;
        if (JS_ToInt64(ctx, &prev_h, argv[3]) == 0 && prev_h > 0 && (uint64_t)prev_h == h) {
            w->len = save;
            return JS_NewInt32(ctx, 0); /* Unchanged native style prop deduped */
        }
    }
    w->count++;
    bqs_ops_maybe_auto_flush(vm, w, ctx);
    return JS_NewInt64(ctx, (int64_t)h);
}

static JSValue bqs_ops_js_set_pseudo_style(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    struct BqsAppVm *vm = NULL;
    BqsOpWriter *w = bqs_ops_of_ctx(ctx, &vm);
    if (!w || argc < 3) return JS_NewInt32(ctx, -1);
    uint32_t id = 0;
    JS_ToUint32(ctx, &id, argv[0]);
    size_t save = w->len;
    if (!bqs_ops_u8(w, BQS_OP_SET_PSEUDO_STYLE) || !bqs_ops_u32(w, id) || !bqs_ops_js_str(w, ctx, argv[1])) {
        w->len = save;
        return JS_ThrowOutOfMemory(ctx);
    }
    size_t cnt_off = w->len;
    if (!bqs_ops_u32(w, 0u)) {
        w->len = save;
        return JS_ThrowOutOfMemory(ctx);
    }
    uint32_t pair_count = 0;
    int flags = 0;
    int rc = bqs_ops_write_style_entries(w, ctx, argv[2], 0, &pair_count, &flags);
    if (rc == -2) {
        w->len = save;
        return JS_NewInt32(ctx, -1); /* JS animated fallback */
    }
    if (rc != 0) {
        w->len = save;
        return JS_ThrowOutOfMemory(ctx);
    }
    bqs_ops_patch_u32(w, cnt_off, pair_count);
    uint64_t h = bqs_ops_hash53(w->data + cnt_off, w->len - cnt_off);
    w->last_hash = h;
    if (argc >= 4 && JS_IsNumber(argv[3])) {
        int64_t prev_h = 0;
        if (JS_ToInt64(ctx, &prev_h, argv[3]) == 0 && prev_h > 0 && (uint64_t)prev_h == h) {
            w->len = save;
            return JS_NewInt32(ctx, 0); /* Unchanged pseudo style deduped */
        }
    }
    w->count++;
    bqs_ops_maybe_auto_flush(vm, w, ctx);
    return JS_NewInt64(ctx, (int64_t)h);
}

static JSValue bqs_ops_js_comp_handled(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    struct BqsAppVm *vm = NULL;
    BqsOpWriter *w = bqs_ops_of_ctx(ctx, &vm);
    if (!w || argc < 2) return JS_UNDEFINED;
    uint32_t host = 0;
    JS_ToUint32(ctx, &host, argv[0]);
    size_t save = w->len;
    if (!bqs_ops_u8(w, BQS_OP_COMP_HANDLED) || !bqs_ops_u32(w, host) || !bqs_ops_js_str(w, ctx, argv[1])) {
        w->len = save;
        return JS_ThrowOutOfMemory(ctx);
    }
    w->count++;
    bqs_ops_maybe_auto_flush(vm, w, ctx);
    return JS_UNDEFINED;
}

static JSValue bqs_ops_js_anim_custom(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    struct BqsAppVm *vm = NULL;
    BqsOpWriter *w = bqs_ops_of_ctx(ctx, &vm);
    if (!w || argc < 3) return JS_UNDEFINED;
    uint32_t id = 0;
    JS_ToUint32(ctx, &id, argv[0]);
    size_t save = w->len;
    if (!bqs_ops_u8(w, BQS_OP_ANIMATION) || !bqs_ops_u8(w, 0u) || !bqs_ops_u32(w, id)
        || !bqs_ops_js_str(w, ctx, argv[1]) || !bqs_ops_js_str(w, ctx, argv[2])) {
        w->len = save;
        return JS_ThrowOutOfMemory(ctx);
    }
    w->count++;
    bqs_ops_maybe_auto_flush(vm, w, ctx);
    return JS_UNDEFINED;
}

static JSValue bqs_ops_js_canvas_draw(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsOpWriter *w = bqs_ops_of_ctx(ctx, NULL);
    if (!w || argc < 2) return JS_UNDEFINED;
    uint32_t id = 0;
    JS_ToUint32(ctx, &id, argv[0]);
    size_t save = w->len;
    if (!bqs_ops_u8(w, BQS_OP_CANVAS_DRAW_JSON) || !bqs_ops_u32(w, id) || !bqs_ops_js_str(w, ctx, argv[1])) {
        w->len = save;
        return JS_ThrowOutOfMemory(ctx);
    }
    w->count++;
    return JS_UNDEFINED;
}

static JSValue bqs_ops_js_insert(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsOpWriter *w = bqs_ops_of_ctx(ctx, NULL);
    if (!w || argc < 3) return JS_UNDEFINED;
    uint32_t p = 0, c = 0, b = 0;
    JS_ToUint32(ctx, &p, argv[0]);
    JS_ToUint32(ctx, &c, argv[1]);
    JS_ToUint32(ctx, &b, argv[2]);
    size_t save = w->len;
    if (!bqs_ops_u8(w, BQS_OP_INSERT) || !bqs_ops_u32(w, p) || !bqs_ops_u32(w, c) || !bqs_ops_u32(w, b)) {
        w->len = save;
        return JS_ThrowOutOfMemory(ctx);
    }
    w->count++;
    return JS_UNDEFINED;
}

static JSValue bqs_ops_js_placeholder_tracked(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    struct BqsAppVm *vm = NULL;
    BqsOpWriter *w = bqs_ops_of_ctx(ctx, &vm);
    if (!w || argc < 3) return JS_UNDEFINED;
    uint32_t id = 0, parent_id = 0;
    JS_ToUint32(ctx, &id, argv[0]);
    JS_ToUint32(ctx, &parent_id, argv[1]);
    size_t save = w->len;
    if (!bqs_ops_u8(w, BQS_OP_PLACEHOLDER_INSERTED) || !bqs_ops_u32(w, id) || !bqs_ops_u32(w, parent_id)) {
        w->len = save;
        return JS_ThrowOutOfMemory(ctx);
    }
    w->count++;
    if (vm) {
        BqsRxGraph *rx = bqs_app_vm_rx(vm);
        bqs_rx_track_node_c(rx, ctx, argv[2]);
        bqs_ops_maybe_auto_flush(vm, w, ctx);
    }
    return JS_UNDEFINED;
}

static JSValue bqs_ops_js_placeholder(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsOpWriter *w = bqs_ops_of_ctx(ctx, NULL);
    if (!w || argc < 1) return JS_UNDEFINED;
    uint32_t id = 0;
    JS_ToUint32(ctx, &id, argv[0]);
    size_t save = w->len;
    if (!bqs_ops_u8(w, BQS_OP_PLACEHOLDER) || !bqs_ops_u32(w, id)) {
        w->len = save;
        return JS_ThrowOutOfMemory(ctx);
    }
    w->count++;
    return JS_UNDEFINED;
}

static JSValue bqs_ops_js_remove(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsOpWriter *w = bqs_ops_of_ctx(ctx, NULL);
    if (!w || argc < 2) return JS_UNDEFINED;
    uint32_t p = 0, c = 0;
    JS_ToUint32(ctx, &p, argv[0]);
    JS_ToUint32(ctx, &c, argv[1]);
    size_t save = w->len;
    if (!bqs_ops_u8(w, BQS_OP_REMOVE) || !bqs_ops_u32(w, p) || !bqs_ops_u32(w, c)) {
        w->len = save;
        return JS_ThrowOutOfMemory(ctx);
    }
    w->count++;
    return JS_UNDEFINED;
}

static JSValue bqs_ops_js_release(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsOpWriter *w = bqs_ops_of_ctx(ctx, NULL);
    if (!w || argc < 1) return JS_UNDEFINED;
    uint32_t id = 0;
    JS_ToUint32(ctx, &id, argv[0]);
    size_t save = w->len;
    if (!bqs_ops_u8(w, BQS_OP_RELEASE) || !bqs_ops_u32(w, id)) {
        w->len = save;
        return JS_ThrowOutOfMemory(ctx);
    }
    w->count++;
    return JS_UNDEFINED;
}

static JSValue bqs_ops_js_anim(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsOpWriter *w = bqs_ops_of_ctx(ctx, NULL);
    if (!w || argc < 2) return JS_UNDEFINED;
    uint32_t sub = 0, id = 0;
    JS_ToUint32(ctx, &sub, argv[0]);
    JS_ToUint32(ctx, &id, argv[1]);
    size_t save = w->len;
    if (!bqs_ops_u8(w, BQS_OP_ANIMATION) || !bqs_ops_u8(w, (uint8_t)sub) || !bqs_ops_u32(w, id)) {
        w->len = save;
        return JS_ThrowOutOfMemory(ctx);
    }
    for (int i = 2; i < argc; i++) {
        if (JS_IsUndefined(argv[i])) break;
        double d = 0;
        JS_ToFloat64(ctx, &d, argv[i]);
        if (!isfinite(d)) d = 0.0;
        if (!bqs_ops_f32(w, (float)d)) {
            w->len = save;
            return JS_ThrowOutOfMemory(ctx);
        }
    }
    w->count++;
    return JS_UNDEFINED;
}

static JSValue bqs_ops_js_command(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsOpWriter *w = bqs_ops_of_ctx(ctx, NULL);
    if (!w || argc < 2) return JS_UNDEFINED;
    uint32_t id = 0;
    JS_ToUint32(ctx, &id, argv[0]);
    size_t save = w->len;
    if (!bqs_ops_u8(w, BQS_OP_COMMAND_BIN) || !bqs_ops_u32(w, id) || !bqs_ops_js_str(w, ctx, argv[1])) {
        w->len = save;
        return JS_ThrowOutOfMemory(ctx);
    }
    JSValueConst payload = argc >= 3 ? argv[2] : JS_NULL;
    if (bqs_ops_write_val(w, ctx, payload, 0, false) != 0) {
        w->len = save;
        return JS_ThrowOutOfMemory(ctx);
    }
    w->count++;
    return JS_UNDEFINED;
}

/* registerTemplate(tmplId, metaNodesArr):
 * Each element of `metaNodesArr` is:
 * - text: { isText: true, parentIdx, text }
 * - element: { isText: false, parentIdx, tag, styleObj | null, propKeys: [...], propVals: [...] }
 */
static JSValue bqs_ops_js_register_template(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsOpWriter *w = bqs_ops_of_ctx(ctx, NULL);
    if (!w || argc < 2 || !JS_IsArray(argv[1])) return JS_FALSE;
    uint32_t tmpl_id = 0;
    JS_ToUint32(ctx, &tmpl_id, argv[0]);
    int64_t n = 0;
    if (JS_GetLength(ctx, argv[1], &n) < 0 || n <= 0) return JS_FALSE;

    size_t save = w->len;
    if (!bqs_ops_u8(w, BQS_OP_REGISTER_TEMPLATE) || !bqs_ops_u32(w, tmpl_id) || !bqs_ops_u32(w, (uint32_t)n)) {
        w->len = save;
        return JS_FALSE;
    }

    for (int64_t i = 0; i < n; i++) {
        JSValue item = JS_GetPropertyUint32(ctx, argv[1], (uint32_t)i);
        JSValue is_text_v = JS_GetPropertyStr(ctx, item, "isText");
        bool is_text = JS_ToBool(ctx, is_text_v) > 0;
        JS_FreeValue(ctx, is_text_v);

        JSValue pidx_v = JS_GetPropertyStr(ctx, item, "parentIdx");
        int32_t pidx = -1;
        JS_ToInt32(ctx, &pidx, pidx_v);
        JS_FreeValue(ctx, pidx_v);
        uint32_t parent_raw = pidx < 0 ? 0xFFFFFFFFu : (uint32_t)pidx;

        if (is_text) {
            JSValue txt_v = JS_GetPropertyStr(ctx, item, "text");
            bool ok = bqs_ops_u8(w, 1u) && bqs_ops_u32(w, parent_raw) && bqs_ops_js_str(w, ctx, txt_v);
            JS_FreeValue(ctx, txt_v);
            JS_FreeValue(ctx, item);
            if (!ok) { w->len = save; return JS_FALSE; }
        } else {
            JSValue tag_v = JS_GetPropertyStr(ctx, item, "tag");
            bool ok = bqs_ops_u8(w, 0u) && bqs_ops_u32(w, parent_raw) && bqs_ops_js_str(w, ctx, tag_v);
            JS_FreeValue(ctx, tag_v);
            if (!ok) { JS_FreeValue(ctx, item); w->len = save; return JS_FALSE; }

            /* Optional static style object */
            JSValue style_v = JS_GetPropertyStr(ctx, item, "styleObj");
            if (JS_IsObject(style_v)) {
                if (!bqs_ops_u8(w, 1u)) { JS_FreeValue(ctx, style_v); JS_FreeValue(ctx, item); w->len = save; return JS_FALSE; }
                size_t cnt_off = w->len;
                if (!bqs_ops_u32(w, 0u)) { JS_FreeValue(ctx, style_v); JS_FreeValue(ctx, item); w->len = save; return JS_FALSE; }
                uint32_t sc = 0;
                int sflags = 0;
                int src = bqs_ops_write_style_entries(w, ctx, style_v, 0, &sc, &sflags);
                JS_FreeValue(ctx, style_v);
                if (src != 0) { JS_FreeValue(ctx, item); w->len = save; return JS_FALSE; }
                bqs_ops_patch_u32(w, cnt_off, sc);
            } else {
                JS_FreeValue(ctx, style_v);
                if (!bqs_ops_u8(w, 0u)) { JS_FreeValue(ctx, item); w->len = save; return JS_FALSE; }
            }

            /* Static props array: propKeys / propVals */
            JSValue pkeys = JS_GetPropertyStr(ctx, item, "propKeys");
            JSValue pvals = JS_GetPropertyStr(ctx, item, "propVals");
            int64_t pk_len = 0;
            if (JS_IsArray(pkeys)) JS_GetLength(ctx, pkeys, &pk_len);
            if (!bqs_ops_u32(w, (uint32_t)pk_len)) {
                JS_FreeValue(ctx, pkeys); JS_FreeValue(ctx, pvals); JS_FreeValue(ctx, item);
                w->len = save;
                return JS_FALSE;
            }
            for (int64_t j = 0; j < pk_len; j++) {
                JSValue kv = JS_GetPropertyUint32(ctx, pkeys, (uint32_t)j);
                JSValue vv = JS_GetPropertyUint32(ctx, pvals, (uint32_t)j);
                bool kok = bqs_ops_js_str(w, ctx, kv);
                int vrc = kok ? bqs_ops_write_val(w, ctx, vv, 0, true) : -1;
                JS_FreeValue(ctx, kv);
                JS_FreeValue(ctx, vv);
                if (!kok || vrc != 0) {
                    JS_FreeValue(ctx, pkeys); JS_FreeValue(ctx, pvals); JS_FreeValue(ctx, item);
                    w->len = save;
                    return JS_FALSE;
                }
            }
            JS_FreeValue(ctx, pkeys);
            JS_FreeValue(ctx, pvals);
            JS_FreeValue(ctx, item);
        }
    }
    w->count++;
    return JS_TRUE;
}

static JSValue bqs_ops_js_clone_template(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsOpWriter *w = bqs_ops_of_ctx(ctx, NULL);
    if (!w || argc < 2) return JS_UNDEFINED;
    uint32_t base_id = 0, tmpl_id = 0;
    JS_ToUint32(ctx, &base_id, argv[0]);
    JS_ToUint32(ctx, &tmpl_id, argv[1]);
    size_t save = w->len;
    if (!bqs_ops_u8(w, BQS_OP_CLONE_TEMPLATE) || !bqs_ops_u32(w, base_id) || !bqs_ops_u32(w, tmpl_id)) {
        w->len = save;
        return JS_ThrowOutOfMemory(ctx);
    }
    w->count++;
    return JS_UNDEFINED;
}

static JSValue bqs_ops_js_append_raw(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsOpWriter *w = bqs_ops_of_ctx(ctx, NULL);
    if (!w || argc < 1) return JS_UNDEFINED;
    if (JS_GetTypedArrayType(argv[0]) == JS_TYPED_ARRAY_UINT8) {
        size_t blen = 0;
        uint8_t *ptr = JS_GetUint8Array(ctx, &blen, argv[0]);
        if (ptr && blen > 0) {
            if (!bqs_ops_bytes(w, ptr, blen)) return JS_ThrowOutOfMemory(ctx);
            w->count++;
            return JS_UNDEFINED;
        }
        if (JS_HasException(ctx)) JS_FreeValue(ctx, JS_GetException(ctx));
    }
    if (JS_IsArray(argv[0])) {
        int64_t n = 0;
        JS_GetLength(ctx, argv[0], &n);
        size_t save = w->len;
        if (!bqs_ops_reserve(w, (size_t)n)) return JS_ThrowOutOfMemory(ctx);
        for (int64_t i = 0; i < n; i++) {
            JSValue b = JS_GetPropertyUint32(ctx, argv[0], (uint32_t)i);
            uint32_t bv = 0;
            JS_ToUint32(ctx, &bv, b);
            JS_FreeValue(ctx, b);
            w->data[w->len++] = (uint8_t)(bv & 0xFFu);
        }
        if (w->len > save) w->count++;
    }
    return JS_UNDEFINED;
}

static JSValue bqs_ops_js_count(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val; (void)argc; (void)argv;
    BqsOpWriter *w = bqs_ops_of_ctx(ctx, NULL);
    return JS_NewUint32(ctx, w ? w->count : 0u);
}

static JSValue bqs_ops_js_flush_count(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val; (void)argc; (void)argv;
    BqsOpWriter *w = bqs_ops_of_ctx(ctx, NULL);
    return JS_NewUint32(ctx, w ? w->flush_count : 0u);
}

static JSValue bqs_ops_js_flush(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val; (void)argc; (void)argv;
    struct BqsAppVm *vm = NULL;
    BqsOpWriter *w = bqs_ops_of_ctx(ctx, &vm);
    if (!w || !vm || w->count == 0) return JS_UNDEFINED;

    /* Stamp op count at bytes 0..4, submit ZERO-COPY view straight to Blood DomBridge! */
    uint32_t cnt = w->count;
    size_t send_len = w->len;
    bqs_ops_patch_u32(w, 0u, cnt);

    /* Reset BEFORE re-entrant dispatch so nested ops never overwrite in-flight slice:
     * Wait: BQS_APP_CALL_PACKED_OP is synchronous and does NOT execute JS before copying.
     * Resetting len=4/count=0 right after dispatch keeps the pointer 100% valid during dispatch. */
    w->flush_count++;
    JSValue ret = bqs_app_dispatch_packed_ops_raw(vm, ctx, w->data, send_len);
    w->len = 4u;
    w->count = 0u;
    return ret;
}

/* ---------- Install & Free ---------- */

bool bqs_ops_install(struct BqsAppVm *vm, JSRuntime *rt, JSContext *ctx) {
    (void)rt;
    BqsOpWriter *w = (BqsOpWriter *)calloc(1, sizeof(BqsOpWriter));
    if (!w) return false;
    w->cap = 16384u;
    w->data = (uint8_t *)malloc(w->cap);
    if (!w->data) {
        free(w);
        return false;
    }
    w->len = 4u; /* bytes 0..4 reserved for op_count */
    w->count = 0u;
    w->flush_count = 0u;

    w->atom_tinto_anim = JS_NewAtom(ctx, "__tintoAnim");
    w->atom_id = JS_NewAtom(ctx, "id");
    w->atom_av = JS_NewAtom(ctx, "__av");
    w->atom_node_id = JS_NewAtom(ctx, "__nodeId");
    w->atom_node = JS_NewAtom(ctx, "__node");
    w->atom_cursor = JS_NewAtom(ctx, "cursor");
    w->atom_user_select = JS_NewAtom(ctx, "userSelect");
    w->atom_pointer_events = JS_NewAtom(ctx, "pointerEvents");
    w->atom_length = JS_NewAtom(ctx, "length");

    for (uint32_t i = 0; i < BQS_STYLE_KEY_COUNT; i++) {
        JSAtom a = JS_NewAtom(ctx, BQS_STYLE_KEY_NAMES[i]);
        w->style_atoms[i] = a;
        uint32_t mask = BQS_STYLE_HT_SIZE - 1u;
        uint32_t idx = ((uint32_t)a * 2654435761u) & mask;
        while (w->style_ht_atoms[idx] != JS_ATOM_NULL) idx = (idx + 1u) & mask;
        w->style_ht_atoms[idx] = a;
        w->style_ht_ids[idx] = (uint8_t)(i + 1u);
    }

    for (uint32_t i = 0; i < BQS_PROP_KEY_COUNT; i++) {
        JSAtom a = JS_NewAtom(ctx, BQS_PROP_KEY_NAMES[i]);
        w->prop_atoms[i] = a;
        uint32_t mask = BQS_PROP_HT_SIZE - 1u;
        uint32_t idx = ((uint32_t)a * 2654435761u) & mask;
        while (w->prop_ht_atoms[idx] != JS_ATOM_NULL) idx = (idx + 1u) & mask;
        w->prop_ht_atoms[idx] = a;
        w->prop_ht_ids[idx] = (uint8_t)(i + 1u);
    }

    for (uint32_t i = 0; i < BQS_TAG_NAME_COUNT; i++) {
        JSAtom a = JS_NewAtom(ctx, BQS_TAG_NAMES[i]);
        w->tag_atoms[i] = a;
        uint32_t mask = BQS_TAG_HT_SIZE - 1u;
        uint32_t idx = ((uint32_t)a * 2654435761u) & mask;
        while (w->tag_ht_atoms[idx] != JS_ATOM_NULL) idx = (idx + 1u) & mask;
        w->tag_ht_atoms[idx] = a;
        w->tag_ht_ids[idx] = (uint8_t)(i + 1u);
    }

    JSValue api = JS_NewObject(ctx);
    JS_DefinePropertyValueStr(ctx, api, "create", JS_NewCFunction(ctx, bqs_ops_js_create, "create", 2), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "createTracked", JS_NewCFunction(ctx, bqs_ops_js_create_tracked, "createTracked", 3), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "createComp", JS_NewCFunction(ctx, bqs_ops_js_create_comp, "createComp", 4), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "createText", JS_NewCFunction(ctx, bqs_ops_js_create_text, "createText", 2), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "createTextTracked", JS_NewCFunction(ctx, bqs_ops_js_create_text_tracked, "createTextTracked", 3), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "createTextAppended", JS_NewCFunction(ctx, bqs_ops_js_create_text_appended, "createTextAppended", 4), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "setText", JS_NewCFunction(ctx, bqs_ops_js_set_text, "setText", 2), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "setClass", JS_NewCFunction(ctx, bqs_ops_js_set_class, "setClass", 2), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "setStyle", JS_NewCFunction(ctx, bqs_ops_js_set_style, "setStyle", 3), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "lastHash", JS_NewCFunction(ctx, bqs_ops_js_last_hash, "lastHash", 0), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "setStyleJson", JS_NewCFunction(ctx, bqs_ops_js_set_style_json, "setStyleJson", 2), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "setProp", JS_NewCFunction(ctx, bqs_ops_js_set_prop, "setProp", 4), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "setNativeProp", JS_NewCFunction(ctx, bqs_ops_js_set_native_prop, "setNativeProp", 4), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "setNativeStyleProp", JS_NewCFunction(ctx, bqs_ops_js_set_native_style_prop, "setNativeStyleProp", 4), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "setPseudoStyle", JS_NewCFunction(ctx, bqs_ops_js_set_pseudo_style, "setPseudoStyle", 4), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "setPropJson", JS_NewCFunction(ctx, bqs_ops_js_set_prop_json, "setPropJson", 3), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "listen", JS_NewCFunction(ctx, bqs_ops_js_listen, "listen", 3), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "setListened", JS_NewCFunction(ctx, bqs_ops_js_set_listened, "setListened", 2), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "compHandled", JS_NewCFunction(ctx, bqs_ops_js_comp_handled, "compHandled", 2), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "canvasDraw", JS_NewCFunction(ctx, bqs_ops_js_canvas_draw, "canvasDraw", 2), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "insert", JS_NewCFunction(ctx, bqs_ops_js_insert, "insert", 3), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "placeholder", JS_NewCFunction(ctx, bqs_ops_js_placeholder, "placeholder", 1), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "placeholderTracked", JS_NewCFunction(ctx, bqs_ops_js_placeholder_tracked, "placeholderTracked", 3), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "remove", JS_NewCFunction(ctx, bqs_ops_js_remove, "remove", 2), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "release", JS_NewCFunction(ctx, bqs_ops_js_release, "release", 1), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "anim", JS_NewCFunction(ctx, bqs_ops_js_anim, "anim", 5), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "animCustom", JS_NewCFunction(ctx, bqs_ops_js_anim_custom, "animCustom", 3), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "command", JS_NewCFunction(ctx, bqs_ops_js_command, "command", 3), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "registerTemplate", JS_NewCFunction(ctx, bqs_ops_js_register_template, "registerTemplate", 2), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "cloneTemplate", JS_NewCFunction(ctx, bqs_ops_js_clone_template, "cloneTemplate", 2), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "appendRaw", JS_NewCFunction(ctx, bqs_ops_js_append_raw, "appendRaw", 1), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "count", JS_NewCFunction(ctx, bqs_ops_js_count, "count", 0), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "flushCount", JS_NewCFunction(ctx, bqs_ops_js_flush_count, "flushCount", 0), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "flush", JS_NewCFunction(ctx, bqs_ops_js_flush, "flush", 0), JS_PROP_C_W_E);

    JSValue global = JS_GetGlobalObject(ctx);
    JS_DefinePropertyValueStr(ctx, global, "__bjs_ops", api, JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE);
    JS_FreeValue(ctx, global);

    bqs_app_vm_set_ops(vm, w);
    return true;
}

void bqs_ops_free(BqsOpWriter *w, JSRuntime *rt) {
    if (!w) return;
    if (rt) {
        JS_FreeAtomRT(rt, w->atom_tinto_anim);
        JS_FreeAtomRT(rt, w->atom_id);
        JS_FreeAtomRT(rt, w->atom_av);
        JS_FreeAtomRT(rt, w->atom_node_id);
        JS_FreeAtomRT(rt, w->atom_node);
        JS_FreeAtomRT(rt, w->atom_cursor);
        JS_FreeAtomRT(rt, w->atom_user_select);
        JS_FreeAtomRT(rt, w->atom_pointer_events);
        JS_FreeAtomRT(rt, w->atom_length);
        for (uint32_t i = 0; i < BQS_STYLE_KEY_COUNT; i++) {
            JS_FreeAtomRT(rt, w->style_atoms[i]);
        }
        for (uint32_t i = 0; i < BQS_PROP_KEY_COUNT; i++) {
            JS_FreeAtomRT(rt, w->prop_atoms[i]);
        }
        for (uint32_t i = 0; i < BQS_TAG_NAME_COUNT; i++) {
            JS_FreeAtomRT(rt, w->tag_atoms[i]);
        }
    }
    free(w->data);
    free(w);
}
