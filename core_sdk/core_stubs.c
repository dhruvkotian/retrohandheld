/*
 * Minimal freestanding runtime shared by loadable cores.
 *
 * Cores are linked with -nostdlib and may not call ESP-IDF or newlib.
 * This file supplies a small heap allocator, basic string/memory/ctype
 * helpers, a tiny printf formatter and a few standard runtime symbols.
 * Only functions actually referenced by a core survive --gc-sections.
 */
#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#define M_PI_2 1.57079632679489661923
#endif

#ifndef CORE_HEAP_SIZE
#define CORE_HEAP_SIZE (512u * 1024u)
#endif

/* Optional host log hook, installed by core_main.c. */
void (*core_stub_log)(int level, const char *msg) = 0;

/* ------------------------------------------------------------------ */
/* Heap allocator (first-fit, coalescing free list over a static heap) */
/* ------------------------------------------------------------------ */
typedef struct heap_block {
    uint32_t size;   /* payload size, low bit = used flag */
    uint32_t pad;
} heap_block_t;

#define HDR_SIZE 8u
#define HEAP_ALIGN 8u
#define USED_BIT 1u

static uint8_t g_heap[CORE_HEAP_SIZE] __attribute__((aligned(8)));
static int g_heap_ready = 0;

static void heap_init(void)
{
    heap_block_t *b = (heap_block_t *)g_heap;
    b->size = (uint32_t)(CORE_HEAP_SIZE - HDR_SIZE);
    b->pad = 0;
    g_heap_ready = 1;
}

static uint32_t blk_size(heap_block_t *b)
{
    return b->size & ~USED_BIT;
}

static int blk_used(heap_block_t *b)
{
    return (b->size & USED_BIT) != 0;
}

static void blk_set(heap_block_t *b, uint32_t size, int used)
{
    b->size = (size & ~USED_BIT) | (used ? USED_BIT : 0);
}

void *malloc(size_t want)
{
    if (!g_heap_ready) {
        heap_init();
    }
    if (want == 0) {
        want = 1;
    }
    if (want > 0x7FFFFFF0u) {
        return NULL;
    }
    uint32_t need = ((uint32_t)want + HEAP_ALIGN - 1u) & ~(HEAP_ALIGN - 1u);

    uint8_t *p = g_heap;
    uint8_t *end = g_heap + CORE_HEAP_SIZE;
    while (p + HDR_SIZE <= end) {
        heap_block_t *b = (heap_block_t *)p;
        uint32_t sz = blk_size(b);
        if (sz == 0) {
            break;
        }
        if (!blk_used(b) && sz >= need) {
            if (sz >= need + HDR_SIZE + HEAP_ALIGN) {
                heap_block_t *next = (heap_block_t *)(p + HDR_SIZE + need);
                blk_set(next, sz - need - HDR_SIZE, 0);
                blk_set(b, need, 1);
            } else {
                blk_set(b, sz, 1);
            }
            return p + HDR_SIZE;
        }
        p += HDR_SIZE + sz;
    }
    return NULL;
}

void free(void *ptr)
{
    if (ptr == NULL || !g_heap_ready) {
        return;
    }
    uint8_t *base = (uint8_t *)ptr - HDR_SIZE;
    if (base < g_heap || base >= g_heap + CORE_HEAP_SIZE) {
        return;
    }
    heap_block_t *b = (heap_block_t *)base;
    blk_set(b, blk_size(b), 0);

    /* Coalesce forward */
    uint8_t *nextp = (uint8_t *)b + HDR_SIZE + blk_size(b);
    if (nextp + HDR_SIZE <= g_heap + CORE_HEAP_SIZE) {
        heap_block_t *nb = (heap_block_t *)nextp;
        if (!blk_used(nb) && blk_size(nb) != 0) {
            blk_set(b, blk_size(b) + HDR_SIZE + blk_size(nb), 0);
        }
    }
    /* Coalesce backward */
    if (b != (heap_block_t *)g_heap) {
        uint8_t *p = g_heap;
        heap_block_t *prev = NULL;
        while (p < (uint8_t *)b) {
            prev = (heap_block_t *)p;
            uint32_t sz = blk_size(prev);
            if (sz == 0) {
                prev = NULL;
                break;
            }
            p += HDR_SIZE + sz;
        }
        if (prev != NULL && p == (uint8_t *)b && !blk_used(prev)) {
            blk_set(prev, blk_size(prev) + HDR_SIZE + blk_size(b), 0);
        }
    }
}

