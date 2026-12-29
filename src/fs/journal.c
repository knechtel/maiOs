#include "journal.h"
#include "crc32c.h"
#include "virtio_blk.h"

#define LOG_BLOCK_MAX 4096u
#define LOG_SUPER_SIZE 1024u /* em qualquer tamanho de bloco */
#define LOG_MAGIC 0xc03b3998u
#define LOG_DESCRIPTOR 1u
#define LOG_COMMIT 2u
#define LOG_SUPER_V2 4u
#define LOG_REVOKE 5u
#define LOG_FEATURE_REVOKE 1u
#define LOG_FEATURE_64BIT 2u
#define LOG_FEATURE_CSUM_V3 0x10u /* o Linux liga ao montar um ext4 com metadata_csum */
#define LOG_CRC32C 4u
#define TAG_ESCAPED 1u /* o bloco começava com LOG_MAGIC, trocado por zero */
#define TAG_SAME_UUID 2u
#define TAG_LAST 8u
#define HEADER_SIZE 12u
#define UUID_SIZE 16u

#define TXN_MAX 4096u
#define TXN_BYTES (8u * 1024u * 1024u) /* 2048 blocos de 4 KiB */
#define TXN_HASH 8192u
#define NONE 0xffffu
#define REVOKE_SLOTS (1u << 18)

typedef struct { uint32_t block, sequence; } revoke_t;

static uint32_t log_map[JOURNAL_MAX_BLOCKS];
static uint8_t log_super[LOG_SUPER_SIZE];
static uint32_t log_block = 1024; /* tamanho do bloco, o mesmo do ext4 */
static uint32_t tag_size, tags_per_block, log_seed;
static uint8_t log_64bit, log_csum;
static uint32_t log_length, log_first, log_head, log_sequence, fs_limit;
static uint8_t opened, aborted, quiet;
static const journal_host_t *owner;

/* Transação aberta. A recuperação, antes de haver uma, usa a mesma memória
 * para a tabela de blocos revogados. */
static union {
    uint8_t blocks[TXN_BYTES];
    revoke_t revoked[REVOKE_SLOTS];
} pool;
static uint32_t txn_block[TXN_MAX];
static uint16_t txn_next[TXN_MAX], txn_hash[TXN_HASH], txn_free;
static uint32_t txn_used, txn_count, txn_capacity;

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static void put32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)(value >> 24); p[1] = (uint8_t)(value >> 16);
    p[2] = (uint8_t)(value >> 8); p[3] = (uint8_t)value;
}
static void copy_block(uint8_t *to, const uint8_t *from)
{
    for (uint32_t i = 0; i < log_block; ++i) to[i] = from[i];
}
static uint8_t *txn_data(uint32_t slot) { return pool.blocks + slot * log_block; }
static uint32_t disk_sector(uint32_t block) { return block * (log_block / 512u); }
static uint32_t disk_units(uint32_t count) { return count * (log_block / 1024u); }

/* Checksums v3. Descritores e revogações o levam nos 4 últimos bytes, o commit
 * no cabeçalho dele, e cada bloco de dados na sua entrada do descritor. */
static uint32_t field_sum(uint32_t seed, const uint8_t *data, uint32_t size, uint32_t field)
{
    static const uint8_t blank[4];
    uint32_t crc = crc32c(crc32c(seed, data, field), blank, 4);
    return crc32c(crc, data + field + 4u, size - field - 4u);
}
static uint32_t data_sum(uint32_t sequence, const uint8_t *data)
{
    uint8_t number[4];
    put32(number, sequence);
    return crc32c(crc32c(log_seed, number, 4), data, log_block);
}
static void block_sum_set(uint8_t *block, uint32_t field)
{
    if (log_csum) put32(block + field, field_sum(log_seed, block, log_block, field));
}
static int block_sum_ok(const uint8_t *block, uint32_t field)
{
    return !log_csum || get32(block + field) == field_sum(log_seed, block, log_block, field);
}
#define COMMIT_SUM 16u
#define TAIL_SUM (log_block - 4u)
#define SUPER_SUM 252u
static void header(uint8_t *block, uint32_t type, uint32_t sequence)
{
    for (uint32_t i = 0; i < log_block; ++i) block[i] = 0;
    put32(block, LOG_MAGIC); put32(block + 4, type); put32(block + 8, sequence);
}

