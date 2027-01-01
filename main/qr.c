#include "qr.h"

#include <string.h>

#define QR_SIZE QR_V2_MODULES
#define QR_DATA_CODEWORDS 34
#define QR_ECC_CODEWORDS 10
#define QR_TOTAL_CODEWORDS (QR_DATA_CODEWORDS + QR_ECC_CODEWORDS)
#define QR_CAPACITY_BITS (QR_DATA_CODEWORDS * 8)

static uint8_t gf_mul(uint8_t x, uint8_t y)
{
    uint8_t res = 0;
    for (int i = 0; i < 8; i++) {
        if (y & 1) {
            res ^= x;
        }
        uint8_t hi = (uint8_t)(x & 0x80);
        x = (uint8_t)(x << 1);
        if (hi) {
            x ^= 0x1D;
        }
        y >>= 1;
    }
    return res;
}

static void rs_generator(uint8_t gen[QR_ECC_CODEWORDS])
{
    uint8_t poly[QR_ECC_CODEWORDS + 1] = {0};
    poly[0] = 1;
    int degree = 0;
    for (int i = 0; i < QR_ECC_CODEWORDS; i++) {
        uint8_t root = 1;
        for (int p = 0; p < i; p++) {
            root = gf_mul(root, 2);
        }
        uint8_t next[QR_ECC_CODEWORDS + 1] = {0};
        for (int j = 0; j <= degree; j++) {
            next[j] ^= poly[j];
            next[j + 1] ^= gf_mul(poly[j], root);
        }
        memcpy(poly, next, sizeof(poly));
        degree++;
    }
    /* Exclude the leading monic coefficient. */
    for (int i = 0; i < QR_ECC_CODEWORDS; i++) {
        gen[i] = poly[i + 1];
    }
}

static void rs_encode(const uint8_t data[QR_DATA_CODEWORDS],
                      uint8_t ecc[QR_ECC_CODEWORDS])
{
    uint8_t gen[QR_ECC_CODEWORDS];
    rs_generator(gen);
    uint8_t work[QR_TOTAL_CODEWORDS];
    memset(work, 0, sizeof(work));
    memcpy(work, data, QR_DATA_CODEWORDS);
    for (int i = 0; i < QR_DATA_CODEWORDS; i++) {
        uint8_t factor = work[i];
        if (factor == 0) {
            continue;
        }
        for (int j = 0; j < QR_ECC_CODEWORDS; j++) {
            work[i + 1 + j] ^= gf_mul(gen[j], factor);
        }
    }
    memcpy(ecc, &work[QR_DATA_CODEWORDS], QR_ECC_CODEWORDS);
}

typedef struct {
    uint8_t dark[QR_SIZE][QR_SIZE];
    uint8_t func[QR_SIZE][QR_SIZE];
} qr_matrix_t;

static void set_func(qr_matrix_t *q, int x, int y, bool dark)
{
    if (x < 0 || y < 0 || x >= QR_SIZE || y >= QR_SIZE) {
        return;
    }
    q->func[y][x] = 1;
    q->dark[y][x] = dark ? 1 : 0;
}

static void draw_finder(qr_matrix_t *q, int ox, int oy)
{
    for (int dy = -1; dy <= 7; dy++) {
        for (int dx = -1; dx <= 7; dx++) {
            int x = ox + dx;
            int y = oy + dy;
            if (x < 0 || y < 0 || x >= QR_SIZE || y >= QR_SIZE) {
                continue;
            }
            bool in = dx >= 0 && dx <= 6 && dy >= 0 && dy <= 6;
            bool dark = in &&
                        (dx == 0 || dx == 6 || dy == 0 || dy == 6 ||
                         (dx >= 2 && dx <= 4 && dy >= 2 && dy <= 4));
            set_func(q, x, y, dark);
        }
    }
}

static void draw_alignment(qr_matrix_t *q, int cx, int cy)
{
    for (int dy = -2; dy <= 2; dy++) {
        for (int dx = -2; dx <= 2; dx++) {
            bool dark = (dx == -2 || dx == 2 || dy == -2 || dy == 2 ||
                         (dx == 0 && dy == 0));
            set_func(q, cx + dx, cy + dy, dark);
        }
    }
}

