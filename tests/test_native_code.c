#include "../targets/common/host/m0_native_code.h"
#include <assert.h>

int main(int argc, char **argv)
{
    if (argc != 2) return 2;
    uint8_t seen[256] = {0};
    M0NativeCode c = {argv[1], "test-v1", seen, 256, 2};
    seen[0] = 1;
    assert(m0_code_save(&c));
    memset(seen, 0, sizeof seen);
    seen[255] = 1;
    assert(m0_code_save(&c));
    memset(seen, 0, sizeof seen);
    assert(m0_code_load(&c) && seen[0] && seen[255] && !seen[1]);
    c.signature = "other";
    assert(!m0_code_save(&c));
    c.signature = "test-v1";
    assert(m0_code_load(&c));
    return 0;
}