/* ---- Escrita com blocos contíguos juntados num pedido ----------------- */

static uint8_t run[VIRTIO_BLK_MAX_READ_BLOCKS * 1024u];
static uint32_t run_first, run_count;

static int run_end(void)
{
    uint32_t count = run_count;
    run_count = 0;
    return !count || virtio_blk_write_blocks(disk_sector(run_first), disk_units(count), run);
}
static int run_add(uint32_t block, const uint8_t *data)
{
    if (run_count && (block != run_first + run_count || disk_units(run_count) == VIRTIO_BLK_MAX_READ_BLOCKS) &&
        !run_end()) return 0;
    if (!run_count) run_first = block;
    copy_block(run + run_count++ * log_block, data);
    return 1;
}

static uint32_t log_after(uint32_t position)
{
    return position + 1u >= log_length ? log_first : position + 1u;
}
static int log_append(const uint8_t *data)
{
    uint32_t block = log_map[log_head];
    log_head = log_after(log_head);
    return run_add(block, data);
}
static int log_read(uint32_t position, uint8_t *data)
{
    return virtio_blk_read_blocks(disk_sector(log_map[position]), disk_units(1), data);
}
static int super_write(uint32_t start, uint32_t sequence)
{
    put32(log_super + 24, sequence);
    put32(log_super + 28, start);
    if (log_csum) put32(log_super + SUPER_SUM, field_sum(~0u, log_super, LOG_SUPER_SIZE, SUPER_SUM));
    return virtio_blk_write_block(disk_sector(log_map[0]), log_super);
}

/* ---- Transação aberta -------------------------------------------------- */

static uint32_t hash_slot(uint32_t block) { return (block * 2654435761u) >> 19; }

static void txn_clear(void)
{
    for (uint32_t i = 0; i < TXN_HASH; ++i) txn_hash[i] = NONE;
    txn_used = txn_count = 0;
    txn_free = NONE;
}

uint32_t *journal_map(void) { return log_map; }
uint32_t journal_count(void) { return txn_count; }
uint32_t journal_capacity(void) { return txn_capacity; }
int journal_quiet(void) { return quiet; }
int journal_aborted(void) { return aborted; }

void journal_reset(void)
{
    opened = aborted = 0;
    quiet = 1;
    run_count = 0;
    txn_clear();
}

const uint8_t *journal_find(uint32_t block)
{
    for (uint16_t i = txn_hash[hash_slot(block)]; i != NONE; i = txn_next[i])
        if (txn_block[i] == block) return txn_data(i);
    return 0;
}

int journal_write(uint32_t block, const uint8_t *data)
{
    if (!opened || aborted) return 0;
    uint8_t *known = (uint8_t *)(uintptr_t)journal_find(block);
    if (known) { copy_block(known, data); return 1; }
    if (txn_count >= txn_capacity) {
        /* O ext4 confirma muito antes disso. Confirmar aqui gravaria meia
         * operação; parar de gravar deixa o disco na última transação. */
        aborted = 1;
        return 0;
    }
    uint16_t slot = txn_free;
    if (slot != NONE) txn_free = txn_next[slot];
    else slot = (uint16_t)txn_used++;
    uint32_t hash = hash_slot(block);
    txn_block[slot] = block;
    txn_next[slot] = txn_hash[hash];
    txn_hash[hash] = slot;
    ++txn_count;
    copy_block(txn_data(slot), data);
    return 1;
}

void journal_forget(uint32_t block)
{
    if (!opened || aborted) return;
    for (uint16_t *link = &txn_hash[hash_slot(block)]; *link != NONE; link = &txn_next[*link]) {
        uint16_t slot = *link;
        if (txn_block[slot] != block) continue;
        *link = txn_next[slot];
        txn_next[slot] = txn_free;
        txn_free = slot;
        --txn_count;
        return;
    }
}