static void draw_format_bits(qr_matrix_t *q, int mask)
{
    /* Error correction level L has format bits 01. */
    int data = (1 << 3) | mask;
    int rem = data;
    for (int i = 0; i < 10; i++) {
        rem = (rem << 1) ^ ((rem >> 9) * 0x537);
    }
    int bits = ((data << 10) | rem) ^ 0x5412;

    for (int i = 0; i <= 5; i++) {
        set_func(q, 8, i, (bits >> i) & 1);
    }
    set_func(q, 8, 7, (bits >> 6) & 1);
    set_func(q, 8, 8, (bits >> 7) & 1);
    set_func(q, 7, 8, (bits >> 8) & 1);
    for (int i = 9; i < 15; i++) {
        set_func(q, 14 - i, 8, (bits >> i) & 1);
    }
    for (int i = 0; i < 8; i++) {
        set_func(q, QR_SIZE - 1 - i, 8, (bits >> i) & 1);
    }
    for (int i = 8; i < 15; i++) {
        set_func(q, 8, QR_SIZE - 15 + i, (bits >> i) & 1);
    }
    set_func(q, 8, QR_SIZE - 8, true);
}

static void draw_function_patterns(qr_matrix_t *q, int mask)
{
    draw_finder(q, 0, 0);
    draw_finder(q, QR_SIZE - 7, 0);
    draw_finder(q, 0, QR_SIZE - 7);
    for (int i = 8; i <= QR_SIZE - 9; i++) {
        set_func(q, 6, i, (i & 1) == 0);
        set_func(q, i, 6, (i & 1) == 0);
    }
    draw_alignment(q, QR_SIZE - 7, QR_SIZE - 7);
    draw_format_bits(q, mask);
}

static bool mask_bit(int mask, int x, int y)
{
    switch (mask) {
    case 0:
    default:
        return ((x + y) & 1) == 0;
    case 1:
        return (y & 1) == 0;
    case 2:
        return (x % 3) == 0;
    case 3:
        return ((x + y) % 3) == 0;
    case 4:
        return ((x / 3 + y / 2) & 1) == 0;
    case 5:
        return (x * y % 2 + x * y % 3) == 0;
    case 6:
        return ((x * y % 2 + x * y % 3) & 1) == 0;
    case 7:
        return (((x + y) % 2 + x * y % 3) & 1) == 0;
    }
}

static void put_bits(uint8_t *out, int *bitpos, uint32_t value, int nbits)
{
    for (int i = nbits - 1; i >= 0; i--) {
        int pos = *bitpos;
        if ((value >> i) & 1) {
            out[pos >> 3] |= (uint8_t)(1u << (7 - (pos & 7)));
        }
        (*bitpos)++;
    }
}

bool qr_encode_v2l(const char *text, uint8_t modules[QR_V2_MODULES][QR_V2_MODULES])
{
    if (text == NULL || modules == NULL) {
        return false;
    }
    size_t len = strlen(text);
    if (len > 32) {
        return false;
    }

    uint8_t data[QR_DATA_CODEWORDS];
    memset(data, 0, sizeof(data));
    int bitpos = 0;
    put_bits(data, &bitpos, 0x4, 4);       /* byte mode */
    put_bits(data, &bitpos, (uint32_t)len, 8);
    for (size_t i = 0; i < len; i++) {
        put_bits(data, &bitpos, (uint8_t)text[i], 8);
    }
    int term = QR_CAPACITY_BITS - bitpos;
    if (term > 4) {
        term = 4;
    }
    put_bits(data, &bitpos, 0, term);
    while (bitpos & 7) {
        put_bits(data, &bitpos, 0, 1);
    }
    uint8_t pad = 0xEC;
    while (bitpos < QR_CAPACITY_BITS) {
        put_bits(data, &bitpos, pad, 8);
        pad = (uint8_t)(pad == 0xEC ? 0x11 : 0xEC);
    }

    uint8_t all[QR_TOTAL_CODEWORDS];
    memcpy(all, data, QR_DATA_CODEWORDS);
    rs_encode(data, &all[QR_DATA_CODEWORDS]);

    const int mask = 0;
    qr_matrix_t q;
    memset(&q, 0, sizeof(q));
    draw_function_patterns(&q, mask);

    int bitidx = 0;
    const int total_bits = QR_TOTAL_CODEWORDS * 8;
    for (int right = QR_SIZE - 1; right >= 1; right -= 2) {
        if (right == 6) {
            right = 5;
        }
        for (int vert = 0; vert < QR_SIZE; vert++) {
            bool upward = ((right + 1) & 2) == 0;
            for (int j = 0; j < 2; j++) {
                int x = right - j;
                int y = upward ? QR_SIZE - 1 - vert : vert;
                if (q.func[y][x]) {
                    continue;
                }
                bool dark = false;
                if (bitidx < total_bits) {
                    dark = ((all[bitidx >> 3] >> (7 - (bitidx & 7))) & 1) != 0;
                    bitidx++;
                }
                if (mask_bit(mask, x, y)) {
                    dark = !dark;
                }
                q.dark[y][x] = dark ? 1 : 0;
            }
        }
    }

    for (int y = 0; y < QR_SIZE; y++) {
        for (int x = 0; x < QR_SIZE; x++) {
            modules[y][x] = q.dark[y][x];
        }
    }
    return true;
}
