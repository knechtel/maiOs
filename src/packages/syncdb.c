/* Repository databases (core.db, extra.db): gzip inflate and tar walk, just
 * enough to learn which package provides each virtual name. The inflater is
 * the canonical-Huffman decoder from RFC 1951, writing into a 32 KiB window
 * and handing each byte to the tar reader, so the 37 MB of extra.db never
 * sit in memory at once. */
#include <stddef.h>
#include <stdint.h>
#include "syncdb.h"

extern void maios_busy_pump(void);

#define MAXBITS 15
#define MAXLCODES 286
#define MAXDCODES 30
#define FIXLCODES 288
#define WINDOW_SIZE 32768u
#define DESC_CAPACITY 65536u

typedef struct {
    int16_t count[MAXBITS + 1];
    int16_t symbol[FIXLCODES];
} huffman_t;

typedef struct {
    /* tar */
    uint8_t header[512];
    uint32_t header_used;
    uint64_t data_left, padding_left;
    int collecting, finished;
    char desc[DESC_CAPACITY];
    uint32_t desc_used;
    /* index */
    char *index;
    size_t capacity, used;
    int overflow;
} tar_state_t;

typedef struct {
    const uint8_t *input;
    size_t length, position;
    uint32_t bit_buffer;
    int bit_count;
    uint8_t window[WINDOW_SIZE];
    uint64_t output;
    tar_state_t *tar;
} inflate_state_t;

static inflate_state_t inflater;
static tar_state_t tar;

/* ---- index ---- */

static void index_append(tar_state_t *state, const char *text, size_t length)
{
    if (state->used + length > state->capacity) { state->overflow = 1; return; }
    for (size_t i = 0; i < length; ++i) state->index[state->used++] = text[i];
}

static size_t line_length(const char *text, size_t left)
{
    size_t n = 0;
    while (n < left && text[n] != '\n') ++n;
    return n;
}

static int line_is(const char *line, size_t length, const char *word)
{
    size_t i = 0;
    while (i < length && word[i] && line[i] == word[i]) ++i;
    return i == length && !word[i];
}

/* desc files are "%FIELD%\nvalue\nvalue\n\n%FIELD%...". */
static void parse_desc(tar_state_t *state)
{
    const char *text = state->desc;
    size_t size = state->desc_used, position = 0;
    const char *name = 0;
    size_t name_length = 0;
    const char *provides = 0;
    while (position < size) {
        size_t length = line_length(text + position, size - position);
        const char *line = text + position;
        position += length + 1;
        if (line_is(line, length, "%NAME%") && position < size) {
            name = text + position;
            name_length = line_length(name, size - position);
            position += name_length + 1;
        } else if (line_is(line, length, "%PROVIDES%")) {
            provides = text + position;
        }
    }
    if (!name || !name_length || !provides) return;
    position = (size_t)(provides - text);
    while (position < size) {
        const char *line = text + position;
        size_t length = line_length(line, size - position);
        position += length + 1;
        if (!length) break;
        size_t virtual_length = 0;
        while (virtual_length < length && line[virtual_length] != '=' &&
               line[virtual_length] != '<' && line[virtual_length] != '>' &&
               line[virtual_length] != ' ') ++virtual_length;
        if (!virtual_length) continue;
        index_append(state, line, virtual_length);
        index_append(state, " ", 1);
        index_append(state, name, name_length);
        index_append(state, "\n", 1);
    }
}

/* ---- tar ---- */

static uint64_t octal_field(const uint8_t *field, size_t length)
{
    uint64_t value = 0;
    for (size_t i = 0; i < length && field[i]; ++i) {
        if (field[i] == ' ') continue;
        if (field[i] < '0' || field[i] > '7') break;
        value = value * 8u + (uint64_t)(field[i] - '0');
    }
    return value;
}

static int name_ends_with_desc(const uint8_t *header)
{
    size_t length = 0;
    while (length < 100 && header[length]) ++length;
    return length >= 5 && header[length - 5] == '/' && header[length - 4] == 'd' &&
           header[length - 3] == 'e' && header[length - 2] == 's' && header[length - 1] == 'c';
}