/* Índices da transação em ordem de bloco (heapsort: até 4096 entradas). */
static uint16_t order[TXN_MAX];
static void sift(uint32_t root, uint32_t count)
{
    for (;;) {
        uint32_t child = root * 2u + 1u;
        if (child >= count) return;
        if (child + 1u < count && txn_block[order[child + 1u]] > txn_block[order[child]]) ++child;
        if (txn_block[order[root]] >= txn_block[order[child]]) return;
        uint16_t swap = order[root]; order[root] = order[child]; order[child] = swap;
        root = child;
    }
}
static void sort_transaction(void)
{
    uint32_t count = 0;
    for (uint32_t hash = 0; hash < TXN_HASH; ++hash)
        for (uint16_t i = txn_hash[hash]; i != NONE; i = txn_next[i]) order[count++] = i;
    for (uint32_t i = count / 2u; i--;) sift(i, count);
    for (uint32_t end = count; end > 1u;) {
        --end;
        uint16_t swap = order[0]; order[0] = order[end]; order[end] = swap;
        sift(0, end);
    }
}

static int log_transaction(void)
{
    static uint8_t block[LOG_BLOCK_MAX], escaped[LOG_BLOCK_MAX];
    for (uint32_t done = 0; done < txn_count;) {
        uint32_t count = txn_count - done;
        if (count > tags_per_block) count = tags_per_block;
        header(block, LOG_DESCRIPTOR, log_sequence);
        uint8_t *tag = block + HEADER_SIZE;
        for (uint32_t i = 0; i < count; ++i) {
            uint16_t slot = order[done + i];
            const uint8_t *data = txn_data(slot);
            uint32_t flags = (i ? TAG_SAME_UUID : 0) | (i + 1u == count ? TAG_LAST : 0);
            if (get32(data) == LOG_MAGIC) {
                flags |= TAG_ESCAPED;
                copy_block(escaped, data);
                put32(escaped, 0);
                data = escaped;
            }
            put32(tag, txn_block[slot]);
            put32(tag + 4, flags); /* no v3, 32 bits; senão, 16 sem uso e 16 de flags */
            if (log_csum) put32(tag + 12, data_sum(log_sequence, data));
            tag += tag_size; /* a parte alta do número (64bit) é sempre zero */
            if (i) continue;
            for (uint32_t k = 0; k < UUID_SIZE; ++k) tag[k] = log_super[48 + k];
            tag += UUID_SIZE;
        }
        block_sum_set(block, TAIL_SUM);
        if (!log_append(block)) return 0;
        for (uint32_t i = 0; i < count; ++i) {
            const uint8_t *data = txn_data(order[done + i]);
            if (get32(data) == LOG_MAGIC) {
                copy_block(escaped, data);
                put32(escaped, 0);
                data = escaped;
            }
            if (!log_append(data)) return 0;
        }
        done += count;
    }
    return run_end();
}

/* A ordem que importa, com os FLUSHes como barreiras:
 *   1. log da transação N (e, antes, os dados dela e o checkpoint da N-1);
 *   2. bloco de commit de N, e o início do log passa a ser N;
 *   3. checkpoint de N, que só fica durável no passo 1 da N+1.
 * Se o passo 2 ficar pela metade, a recuperação começa em N-1: refazê-la não
 * muda nada, e cada transação ocupa no máximo meio log, então ela ainda está
 * lá. Um bloco liberado em N só é reaproveitado depois do commit, quando o log
 * já começa numa transação que não o contém; por isso não há revogações.
 * A marca "precisa de recuperação" do superbloco fica durável antes de o log
 * ter início e só sai depois de ele ficar vazio: o e2fsck -p recusa o resto. */
