/* The PICO-8 recompiler built on the project's own front end, used by the p8n
 * tool and by m0recomp:
 *   p8n cart.p8|cart.p8.png (-o dir | --info)
 */
#include "p8_api.h"
#include "p8_emit.h"
#include "p8_png.h"
#include "p8_text.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { SOURCE_BYTES = 128 * 1024 };

int p8n_main(int argc, char **argv)
{
    const char *path = NULL, *folder = NULL;
    int info = 0;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "-o") && i + 1 < argc) folder = argv[++i];
        else if (!strcmp(argv[i], "--info")) info = 1;
        else path = argv[i];
    }
    if (!path || (!folder && !info)) {
        fprintf(stderr, "usage: p8n cart.p8|cart.p8.png (-o dir | --info)\n");
        return 1;
    }
    static uint8_t image[0x4300];
    static char cart_lua[SOURCE_BYTES], source[SOURCE_BYTES + 1];
    const size_t size = strlen(path);
    const int text = size >= 3 && path[size - 3] == '.' &&
                     (path[size - 2] == 'p' || path[size - 2] == 'P') && path[size - 1] == '8';
    if (text ? p8_read_text(path, image, cart_lua, sizeof cart_lua)
             : p8_read_png(path, image, cart_lua, sizeof cart_lua))
        return 1;

    const int added = p8_api_prepend(cart_lua, source, sizeof source);
    if (added < 0) {
        fprintf(stderr, "p8n: %s: source too long\n", path);
        return 1;
    }

    P8Tree tree;
    P8Error error;
    P8Scopes scopes;
    P8Ir ir;
    if (p8_parse(source, strlen(source), &tree, &error)) {
        fprintf(stderr, "cart:%u:%u: %s\n", error.line - (unsigned)added, error.col, error.message);
        return 1;
    }
    int status = 1;
    if (!p8_resolve(&tree, &scopes)) {
        if (!p8_lower(&tree, &scopes, &ir)) {
            const P8EmitInput input = { path, cart_lua, image, info ? NULL : folder };
            status = p8_emit(&tree, &scopes, &ir, &input);
            p8_ir_free(&ir);
        }
        p8_scopes_free(&scopes);
    }
    p8_tree_free(&tree);
    return status;
}