static void tar_byte(tar_state_t *state, uint8_t byte)
{
    if (state->finished) return;
    if (state->data_left) {
        if (state->collecting && state->desc_used < DESC_CAPACITY)
            state->desc[state->desc_used++] = (char)byte;
        if (--state->data_left == 0 && state->collecting) {
            parse_desc(state);
            state->collecting = 0;
        }
        return;
    }
    if (state->padding_left) { --state->padding_left; return; }
    state->header[state->header_used++] = byte;
    if (state->header_used < sizeof(state->header)) return;
    state->header_used = 0;
    int empty = 1;
    for (size_t i = 0; i < sizeof(state->header) && empty; ++i)
        if (state->header[i]) empty = 0;
    if (empty) { state->finished = 1; return; }
    uint64_t size = octal_field(state->header + 124, 12);
    uint8_t type = state->header[156];
    state->data_left = size;
    state->padding_left = (512u - (size % 512u)) % 512u;
    state->collecting = (type == '0' || type == 0) && size <= DESC_CAPACITY &&
                        name_ends_with_desc(state->header);
    state->desc_used = 0;
    if (!size) state->collecting = 0;
}

/* ---- inflate ---- */

static int need_bits(inflate_state_t *s, int count, uint32_t *value)
{
    uint32_t buffer = s->bit_buffer;
    while (s->bit_count < count) {
        if (s->position >= s->length) return 0;
        buffer |= (uint32_t)s->input[s->position++] << s->bit_count;
        s->bit_count += 8;
    }
    s->bit_buffer = buffer >> count;
    s->bit_count -= count;
    *value = buffer & ((1u << count) - 1u);
    return 1;
}

static void emit(inflate_state_t *s, uint8_t byte)
{
    s->window[s->output & (WINDOW_SIZE - 1u)] = byte;
    ++s->output;
    if ((s->output & 0xFFFFFu) == 0) maios_busy_pump(); /* every MiB */
    tar_byte(s->tar, byte);
}