static int commit_transaction(void)
{
    static uint8_t block[LOG_BLOCK_MAX];
    uint32_t start = log_head;
    sort_transaction();
    if (quiet && !owner->set_recovery(1)) return 0;
    if (!log_transaction() || !virtio_blk_flush()) return 0;
    header(block, LOG_COMMIT, log_sequence);
    block_sum_set(block, COMMIT_SUM);
    if (!log_append(block) || !run_end()) return 0;
    if (!super_write(start, log_sequence)) return 0;
    if (!virtio_blk_flush()) return 0;
    quiet = 0;
    ++log_sequence;
    for (uint32_t i = 0; i < txn_count; ++i)
        if (!run_add(txn_block[order[i]], txn_data(order[i]))) return 0;
    if (!run_end()) return 0;
    for (uint32_t i = 0; i < txn_count; ++i)
        owner->written(txn_block[order[i]], txn_data(order[i]));
    txn_clear();
    return 1;
}

int journal_commit(void)
{
    if (!opened || aborted) return 0;
    if (!txn_count) return 1;
    if (commit_transaction()) return 1;
    run_count = 0;
    aborted = 1;
    return 0;
}

int journal_quiesce(void)
{
    if (!opened || aborted || txn_count) return 0;
    if (quiet) return 1;
    if (!virtio_blk_flush() || !super_write(0, log_sequence) || !virtio_blk_flush() ||
        !owner->set_recovery(0) || !virtio_blk_flush()) {
        aborted = 1;
        return 0;
    }
    quiet = 1;
    return 1;
}

/* ---- Recuperação ------------------------------------------------------- */

static int revoke_add(uint32_t block, uint32_t sequence, uint32_t *used)
{
    if (!block) return 1;
    uint32_t slot = (block * 2654435761u) >> 14;
    while (pool.revoked[slot].block && pool.revoked[slot].block != block)
        slot = (slot + 1u) % REVOKE_SLOTS;
    if (!pool.revoked[slot].block && ++*used > REVOKE_SLOTS / 2u) return 0;
    pool.revoked[slot] = (revoke_t){ block, sequence }; /* a mais nova: a leitura é em ordem */
    return 1;
}
/* Revogado nesta transação ou numa depois: a cópia do log não vale mais. */
static int is_revoked(uint32_t block, uint32_t sequence)
{
    uint32_t slot = (block * 2654435761u) >> 14;
    for (; pool.revoked[slot].block; slot = (slot + 1u) % REVOKE_SLOTS)
        if (pool.revoked[slot].block == block)
            return (int32_t)(pool.revoked[slot].sequence - sequence) >= 0;
    return 0;
}

enum { PASS_SCAN, PASS_REVOKE, PASS_REPLAY };

/* Percorre o log a partir do início gravado. PASS_SCAN acha *end, a primeira
 * transação sem commit; os outros passos param nela. */
static int recovery_pass(int pass, uint32_t *end, uint32_t *used)
{
    static uint8_t block[LOG_BLOCK_MAX], data[LOG_BLOCK_MAX];
    uint32_t position = get32(log_super + 28), sequence = get32(log_super + 24);
    uint32_t left = log_length; /* o log não passa duas vezes pelo mesmo bloco */
    if (position < log_first || position >= log_length) return 0;
    if (pass == PASS_SCAN) *end = sequence;
    while (left) {
        if (pass != PASS_SCAN && sequence == *end) return 1;
        if (!log_read(position, block)) return 0;
        if (get32(block) != LOG_MAGIC || get32(block + 8) != sequence) break;
        uint32_t type = get32(block + 4);
        /* Um checksum errado é o fim do log, como uma transação sem commit. */
        if (!block_sum_ok(block, type == LOG_COMMIT ? COMMIT_SUM : TAIL_SUM)) break;
        position = log_after(position); --left;
        if (type == LOG_COMMIT) {
            ++sequence;
            if (pass == PASS_SCAN) *end = sequence;
        } else if (type == LOG_REVOKE) {
            uint32_t bytes = get32(block + 12);
            if (pass != PASS_REVOKE) continue;
            uint32_t entry = log_64bit ? 8u : 4u; /* a parte baixa vem por último */
            if (bytes > log_block) return 0;
            for (uint32_t at = 16; at + entry <= bytes; at += entry)
                if (!revoke_add(get32(block + at + entry - 4u), sequence, used)) return 0;
        } else if (type == LOG_DESCRIPTOR) {
            uint32_t flags = 0, limit = log_block - (log_csum ? 4u : 0);
            for (uint32_t at = HEADER_SIZE; !(flags & TAG_LAST) && at + tag_size <= limit;) {
                uint32_t target = get32(block + at), sum = log_csum ? get32(block + at + 12) : 0;
                flags = get32(block + at + 4) & 0xffffu;
                at += tag_size + (flags & TAG_SAME_UUID ? 0 : UUID_SIZE);
                if (!left) return pass == PASS_SCAN;
                uint32_t source = position;
                position = log_after(position); --left;
                if (pass != PASS_REPLAY || is_revoked(target, sequence)) continue;
                if (target >= fs_limit || !log_read(source, data)) return 0;
                if (log_csum && data_sum(sequence, data) != sum) return 0;
                if (flags & TAG_ESCAPED) put32(data, LOG_MAGIC);
                if (!virtio_blk_write_blocks(disk_sector(target), disk_units(1), data)) return 0;
            }
        } else break;
    }
    return pass == PASS_SCAN || sequence == *end;
}