void *calloc(size_t n, size_t size)
{
    if (size != 0 && n > (size_t)-1 / size) {
        return NULL;
    }
    size_t total = n * size;
    void *p = malloc(total);
    if (p != NULL) {
        uint8_t *d = (uint8_t *)p;
        while (total--) {
            *d++ = 0;
        }
    }
    return p;
}

void *realloc(void *ptr, size_t size)
{
    if (ptr == NULL) {
        return malloc(size);
    }
    if (size == 0) {
        free(ptr);
        return NULL;
    }
    uint8_t *base = (uint8_t *)ptr - HDR_SIZE;
    heap_block_t *b = (heap_block_t *)base;
    uint32_t old = blk_size(b);
    if (size <= old) {
        return ptr;
    }
    void *np = malloc(size);
    if (np == NULL) {
        return NULL;
    }
    uint8_t *d = (uint8_t *)np;
    const uint8_t *s = (const uint8_t *)ptr;
    uint32_t n = old;
    while (n--) {
        *d++ = *s++;
    }
    free(ptr);
    return np;
}

/* ------------------------------------------------------------------ */
/* Memory and string helpers                                           */
/* ------------------------------------------------------------------ */
void *memset(void *dst, int c, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    while (n--) {
        *d++ = (uint8_t)c;
    }
    return dst;
}

void *memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) {
        *d++ = *s++;
    }
    return dst;
}

void *memmove(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if (d < s) {
        while (n--) {
            *d++ = *s++;
        }
    } else if (d > s) {
        d += n;
        s += n;
        while (n--) {
            *--d = *--s;
        }
    }
    return dst;
}

int memcmp(const void *a, const void *b, size_t n)
{
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    while (n--) {
        if (*pa != *pb) {
            return (int)*pa - (int)*pb;
        }
        pa++;
        pb++;
    }
    return 0;
}

void *memchr(const void *s, int c, size_t n)
{
    const uint8_t *p = (const uint8_t *)s;
    while (n--) {
        if (*p == (uint8_t)c) {
            return (void *)p;
        }
        p++;
    }
    return NULL;
}

void bzero(void *s, size_t n)
{
    memset(s, 0, n);
}

int bcmp(const void *a, const void *b, size_t n)
{
    return memcmp(a, b, n);
}

size_t strlen(const char *s)
{
    size_t n = 0;
    while (s[n] != '\0') {
        n++;
    }
    return n;
}

size_t strnlen(const char *s, size_t max)
{
    size_t n = 0;
    while (n < max && s[n] != '\0') {
        n++;
    }
    return n;
}

char *strcpy(char *dst, const char *src)
{
    char *d = dst;
    while ((*d++ = *src++) != '\0') {
    }
    return dst;
}

char *strncpy(char *dst, const char *src, size_t n)
{
    size_t i = 0;
    for (; i < n && src[i] != '\0'; i++) {
        dst[i] = src[i];
    }
    for (; i < n; i++) {
        dst[i] = '\0';
    }
    return dst;
}

char *strcat(char *dst, const char *src)
{
    char *d = dst + strlen(dst);
    while ((*d++ = *src++) != '\0') {
    }
    return dst;
}

char *strncat(char *dst, const char *src, size_t n)
{
    char *d = dst + strlen(dst);
    size_t i = 0;
    while (i < n && src[i] != '\0') {
        *d++ = src[i++];
    }
    *d = '\0';
    return dst;
}