static int decode(inflate_state_t *s, const huffman_t *h)
{
    int code = 0, first = 0, index = 0;
    for (int length = 1; length <= MAXBITS; ++length) {
        uint32_t bit;
        if (!need_bits(s, 1, &bit)) return -1;
        code |= (int)bit;
        int count = h->count[length];
        if (code - count < first) return h->symbol[index + (code - first)];
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    return -1;
}

static int construct(huffman_t *h, const int16_t *length, int n)
{
    int16_t offsets[MAXBITS + 1];
    for (int len = 0; len <= MAXBITS; ++len) h->count[len] = 0;
    for (int symbol = 0; symbol < n; ++symbol) h->count[length[symbol]]++;
    if (h->count[0] == n) return 0;
    int left = 1;
    for (int len = 1; len <= MAXBITS; ++len) {
        left <<= 1;
        left -= h->count[len];
        if (left < 0) return left;
    }
    offsets[1] = 0;
    for (int len = 1; len < MAXBITS; ++len) offsets[len + 1] = (int16_t)(offsets[len] + h->count[len]);
    for (int symbol = 0; symbol < n; ++symbol)
        if (length[symbol]) h->symbol[offsets[length[symbol]]++] = (int16_t)symbol;
    return left;
}

static int codes(inflate_state_t *s, const huffman_t *lengths, const huffman_t *distances)
{
    static const uint16_t length_base[29] = {
        3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
        35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static const uint8_t length_extra[29] = {
        0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
        3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static const uint16_t distance_base[30] = {
        1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
        257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145,
        8193, 12289, 16385, 24577};
    static const uint8_t distance_extra[30] = {
        0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
        7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    for (;;) {
        int symbol = decode(s, lengths);
        if (symbol < 0) return 0;
        if (symbol < 256) { emit(s, (uint8_t)symbol); continue; }
        if (symbol == 256) return 1;
        symbol -= 257;
        if (symbol >= 29) return 0;
        uint32_t extra;
        if (!need_bits(s, length_extra[symbol], &extra)) return 0;
        uint32_t length = length_base[symbol] + extra;
        symbol = decode(s, distances);
        if (symbol < 0 || symbol >= 30) return 0;
        if (!need_bits(s, distance_extra[symbol], &extra)) return 0;
        uint32_t distance = distance_base[symbol] + extra;
        if (distance > s->output || distance > WINDOW_SIZE) return 0;
        while (length--)
            emit(s, s->window[(s->output - distance) & (WINDOW_SIZE - 1u)]);
    }
}

static int fixed_block(inflate_state_t *s)
{
    static huffman_t lengths, distances;
    static int built;
    if (!built) {
        int16_t length[FIXLCODES];
        int symbol = 0;
        for (; symbol < 144; ++symbol) length[symbol] = 8;
        for (; symbol < 256; ++symbol) length[symbol] = 9;
        for (; symbol < 280; ++symbol) length[symbol] = 7;
        for (; symbol < FIXLCODES; ++symbol) length[symbol] = 8;
        construct(&lengths, length, FIXLCODES);
        for (symbol = 0; symbol < MAXDCODES; ++symbol) length[symbol] = 5;
        construct(&distances, length, MAXDCODES);
        built = 1;
    }
    return codes(s, &lengths, &distances);
}

static int dynamic_block(inflate_state_t *s)
{
    static const uint8_t order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    static huffman_t lengths, distances;
    int16_t length[MAXLCODES + MAXDCODES];
    uint32_t nlen, ndist, ncode, value;
    if (!need_bits(s, 5, &nlen) || !need_bits(s, 5, &ndist) || !need_bits(s, 4, &ncode)) return 0;
    nlen += 257; ndist += 1; ncode += 4;
    if (nlen > MAXLCODES || ndist > MAXDCODES) return 0;
    uint32_t index;
    for (index = 0; index < ncode; ++index) {
        if (!need_bits(s, 3, &value)) return 0;
        length[order[index]] = (int16_t)value;
    }
    for (; index < 19; ++index) length[order[index]] = 0;
    if (construct(&lengths, length, 19) != 0) return 0;
    index = 0;
    while (index < nlen + ndist) {
        int symbol = decode(s, &lengths);
        if (symbol < 0) return 0;
        if (symbol < 16) { length[index++] = (int16_t)symbol; continue; }
        int16_t repeated = 0;
        uint32_t times;
        if (symbol == 16) {
            if (!index) return 0;
            repeated = length[index - 1];
            if (!need_bits(s, 2, &times)) return 0;
            times += 3;
        } else if (symbol == 17) {
            if (!need_bits(s, 3, &times)) return 0;
            times += 3;
        } else {
            if (!need_bits(s, 7, &times)) return 0;
            times += 11;
        }
        if (index + times > nlen + ndist) return 0;
        while (times--) length[index++] = repeated;
    }
    if (length[256] == 0) return 0;
    int err = construct(&lengths, length, (int)nlen);
    if (err < 0 || (err > 0 && (int)nlen - lengths.count[0] != 1)) return 0;
    err = construct(&distances, length + nlen, (int)ndist);
    if (err < 0 || (err > 0 && (int)ndist - distances.count[0] != 1)) return 0;
    return codes(s, &lengths, &distances);
}

static int stored_block(inflate_state_t *s)
{
    s->bit_buffer = 0;
    s->bit_count = 0;
    if (s->position + 4 > s->length) return 0;
    uint32_t length = s->input[s->position] | ((uint32_t)s->input[s->position + 1] << 8);
    uint32_t check = s->input[s->position + 2] | ((uint32_t)s->input[s->position + 3] << 8);
    s->position += 4;
    if (length != (~check & 0xFFFFu) || s->position + length > s->length) return 0;
    while (length--) emit(s, s->input[s->position++]);
    return 1;
}

static int inflate_all(inflate_state_t *s)
{
    uint32_t last = 0, type;
    while (!last) {
        if (!need_bits(s, 1, &last) || !need_bits(s, 2, &type)) return 0;
        int ok = type == 0 ? stored_block(s) : type == 1 ? fixed_block(s) :
                 type == 2 ? dynamic_block(s) : 0;
        if (!ok) return 0;
        if (s->tar->finished) return 1; /* the tar end marker is enough */
    }
    return 1;
}

static int skip_gzip_header(inflate_state_t *s)
{
    const uint8_t *in = s->input;
    if (s->length < 18 || in[0] != 0x1f || in[1] != 0x8b || in[2] != 8) return 0;
    uint8_t flags = in[3];
    size_t position = 10;
    if (flags & 4) {
        if (position + 2 > s->length) return 0;
        position += 2u + (in[position] | ((size_t)in[position + 1] << 8));
    }
    if (flags & 8) { while (position < s->length && in[position]) ++position; ++position; }
    if (flags & 16) { while (position < s->length && in[position]) ++position; ++position; }
    if (flags & 2) position += 2;
    if (position >= s->length) return 0;
    s->position = position;
    return 1;
}

long syncdb_provides_index(const uint8_t *archive, size_t length,
                           char *index, size_t capacity)
{
    inflate_state_t *s = &inflater;
    s->input = archive;
    s->length = length;
    s->position = 0;
    s->bit_buffer = 0;
    s->bit_count = 0;
    s->output = 0;
    s->tar = &tar;
    tar.header_used = 0;
    tar.data_left = tar.padding_left = 0;
    tar.collecting = tar.finished = 0;
    tar.desc_used = 0;
    tar.index = index;
    tar.capacity = capacity;
    tar.used = 0;
    tar.overflow = 0;
    if (!skip_gzip_header(s) || !inflate_all(s) || tar.overflow) return -1;
    return (long)tar.used;
}
