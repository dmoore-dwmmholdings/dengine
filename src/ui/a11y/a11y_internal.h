#ifndef DE_UI_A11Y_INTERNAL_H
#define DE_UI_A11Y_INTERNAL_H
#include "ui/widgets/widgets_internal.h"

typedef struct de_ui_a11y_ctx {
    u64 parent;
    bool disabled, suppress_text;
} de_ui_a11y_ctx;
typedef struct de_ui_a11y_item {
    u32 index; /**< record index; DE_UI_NONE_INDEX = none */
    de_ui_a11y_ctx ctx;
} de_ui_a11y_item;

/** DENG-1327: the neutral accessibility tree. Built on demand by de_ui_a11y_update(); nothing
 * is allocated when the tree is unchanged and the buffers have grown to fit. */
typedef struct de_ui_a11y {
    de_ui *ui;
    de_component accessible;
    de_a11y_node *nodes;
    u32 *hint_offset;        /**< per node: byte offset of the hint into `chars`, or UINT32_MAX */
    u32 *label_offset;       /**< per node: byte offset into `chars`, or UINT32_MAX */
    de_ui_a11y_item *stack;
    char *chars;
    u32 count, node_capacity, stack_capacity;
    u32 chars_used, chars_capacity;
    u64 hash;
    f32 pixels_per_point;
    bool built, enabled;
    de_window window;
    de_platform_a11y *bridge;
    bool bridge_dirty;
    de_system system;
} de_ui_a11y;

de_result de_ui__a11y_init(de_ui *ui);
void de_ui__a11y_attach(de_ui *ui);
void de_ui__a11y_detach(de_ui *ui);
void de_ui__a11y_shutdown(de_ui *ui);
#endif
