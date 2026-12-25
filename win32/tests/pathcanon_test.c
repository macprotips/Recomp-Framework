// cc -I win32/runtime win32/tests/pathcanon_test.c -o /tmp/pathcanon_test && /tmp/pathcanon_test
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "pathcanon.h"

static void check(const char *in, const char *want) {
    uint16_t src[300], dst[300];
    size_t i = 0;
    for (; in[i]; i++)
        src[i] = (uint8_t)in[i];
    src[i] = 0;
    assert(path_canonicalize_w(src, dst, 300));
    char got[300];
    for (i = 0; dst[i]; i++)
        got[i] = (char)dst[i];
    got[i] = 0;
    if (strcmp(got, want)) {
        fprintf(stderr, "%s -> %s, want %s\n", in, got, want);
        assert(0);
    }
}

int main(void) {
    check("C:\\a\\b\\..\\c", "C:\\a\\c");
    check("C:\\a\\.\\b", "C:\\a\\b");
    check("C:\\a\\b\\..\\..\\..\\x", "C:\\x");   // never above the root
    check("C:\\a\\b\\..\\", "C:\\a\\");          // trailing backslash kept
    check("C:\\", "C:\\");
    check("..\\data\\x.dat", "data\\x.dat");
    check("\\\\server\\share\\..\\y", "\\\\server\\y");
    check("a\\..", "\\");                         // empty -> "\"
    check("C:\\Games\\FarCry3\\bin\\..\\data_win32\\", "C:\\Games\\FarCry3\\data_win32\\");
    uint16_t big[400], out[10];
    for (int i = 0; i < 399; i++)
        big[i] = 'a';
    big[399] = 0;
    assert(!path_canonicalize_w(big, out, 10));   // too long
    puts("pathcanon ok");
    return 0;
}