int strcmp(const char *a, const char *b)
{
    while (*a != '\0' && *a == *b) {
        a++;
        b++;
    }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

int strncmp(const char *a, const char *b, size_t n)
{
    while (n-- && *a != '\0' && *a == *b) {
        a++;
        b++;
    }
    if ((intptr_t)n < 0) {
        return 0;
    }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

static int lower_ch(int c)
{
    if (c >= 'A' && c <= 'Z') {
        return c + ('a' - 'A');
    }
    return c;
}

int strcasecmp(const char *a, const char *b)
{
    while (*a != '\0' && lower_ch((unsigned char)*a) == lower_ch((unsigned char)*b)) {
        a++;
        b++;
    }
    return lower_ch((unsigned char)*a) - lower_ch((unsigned char)*b);
}

int strncasecmp(const char *a, const char *b, size_t n)
{
    while (n-- && *a != '\0' &&
           lower_ch((unsigned char)*a) == lower_ch((unsigned char)*b)) {
        a++;
        b++;
    }
    if ((intptr_t)n < 0) {
        return 0;
    }
    return lower_ch((unsigned char)*a) - lower_ch((unsigned char)*b);
}

char *strchr(const char *s, int c)
{
    char ch = (char)c;
    for (;;) {
        if (*s == ch) {
            return (char *)s;
        }
        if (*s == '\0') {
            return NULL;
        }
        s++;
    }
}

char *strrchr(const char *s, int c)
{
    char ch = (char)c;
    const char *last = NULL;
    for (;;) {
        if (*s == ch) {
            last = s;
        }
        if (*s == '\0') {
            break;
        }
        s++;
    }
    return (char *)last;
}

char *strstr(const char *haystack, const char *needle)
{
    if (*needle == '\0') {
        return (char *)haystack;
    }
    size_t nlen = strlen(needle);
    while (*haystack != '\0') {
        if (*haystack == *needle && strncmp(haystack, needle, nlen) == 0) {
            return (char *)haystack;
        }
        haystack++;
    }
    return NULL;
}

char *strdup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *p = (char *)malloc(n);
    if (p != NULL) {
        memcpy(p, s, n);
    }
    return p;
}

char *strndup(const char *s, size_t max)
{
    size_t n = strnlen(s, max);
    char *p = (char *)malloc(n + 1);
    if (p != NULL) {
        memcpy(p, s, n);
        p[n] = '\0';
    }
    return p;
}

/* ------------------------------------------------------------------ */
/* ctype                                                               */
/* ------------------------------------------------------------------ */
int isdigit(int c) { return c >= '0' && c <= '9'; }
int isxdigit(int c) { return isdigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
int isalpha(int c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
int isalnum(int c) { return isalpha(c) || isdigit(c); }
int isspace(int c) { return c == ' ' || (c >= '\t' && c <= '\r'); }
int isupper(int c) { return c >= 'A' && c <= 'Z'; }
int islower(int c) { return c >= 'a' && c <= 'z'; }
int isprint(int c) { return c >= 0x20 && c < 0x7F; }
int ispunct(int c) { return isprint(c) && !isalnum(c) && c != ' '; }
int iscntrl(int c) { return (c >= 0 && c < 0x20) || c == 0x7F; }
int tolower(int c) { return isupper(c) ? c + ('a' - 'A') : c; }
int toupper(int c) { return islower(c) ? c - ('a' - 'A') : c; }

/* ------------------------------------------------------------------ */
/* stdlib helpers                                                      */
/* ------------------------------------------------------------------ */
void abort(void)
{
    for (;;) {
    }
}

void exit(int status)
{
    (void)status;
    abort();
}

void _exit(int status)
{
    (void)status;
    abort();
}

void __assert_func(const char *file, int line, const char *func, const char *expr)
{
    (void)file;
    (void)line;
    (void)func;
    (void)expr;
    abort();
}

void __assert_fail(const char *expr, const char *file, unsigned line, const char *func)
{
    __assert_func(file, (int)line, func, expr);
}

int abs(int v) { return v < 0 ? -v : v; }
long labs(long v) { return v < 0 ? -v : v; }

static int digit_val(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'z') return c - 'a' + 10;
    if (c >= 'A' && c <= 'Z') return c - 'A' + 10;
    return -1;
}

long strtol(const char *s, char **end, int base)
{
    while (isspace((unsigned char)*s)) s++;
    int neg = 0;
    if (*s == '-' || *s == '+') {
        neg = (*s == '-');
        s++;
    }
    if (base == 0) {
        if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
            base = 16;
            s += 2;
        } else if (s[0] == '0') {
            base = 8;
        } else {
            base = 10;
        }
    } else if (base == 16 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s += 2;
    }
    unsigned long v = 0;
    int any = 0;
    while (*s != '\0') {
        int d = digit_val((unsigned char)*s);
        if (d < 0 || d >= base) break;
        v = v * (unsigned)base + (unsigned)d;
        any = 1;
        s++;
    }
    if (end != NULL) {
        *end = (char *)(any ? s : s);
    }
    return neg ? -(long)v : (long)v;
}

unsigned long strtoul(const char *s, char **end, int base)
{
    return (unsigned long)strtol(s, end, base);
}

int atoi(const char *s)
{
    return (int)strtol(s, NULL, 10);
}

long atol(const char *s)
{
    return strtol(s, NULL, 10);
}

static double pow10_int(int e)
{
    double v = 1.0;
    if (e >= 0) {
        while (e--) v *= 10.0;
    } else {
        while (e++) v /= 10.0;
    }
    return v;
}

double atof(const char *s)
{
    while (isspace((unsigned char)*s)) s++;
    int neg = 0;
    if (*s == '-' || *s == '+') {
        neg = (*s == '-');
        s++;
    }
    double v = 0.0;
    while (isdigit((unsigned char)*s)) {
        v = v * 10.0 + (double)(*s - '0');
        s++;
    }
    if (*s == '.') {
        s++;
        double scale = 0.1;
        while (isdigit((unsigned char)*s)) {
            v += (double)(*s - '0') * scale;
            scale *= 0.1;
            s++;
        }
    }
    if (*s == 'e' || *s == 'E') {
        s++;
        int eneg = 0;
        if (*s == '-' || *s == '+') {
            eneg = (*s == '-');
            s++;
        }
        int exp = 0;
        while (isdigit((unsigned char)*s)) {
            exp = exp * 10 + (*s - '0');
            s++;
        }
        v *= pow10_int(eneg ? -exp : exp);
    }
    return neg ? -v : v;
}

static unsigned long g_rand_state = 1;
int rand(void)
{
    g_rand_state = g_rand_state * 1103515245ul + 12345ul;
    return (int)((g_rand_state >> 16) & 0x7FFF);
}
void srand(unsigned seed) { g_rand_state = seed; }

void qsort(void *base, size_t nmemb, size_t size,
           int (*cmp)(const void *, const void *))
{
    uint8_t *a = (uint8_t *)base;
    /* Simple insertion sort: lists are small in cores. */
    for (size_t i = 1; i < nmemb; i++) {
        uint8_t tmp[128];
        if (size > sizeof(tmp)) {
            break;
        }
        memcpy(tmp, a + i * size, size);
        size_t j = i;
        while (j > 0 && cmp(a + (j - 1) * size, tmp) > 0) {
            memcpy(a + j * size, a + (j - 1) * size, size);
            j--;
        }
        memcpy(a + j * size, tmp, size);
    }
}

/* ------------------------------------------------------------------ */
/* printf family                                                       */
/* ------------------------------------------------------------------ */
typedef struct {
    char *buf;
    size_t cap;
    size_t len;
    int to_log;
} out_t;

static void out_char(out_t *o, char c)
{
    if (o->buf != NULL && o->len + 1 < o->cap) {
        o->buf[o->len] = c;
    }
    o->len++;
}

static void out_str(out_t *o, const char *s, size_t n)
{
    while (n--) {
        out_char(o, *s++);
    }
}

static void out_uint(out_t *o, unsigned long long v, int base, int upper,
                     int width, char pad, int neg)
{
    char tmp[32];
    int n = 0;
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    if (v == 0) {
        tmp[n++] = '0';
    }
    while (v != 0 && n < (int)sizeof(tmp)) {
        tmp[n++] = digits[v % (unsigned)base];
        v /= (unsigned)base;
    }
    int total = n + (neg ? 1 : 0);
    while (width > total) {
        out_char(o, pad);
        width--;
    }
    if (neg) {
        out_char(o, '-');
    }
    while (n > 0) {
        out_char(o, tmp[--n]);
    }
}

int vsnprintf(char *buf, size_t cap, const char *fmt, va_list ap)
{
    out_t o = { buf, cap, 0, 0 };
    while (fmt != NULL && *fmt != '\0') {
        if (*fmt != '%') {
            out_char(&o, *fmt++);
            continue;
        }
        fmt++;
        char pad = ' ';
        int width = 0;
        if (*fmt == '0') {
            pad = '0';
            fmt++;
        }
        if (*fmt == '-') {
            fmt++;
        }
        if (*fmt == '*') {
            width = va_arg(ap, int);
            fmt++;
        } else {
            while (isdigit((unsigned char)*fmt)) {
                width = width * 10 + (*fmt - '0');
                fmt++;
            }
        }
        int lcount = 0;
        if (*fmt == 'l') {
            lcount = 1;
            fmt++;
            if (*fmt == 'l') {
                lcount = 2;
                fmt++;
            }
        } else if (*fmt == 'z') {
            lcount = 1;
            fmt++;
        }
        char spec = *fmt;
        if (spec != '\0') {
            fmt++;
        }
        switch (spec) {
        case '%':
            out_char(&o, '%');
            break;
        case 'c': {
            char c = (char)va_arg(ap, int);
            out_char(&o, c);
            break;
        }
        case 's': {
            const char *s = va_arg(ap, const char *);
            if (s == NULL) s = "(null)";
            size_t n = strlen(s);
            out_str(&o, s, n);
            break;
        }
        case 'd':
        case 'i': {
            long long v;
            if (lcount >= 2) v = va_arg(ap, long long);
            else if (lcount == 1) v = va_arg(ap, long);
            else v = va_arg(ap, int);
            int neg = v < 0;
            unsigned long long uv = neg ? (unsigned long long)(-(v + 1)) + 1ull
                                        : (unsigned long long)v;
            out_uint(&o, uv, 10, 0, width, pad, neg);
            break;
        }
        case 'u':
        case 'x':
        case 'X':
        case 'o': {
            unsigned long long v;
            if (lcount >= 2) v = va_arg(ap, unsigned long long);
            else if (lcount == 1) v = va_arg(ap, unsigned long);
            else v = va_arg(ap, unsigned int);
            int base = (spec == 'o') ? 8 : ((spec == 'u') ? 10 : 16);
            out_uint(&o, v, base, spec == 'X', width, pad, 0);
            break;
        }
        case 'p': {
            void *p = va_arg(ap, void *);
            out_str(&o, "0x", 2);
            out_uint(&o, (unsigned long)(uintptr_t)p, 16, 0, 0, '0', 0);
            break;
        }
        case 'f':
        case 'g': {
            /* Avoid pulling soft-float helpers into every core: logs only. */
            (void)va_arg(ap, double);
            out_char(&o, '0');
            break;
        }
        default:
            out_char(&o, '%');
            out_char(&o, spec);
            break;
        }
    }
    if (buf != NULL && cap > 0) {
        size_t idx = o.len < cap ? o.len : cap - 1;
        buf[idx] = '\0';
    }
    return (int)o.len;
}

int snprintf(char *buf, size_t cap, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(buf, cap, fmt, ap);
    va_end(ap);
    return r;
}

int sprintf(char *buf, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(buf, (size_t)0x7FFFFFFF, fmt, ap);
    va_end(ap);
    return r;
}

int vsprintf(char *buf, const char *fmt, va_list ap)
{
    return vsnprintf(buf, (size_t)0x7FFFFFFF, fmt, ap);
}

static int do_printf(const char *fmt, va_list ap, int level)
{
    char tmp[256];
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    if (core_stub_log != NULL && n > 0) {
        core_stub_log(level, tmp);
    }
    return n;
}

int printf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = do_printf(fmt, ap, 2);
    va_end(ap);
    return n;
}

