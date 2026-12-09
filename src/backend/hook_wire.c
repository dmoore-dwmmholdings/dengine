/* hook_wire.c: the hook worker protocol, shared by every platform (DENG-1157, Disegno DBE-R25).
 *
 * The outcome frame and its strict check are the same for the POSIX worker (fork() and a socket
 * pair, hook_worker.c) and the Windows worker (a new process and a named pipe). The CALL request
 * carries a call to the Windows worker, which shares no memory with the server: where the hook
 * is (module, offset, image size and link time), the limits and every input of the ctx. The
 * server encodes it; the worker decodes it strictly and checks the module before it trusts the
 * offset. See backend_internal.h for the layout. */
#include "backend_internal.h"

#include <string.h>

_Static_assert(sizeof(de__hook_call_head) % 8u == 0, "the head keeps the payload aligned");

/* ---------- Outcome frame ---------- */

void de__hook_frame_put(const de__hook_outcome *o, de__hook_frame *fr) {
    memset(fr, 0, sizeof *fr);
    fr->magic = DE__HOOK_WIRE_MAGIC;
    fr->result = (u32)o->result;
    fr->fault = (u32)o->fault;
    fr->count = o->reasons.count <= DE__HOOK_REASONS_MAX ? o->reasons.count : DE__HOOK_REASONS_MAX;
    memcpy(fr->text, o->reasons.text, sizeof fr->text);
    fr->miss_count = o->miss_count <= DE_BACKEND_CONTENT_LOOKUP_MAX ? o->miss_count
                                                                    : DE_BACKEND_CONTENT_LOOKUP_MAX;
    memcpy(fr->misses, o->misses, sizeof fr->misses);
}

static bool key_ok(const de__hook_lookup_key *k) {
    return memchr(k->type, '\0', sizeof k->type) != NULL && k->item_id > 0 && k->version >= 0;
}

bool de__hook_frame_take(const de__hook_frame *fr, de__hook_outcome *out) {
    if (fr->magic != DE__HOOK_WIRE_MAGIC || fr->result > (u32)DE_BACKEND_HOOK_ERROR ||
        fr->fault > (u32)DE__HOOK_FAULT_MEMORY || fr->count > DE__HOOK_REASONS_MAX)
        return false;
    for (u32 i = 0; i < fr->count; ++i)
        if (memchr(fr->text[i], '\0', sizeof fr->text[i]) == NULL)
            return false;
    /* The misses are the worker's word only: well-formed keys, which the server then answers in
     * the call's own tenant (DENG-1249). A malformed one means a broken worker. */
    if (fr->miss_count > DE_BACKEND_CONTENT_LOOKUP_MAX)
        return false;
    for (u32 i = 0; i < fr->miss_count; ++i)
        if (!key_ok(&fr->misses[i]))
            return false;
    out->result = (de_backend_hook_result)fr->result;
    out->fault = (de__hook_fault)fr->fault;
    out->reasons.count = 0;
    /* Through de_backend_hook_reason() again: the text is cleaned on this side too. */
    for (u32 i = 0; i < fr->count; ++i)
        de_backend_hook_reason(&out->reasons, fr->text[i]);
    out->miss_count = fr->miss_count;
    memset(out->misses, 0, sizeof out->misses);
    memcpy(out->misses, fr->misses, sizeof out->misses[0] * fr->miss_count);
    return true;
}

/* ---------- CALL request ---------- */

static size_t cstr_len(const char *s) {
    return s ? strlen(s) + 1u : 1u; /* with the NUL; NULL travels as "" */
}

static u8 *put(u8 *p, const void *src, size_t n) {
    if (n)
        memcpy(p, src, n);
    return p + n;
}

de_result de__hook_call_encode(const de__hook_call_head *head, const u8 *module,
                               const de_backend_content_ctx *ctx, const de_allocator *a,
                               u8 **out, size_t *out_size) {
    *out = NULL;
    *out_size = 0;
    de__hook_call_head h = *head;
    h.magic = DE__HOOK_CALL_MAGIC;
    h.version = DE__HOOK_CALL_VERSION;
    h.head_size = (u32)sizeof h;
    h.flags = 0;
    h.pad = 0;
    h.item_id = ctx->item_id;
    h.account_id = ctx->account_id;
    h.version_id = ctx->version;
    h.target = (u32)ctx->target;
    const struct de_backend_content_lookups *lk = ctx->lookups;
    h.lookup_count = 0;
    if (lk) {
        if (lk->count > DE_BACKEND_CONTENT_LOOKUP_MAX)
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "hook call: too many lookups");
        h.flags |= DE__HOOK_CALL_LOOKUPS | (lk->final ? DE__HOOK_CALL_FINAL : 0u);
        h.lookup_count = lk->count;
    }
    const size_t tl = cstr_len(ctx->tenant), yl = cstr_len(ctx->type);
    const size_t lens[8] = {tl,
                            yl,
                            ctx->data.len,
                            ctx->changelog.len,
                            ctx->text.len,
                            ctx->metadata.len,
                            ctx->title.len,
                            ctx->description.len};
    u64 total = (u64)sizeof h + h.module_len;
    for (int i = 0; i < 8; ++i) {
        if (lens[i] > DE__HOOK_CALL_MAX)
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "hook call: an input is too large");
        total += lens[i];
    }
    total += (u64)h.lookup_count * (sizeof(de__hook_lookup_key) + sizeof(de_backend_item_info));
    if (h.module_len > DE__HOOK_MODULE_MAX || total > DE__HOOK_CALL_MAX)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "hook call: too large for a worker");
    h.tenant_len = (u32)tl;
    h.type_len = (u32)yl;
    h.data_len = (u32)lens[2];
    h.changelog_len = (u32)lens[3];
    h.text_len = (u32)lens[4];
    h.metadata_len = (u32)lens[5];
    h.title_len = (u32)lens[6];
    h.description_len = (u32)lens[7];
    const size_t size = sizeof(u32) + (size_t)total;
    u8 *buf = (u8 *)DE_ALLOC(a, size, 16, DE_MEM_NET);
    if (!buf)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "hook call request");
    const u32 body = (u32)total;
    u8 *p = put(buf, &body, sizeof body);
    p = put(p, &h, sizeof h);
    p = put(p, module, h.module_len);
    p = put(p, ctx->tenant ? ctx->tenant : "", tl);
    p = put(p, ctx->type ? ctx->type : "", yl);
    p = put(p, ctx->data.ptr, ctx->data.len);
    p = put(p, ctx->changelog.ptr, ctx->changelog.len);
    p = put(p, ctx->text.ptr, ctx->text.len);
    p = put(p, ctx->metadata.ptr, ctx->metadata.len);
    p = put(p, ctx->title.ptr, ctx->title.len);
    p = put(p, ctx->description.ptr, ctx->description.len);
    if (lk) {
        p = put(p, lk->keys, sizeof lk->keys[0] * lk->count);
        p = put(p, lk->info, sizeof lk->info[0] * lk->count);
    }
    DE_ASSERT((size_t)(p - buf) == size);
    *out = buf;
    *out_size = size;
    return DE_OK;
}

