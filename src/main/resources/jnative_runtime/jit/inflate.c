/* Unpacks what the build deflated (RFC 1950, 1951), for programs whose LLVM comes without zlib. */

typedef struct {
    const unsigned char *at, *end;
    uint64_t bits;
    int left;
} Bits;

/* Codes of up to 9 bits are found at once, longer ones by counting. */
typedef struct {
    uint16_t quick[512], count[16], symbols[288];
} Codes;

static void fill_bits(Bits *b) {
    while (b->left <= 56 && b->at < b->end) {
        b->bits |= (uint64_t)*b->at++ << b->left;
        b->left += 8;
    }
}

static unsigned take_bits(Bits *b, int n) {
    unsigned value = (unsigned)(b->bits & ((1ull << n) - 1));
    b->bits >>= n;
    b->left -= n;
    return value;
}

static bool set_codes(Codes *c, const unsigned char *lengths, int n) {
    uint16_t next[16], place[16] = {0};
    int left = 1;
    memset(c, 0, sizeof *c);
    for (int i = 0; i < n; i++) c->count[lengths[i]]++;
    c->count[0] = 0;
    next[0] = 0;
    for (int bits = 1; bits < 16; bits++) {
        left = 2 * left - c->count[bits];
        if (left < 0) return false;
        next[bits] = (uint16_t)((next[bits - 1] + c->count[bits - 1]) << 1);
        place[bits] = place[bits - 1] + c->count[bits - 1];
    }
    for (int i = 0; i < n; i++) {
        int bits = lengths[i];
        if (!bits) continue;
        c->symbols[place[bits]++] = (uint16_t)i;
        unsigned code = next[bits]++, turned = 0;
        for (int k = 0; k < bits; k++) turned |= (code >> k & 1) << (bits - 1 - k);
        for (unsigned at = turned; bits <= 9 && at < 512; at += 1u << bits) c->quick[at] = (uint16_t)(bits << 9 | i);
    }
    return true;
}

static int read_symbol(Bits *b, const Codes *c) {
    unsigned quick = c->quick[b->bits & 511];
    if (quick) {
        take_bits(b, quick >> 9);
        return quick & 511;
    }
    int code = 0, first = 0, index = 0;
    for (int bits = 1; bits < 16; bits++) {
        code |= (int)(b->bits >> (bits - 1) & 1);
        int count = c->count[bits];
        if (code - count < first) {
            take_bits(b, bits);
            return c->symbols[index + code - first];
        }
        index += count;
        first = (first + count) << 1;
        code <<= 1;
    }
    return -1;
}

static bool read_codes(Bits *b, Codes *symbols, Codes *distances) {
    static const unsigned char order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    unsigned char lengths[320] = {0};
    fill_bits(b);
    int n = take_bits(b, 5) + 257, m = take_bits(b, 5) + 1, k = take_bits(b, 4) + 4;
    for (int i = 0; i < k; i++) {
        fill_bits(b);
        lengths[order[i]] = (unsigned char)take_bits(b, 3);
    }
    if (n > 286 || m > 30 || !set_codes(symbols, lengths, 19)) return false;
    memset(lengths, 0, sizeof lengths);
    for (int i = 0; i < n + m;) {
        fill_bits(b);
        int s = read_symbol(b, symbols);
        if (s < 0 || b->left < 0) return false;
        if (s < 16) {
            lengths[i++] = (unsigned char)s;
            continue;
        }
        if (s == 16 && i == 0) return false;
        int value = s == 16 ? lengths[i - 1] : 0;
        int times = s == 16 ? 3 + take_bits(b, 2) : s == 17 ? 3 + take_bits(b, 3) : 11 + take_bits(b, 7);
        if (i + times > n + m) return false;
        while (times-- > 0) lengths[i++] = (unsigned char)value;
    }
    return set_codes(symbols, lengths, n) && set_codes(distances, lengths + n, m);
}

/* False unless exactly "size" bytes come out. */
static bool unpack(unsigned char *out, size_t size, const unsigned char *in, size_t in_size) {
    static const uint16_t length_base[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static const unsigned char length_more[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static const uint16_t distance_base[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145,
                                               8193, 12289, 16385, 24577};
    Bits b = {in + 2, in + in_size, 0, 0};
    Codes symbols, distances;
    size_t at = 0;
    if (in_size < 6 || (in[0] & 15) != 8 || (in[0] << 8 | in[1]) % 31 || (in[1] & 32)) return false;
    for (bool last = false; !last;) {
        fill_bits(&b);
        last = take_bits(&b, 1);
        int kind = take_bits(&b, 2);
        if (kind == 0) {
            take_bits(&b, b.left & 7);
            unsigned n = take_bits(&b, 16), check = take_bits(&b, 16);
            b.at -= b.left / 8;
            b.bits = 0;
            if (b.left < 0 || n != (check ^ 0xffff) || n > (size_t)(b.end - b.at) || n > size - at) return false;
            b.left = 0;
            memcpy(out + at, b.at, n);
            b.at += n;
            at += n;
            continue;
        }
        if (kind == 3) return false;
        if (kind == 1) {
            unsigned char lengths[288];
            for (int i = 0; i < 288; i++) lengths[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
            set_codes(&symbols, lengths, 288);
            memset(lengths, 5, 30);
            set_codes(&distances, lengths, 30);
        } else if (!read_codes(&b, &symbols, &distances)) {
            return false;
        }
        for (;;) {
            fill_bits(&b);
            int s = read_symbol(&b, &symbols);
            if (s < 0 || b.left < 0) return false;
            if (s < 256) {
                if (at == size) return false;
                out[at++] = (unsigned char)s;
                continue;
            }
            if (s == 256) break;
            if (s > 285) return false;
            size_t n = length_base[s - 257] + take_bits(&b, length_more[s - 257]);
            int d = read_symbol(&b, &distances);
            if (d < 0 || d > 29) return false;
            size_t back = distance_base[d] + (size_t)take_bits(&b, d < 4 ? 0 : d / 2 - 1);
            if (b.left < 0 || back > at || n > size - at) return false;
            if (back >= n) memcpy(out + at, out + at - back, n);
            else for (size_t i = 0; i < n; i++) out[at + i] = out[at + i - back];
            at += n;
        }
    }
    return at == size;
}