int journal_open(uint32_t length, uint32_t fs_blocks, uint32_t block_bytes,
                 const journal_host_t *host, uint32_t *replayed)
{
    journal_reset();
    *replayed = 0;
    owner = host;
    fs_limit = fs_blocks;
    log_block = block_bytes;
    if (!length || length > JOURNAL_MAX_BLOCKS ||
        !virtio_blk_read_block(disk_sector(log_map[0]), log_super)) return 0;
    log_length = get32(log_super + 16);
    log_first = get32(log_super + 20);
    if (get32(log_super) != LOG_MAGIC || get32(log_super + 4) != LOG_SUPER_V2 ||
        get32(log_super + 12) != log_block || log_length > length || !log_first ||
        log_first >= log_length || log_length - log_first < 256u) return 0;
    uint32_t features = get32(log_super + 40);
    if (features & ~(LOG_FEATURE_REVOKE | LOG_FEATURE_64BIT | LOG_FEATURE_CSUM_V3)) return -1;
    log_64bit = (features & LOG_FEATURE_64BIT) != 0;
    log_csum = (features & LOG_FEATURE_CSUM_V3) != 0;
    if (log_csum && (log_super[80] != LOG_CRC32C ||
        get32(log_super + SUPER_SUM) != field_sum(~0u, log_super, LOG_SUPER_SIZE, SUPER_SUM))) return 0;
    log_seed = crc32c(~0u, log_super + 48, UUID_SIZE);
    tag_size = log_csum ? 16u : log_64bit ? 12u : 8u;
    tags_per_block = (log_block - HEADER_SIZE - UUID_SIZE - (log_csum ? 4u : 0)) / tag_size;
    log_sequence = get32(log_super + 24);
    log_head = log_first;
    if (get32(log_super + 28)) {
        uint32_t end = 0, used = 0;
        for (uint32_t i = 0; i < REVOKE_SLOTS; ++i) pool.revoked[i] = (revoke_t){ 0, 0 };
        for (int pass = PASS_SCAN; pass <= PASS_REPLAY; ++pass)
            if (!recovery_pass(pass, &end, &used)) return 0;
        *replayed = end - log_sequence;
        /* Pula um número: o log pode ter o começo de uma transação `end`. */
        log_sequence = end + 1u;
        if (!virtio_blk_flush() || !super_write(0, log_sequence) || !virtio_blk_flush()) return 0;
    }
    uint32_t half = (log_length - log_first) / 2u;
    txn_capacity = half - half / tags_per_block - 3u;
    if (txn_capacity > TXN_MAX) txn_capacity = TXN_MAX;
    if (txn_capacity > TXN_BYTES / log_block) txn_capacity = TXN_BYTES / log_block;
    opened = 1;
    return 1;
}
