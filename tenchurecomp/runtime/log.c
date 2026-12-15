/* Every LOG line goes through rt_log: the user's profile folder (USERPROFILE, any case, / and \ the same) is
 * written as %USERPROFILE%, so a log can be shared without the user's name. The folder is read once, by
 * log_privacy_init at the start of main, before any other thread runs. From the Mat Hoffman 2 runtime (log.c). */
#include "rt.h"
#include <windows.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

static char prof[3 * MAX_PATH]; static size_t plen;

void log_privacy_init(void) {
    const char *up = getenv("USERPROFILE");
    if (up && strlen(up) >= 4 && strlen(up) < sizeof prof) { strcpy(prof, up); plen = strlen(prof); }
    while (plen > 3 && (prof[plen - 1] == '\\' || prof[plen - 1] == '/')) prof[--plen] = 0;
    if (plen < 4) plen = 0;   /* a match must be at least 4 bytes: the output room below counts on it */
}

/* a path prefix, any case, / and \ the same */
static int same_path(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        char x = a[i], y = b[i];
        if (x == '/') x = '\\';
        if (y == '/') y = '\\';
        if ((x >= 'A' && x <= 'Z' ? x + 32 : x) != (y >= 'A' && y <= 'Z' ? y + 32 : y)) return 0;
    }
    return 1;
}

/* the profile folder -> %USERPROFILE%; out has room for n * 4 + 16 */
static size_t strip(const char *in, size_t n, char *out) {
    size_t o = 0;
    for (size_t i = 0; i < n; ) {
        /* a whole folder name only: C:\Users\Bob must not match in C:\Users\Bobby. Masked unless a name character
           follows (a letter, a digit, _ or -, or a UTF-8 byte): any other character ends the folder name */
        unsigned char nx = i + plen < n ? (unsigned char)in[i + plen] : 0;
        int name_char = (nx >= 'a' && nx <= 'z') || (nx >= 'A' && nx <= 'Z') || (nx >= '0' && nx <= '9') || nx == '_' ||
                        nx == '-' || nx >= 0x80;
        if (plen && n - i >= plen && same_path(in + i, prof, plen) && !name_char) {
            memcpy(out + o, "%USERPROFILE%", 13); o += 13; i += plen;
        }
        else out[o++] = in[i++];
    }
    return o;
}

void rt_log(const char *fmt, ...) {
    char b[1024], *p = b;
    va_list ap; va_start(ap, fmt); int n = vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
    if (n < 0) return;
    if ((size_t)n >= sizeof b) {
        p = malloc((size_t)n + 1);
        if (!p) { p = b; n = (int)sizeof b - 1; }
        else { va_start(ap, fmt); vsnprintf(p, (size_t)n + 1, fmt, ap); va_end(ap); }
    }
    char sb[4096 + 16], *o = NULL; const char *s = p; size_t len = (size_t)n;
    if (plen && len >= plen) {   /* growth: each match of at least 4 bytes becomes 13 */
        size_t cap = len * 4 + 16;
        o = cap <= sizeof sb ? sb : malloc(cap);
        if (o) { len = strip(p, len, o); s = o; }
        else { s = "(a log line was dropped: out of memory)\n"; len = strlen(s); }   /* never unmasked */
    }
    fwrite(s, 1, len, stderr);   /* one call: the CRT keeps the line whole between threads */
    if (o && o != sb) free(o);
    if (p != b) free(p);
}