int fprintf(void *stream, const char *fmt, ...)
{
    (void)stream;
    va_list ap;
    va_start(ap, fmt);
    int n = do_printf(fmt, ap, 2);
    va_end(ap);
    return n;
}

int vprintf(const char *fmt, va_list ap)
{
    return do_printf(fmt, ap, 2);
}

int fflush(void *stream)
{
    (void)stream;
    return 0;
}

int puts(const char *s)
{
    if (s != NULL) {
        size_t n = strlen(s);
        char buf[256];
        size_t m = n < sizeof(buf) - 1 ? n : sizeof(buf) - 1;
        memcpy(buf, s, m);
        buf[m] = '\0';
        if (core_stub_log != NULL) {
            core_stub_log(2, buf);
        }
    }
    return 0;
}

int putchar(int c)
{
    return c;
}

int fputs(const char *s, void *stream)
{
    (void)stream;
    return puts(s);
}

int fputc(int c, void *stream)
{
    (void)stream;
    return c;
}

/* ------------------------------------------------------------------ */
/* FILE and math stubs                                                 */
/* ------------------------------------------------------------------ */
struct core_file { int unused; };
typedef struct core_file FILE;
FILE *stdin = NULL;
FILE *stdout = NULL;
FILE *stderr = NULL;
int errno = 0;

