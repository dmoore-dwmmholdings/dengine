/* share_common.c: argument checks and names shared by every share backend (DENG-984). */
#include "platform/share_internal.h"

#include <math.h>
#include <string.h>

const char *de_share_outcome_name(de_share_outcome o) {
    switch (o) {
    case DE_SHARE_COMPLETED: return "completed";
    case DE_SHARE_CANCELLED: return "cancelled";
    }
    return "?";
}

/* A scheme (letter, then letters, digits, + - .), then "://" and at least one more byte. */
static bool de__share_url_ok(const char *url) {
    if (!(((url[0] | 0x20) >= 'a') && ((url[0] | 0x20) <= 'z')))
        return false;
    size_t i = 1;
    for (; url[i] != '\0'; i++) {
        char c = url[i];
        bool alpha = ((c | 0x20) >= 'a' && (c | 0x20) <= 'z');
        if (!(alpha || (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.'))
            break;
    }
    return strncmp(url + i, "://", 3) == 0 && url[i + 3] != '\0';
}

de_result de_share_validate(const de_share_request *req) {
    if (req == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_share_present: request is NULL");
    bool has_text = req->text != NULL && req->text[0] != '\0';
    bool has_url = req->url != NULL && req->url[0] != '\0';
    bool has_rgba = req->image_rgba != NULL;
    bool has_path = req->image_path != NULL && req->image_path[0] != '\0';
    if (!has_text && !has_url && !has_rgba && !has_path)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_share_present: nothing to share (set text, url or an image)");
    if (req->text != NULL && strlen(req->text) > DE_SHARE_TEXT_MAX)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_share_present: text is longer than %u bytes",
                       (unsigned)DE_SHARE_TEXT_MAX);
    if (req->url != NULL) {
        if (strlen(req->url) > DE_SHARE_URL_MAX)
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_share_present: url is longer than %u bytes",
                           (unsigned)DE_SHARE_URL_MAX);
        if (has_url && !de__share_url_ok(req->url))
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                           "de_share_present: url needs a scheme and host (\"https://...\")");
        if (!has_url)
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_share_present: url is empty");
    }
    if (has_rgba && req->image_path != NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_share_present: set image_rgba or image_path, not both");
    if (has_rgba) {
        if (req->image_width < 1 || req->image_width > DE_SHARE_IMAGE_SIDE_MAX ||
            req->image_height < 1 || req->image_height > DE_SHARE_IMAGE_SIDE_MAX)
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                           "de_share_present: image size %ux%u is not in 1..%u",
                           (unsigned)req->image_width, (unsigned)req->image_height,
                           (unsigned)DE_SHARE_IMAGE_SIDE_MAX);
    } else if (req->image_width != 0 || req->image_height != 0) {
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_share_present: image_width/height set without image_rgba");
    }
    if (req->image_path != NULL) {
        if (!has_path)
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_share_present: image_path is empty");
        if (strlen(req->image_path) > DE_SHARE_PATH_MAX)
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                           "de_share_present: image_path is longer than %u bytes",
                           (unsigned)DE_SHARE_PATH_MAX);
    }
    if (req->anchor.valid) {
        const de_share_anchor *a = &req->anchor;
        if (!isfinite(a->x) || !isfinite(a->y) || !isfinite(a->w) || !isfinite(a->h) ||
            a->w < 0.0f || a->h < 0.0f)
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                           "de_share_present: anchor must be finite with w, h >= 0");
    }
    return DE_OK;
}
