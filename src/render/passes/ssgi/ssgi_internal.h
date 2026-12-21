#ifndef DE_RENDER_SSGI_INTERNAL_H
#define DE_RENDER_SSGI_INTERNAL_H
#include "render/passes/ssr/ssr_internal.h"
DE_EXTERN_C_BEGIN
typedef struct de__ssgi de__ssgi;
typedef de__screen_trace_info de__ssgi_info;
/** Borrows renderer-owned final-depth/HDR history from SSR's common infrastructure. The SSGI
 * trace shares its implementation with SSR (passes/ssr/ssr.c). */
de_result de__ssgi_create(de_renderer *r, de__ssgi **out);
/** DENG-1322: makes the kernels a forward renderer left out at create (a no-op when they exist). */
de_result de__ssgi_pipelines(de__ssgi *s);
void de__ssgi_destroy(de__ssgi *s);
void de__ssgi_view_complete(de__ssgi *s, de_view view, u64 frame, bool success);
bool de__ssgi_view_info(const de__ssgi *s, de_view view, de__ssgi_info *out);
DE_EXTERN_C_END
#endif