/* Takes `n` bytes at *p (bounds already checked) as a de_str. */
static de_str take(const u8 **p, u32 n) {
    const de_str s = {(const char *)*p, n};
    *p += n;
    return s;
}

static bool cstr_ok(const u8 *p, u32 n) {
    return n >= 1u && p[n - 1u] == '\0' && memchr(p, '\0', n) == p + n - 1u;
}

bool de__hook_call_decode(const u8 *buf, size_t n, de__hook_call_view *out) {
    memset(out, 0, sizeof *out);
    if (!buf || n < sizeof(de__hook_call_head) || n > DE__HOOK_CALL_MAX)
        return false;
    de__hook_call_head h;
    memcpy(&h, buf, sizeof h);
    if (h.magic != DE__HOOK_CALL_MAGIC || h.version != DE__HOOK_CALL_VERSION ||
        h.head_size != (u32)sizeof h ||
        (h.flags & ~(u32)(DE__HOOK_CALL_LOOKUPS | DE__HOOK_CALL_FINAL)) != 0)
        return false;
    if (h.module_len > DE__HOOK_MODULE_MAX || h.lookup_count > DE_BACKEND_CONTENT_LOOKUP_MAX ||
        (!(h.flags & DE__HOOK_CALL_LOOKUPS) && (h.lookup_count || (h.flags & DE__HOOK_CALL_FINAL))))
        return false;
    if (h.target > (u32)DE_BACKEND_LISTING_TAKEN_DOWN || h.fn_rva == 0 ||
        h.fn_rva >= h.image_size || h.user_rva >= h.image_size)
        return false;
    const u64 need = (u64)sizeof h + h.module_len + h.tenant_len + h.type_len + h.data_len +
                     h.changelog_len + h.text_len + h.metadata_len + h.title_len +
                     h.description_len +
                     (u64)h.lookup_count *
                         (sizeof(de__hook_lookup_key) + sizeof(de_backend_item_info));
    if (need != (u64)n)
        return false;
    const u8 *p = buf + sizeof h;
    out->module = p;
    p += h.module_len;
    if (!cstr_ok(p, h.tenant_len))
        return false;
    out->ctx.tenant = (const char *)p;
    p += h.tenant_len;
    if (!cstr_ok(p, h.type_len))
        return false;
    out->ctx.type = (const char *)p;
    p += h.type_len;
    out->ctx.data = take(&p, h.data_len);
    out->ctx.changelog = take(&p, h.changelog_len);
    out->ctx.text = take(&p, h.text_len);
    out->ctx.metadata = take(&p, h.metadata_len);
    out->ctx.title = take(&p, h.title_len);
    out->ctx.description = take(&p, h.description_len);
    out->ctx.item_id = h.item_id;
    out->ctx.account_id = h.account_id;
    out->ctx.version = h.version_id;
    out->ctx.target = (de_backend_listing)h.target;
    out->ctx.timeout_ms = h.timeout_ms;
    out->ctx.memory_bytes = h.memory_bytes;
    if (h.flags & DE__HOOK_CALL_LOOKUPS) {
        struct de_backend_content_lookups *lk = &out->lk;
        lk->count = h.lookup_count;
        lk->final = (h.flags & DE__HOOK_CALL_FINAL) != 0;
        memcpy(lk->keys, p, sizeof lk->keys[0] * h.lookup_count);
        p += sizeof lk->keys[0] * h.lookup_count;
        memcpy(lk->info, p, sizeof lk->info[0] * h.lookup_count);
        for (u32 i = 0; i < h.lookup_count; ++i)
            if (!key_ok(&lk->keys[i]) || (u32)lk->info[i].found > (u32)DE_BACKEND_ITEM_UNAVAILABLE)
                return false;
        out->ctx.lookups = lk;
    }
    out->head = h;
    return true;
}