FILE *fopen(const char *path, const char *mode)
{
    (void)path;
    (void)mode;
    return NULL;
}
int fclose(FILE *stream) { (void)stream; return -1; }
size_t fread(void *ptr, size_t size, size_t nmemb, FILE *stream)
{
    (void)ptr; (void)size; (void)nmemb; (void)stream;
    return 0;
}
size_t fwrite(const void *ptr, size_t size, size_t nmemb, FILE *stream)
{
    (void)ptr; (void)size; (void)nmemb; (void)stream;
    return 0;
}
int fseek(FILE *stream, long offset, int whence)
{
    (void)stream; (void)offset; (void)whence;
    return -1;
}
long ftell(FILE *stream) { (void)stream; return -1; }
int feof(FILE *stream) { (void)stream; return 0; }
int ferror(FILE *stream) { (void)stream; return 0; }

double fabs(double x) { return x < 0.0 ? -x : x; }
float fabsf(float x) { return x < 0.0f ? -x : x; }
double floor(double x)
{
    long i = (long)x;
    if ((double)i > x) i--;
    return (double)i;
}
double ceil(double x)
{
    long i = (long)x;
    if ((double)i < x) i++;
    return (double)i;
}
double sqrt(double x)
{
    if (x <= 0.0) return 0.0;
    double g = x > 1.0 ? x : 1.0;
    for (int i = 0; i < 24; i++) {
        g = 0.5 * (g + x / g);
    }
    return g;
}
float sqrtf(float x)
{
    if (x <= 0.0f) return 0.0f;
    float g = x > 1.0f ? x : 1.0f;
    for (int i = 0; i < 16; i++) {
        g = 0.5f * (g + x / g);
    }
    return g;
}
double fmod(double x, double y)
{
    if (y == 0.0) return 0.0;
    long q = (long)(x / y);
    return x - (double)q * y;
}
double lround(double x)
{
    return (double)(x >= 0.0 ? (long)(x + 0.5) : (long)(x - 0.5));
}
double round(double x) { return lround(x); }
double sin(double x)
{
    while (x > M_PI) x -= 2.0 * M_PI;
    while (x < -M_PI) x += 2.0 * M_PI;
    double x2 = x * x;
    double term = x;
    double sum = x;
    for (int i = 1; i < 10; i++) {
        term *= -x2 / (double)((2 * i) * (2 * i + 1));
        sum += term;
    }
    return sum;
}
double cos(double x) { return sin(x + M_PI_2); }
double tan(double x) { return sin(x) / cos(x); }
double atan(double x)
{
    double sign = x < 0.0 ? -1.0 : 1.0;
    if (x < 0.0) x = -x;
    int inv = x > 1.0;
    if (inv) x = 1.0 / x;
    double sum = 0.0, term = x;
    double x2 = x * x;
    for (int i = 0; i < 20; i++) {
        double add = term / (double)(2 * i + 1);
        sum += ((i & 1) ? -add : add);
        term *= x2;
    }
    if (inv) sum = M_PI_2 - sum;
    return sign * sum;
}
double atan2(double y, double x)
{
    if (x > 0.0) return atan(y / x);
    if (x < 0.0) return atan(y / x) + (y >= 0.0 ? M_PI : -M_PI);
    return y > 0.0 ? M_PI_2 : (y < 0.0 ? -M_PI_2 : 0.0);
}
double exp(double x)
{
    double sum = 1.0, term = 1.0;
    for (int i = 1; i < 24; i++) {
        term *= x / (double)i;
        sum += term;
    }
    return sum;
}
double log(double x)
{
    if (x <= 0.0) return 0.0;
    double y = (x - 1.0) / (x + 1.0);
    double y2 = y * y;
    double term = y;
    double sum = 0.0;
    for (int i = 0; i < 30; i++) {
        sum += term / (double)(2 * i + 1);
        term *= y2;
    }
    return 2.0 * sum;
}
double log10(double x) { return log(x) / 2.302585092994046; }
double pow(double x, double y)
{
    if (y == (double)(long)y) {
        long n = (long)y;
        double r = 1.0;
        int neg = n < 0;
        if (neg) n = -n;
        while (n > 0) {
            if (n & 1) r *= x;
            x *= x;
            n >>= 1;
        }
        return neg ? 1.0 / r : r;
    }
    return exp(y * log(x));
}
int isnan(double x) { return x != x; }
int isinf(double x) { return x == (1.0 / 0.0) || x == (-1.0 / 0.0); }
