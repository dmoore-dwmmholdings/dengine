/* Placeholder: keeps de_decal a non-empty static library. DeDecal rendering lives in de_render
 * (src/render/passes/decal, DENG-1214): the render world extracts every DeDecal and the renderer's
 * "decal" view stage projects them into the G-buffer, so this gameplay module has no decal code
 * of its own yet (placement helpers would go here).
 * The extern anchor keeps the static function referenced (-Wunused-function, MSVC C4505) and
 * gives the archive a symbol (Apple ranlib warns about members with no symbols). */
static int de__decal_stub(void) {
    return 0;
}

int de__decal_stub_anchor(void);
int de__decal_stub_anchor(void) {
    return de__decal_stub();
}
