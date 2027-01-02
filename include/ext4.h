#ifndef MAIOS_EXT4_H
#define MAIOS_EXT4_H

#include <stddef.h>
#include <stdint.h>

/* Nomes de até 255 bytes, como no ext4 em disco (eram 63: o gem install rails
 * tem migrações com nomes de 71). */
#define EXT4_NAME_MAX 255u

typedef struct {
    char name[EXT4_NAME_MAX + 1];
    uint8_t directory;
} ext4_entry_t;

int ext4_mount(void);
/* Avisado de cada inode gravado: o cache de arquivos do Linux (linux_fs.c) dura
 * enquanto o kernel também escreve no disco. */
void ext4_set_inode_changed(void (*changed)(uint32_t inode));
/* Totals and free counts of blocks (in units of 1 KiB, whatever the disk uses) and inodes. */
void ext4_space(uint64_t *blocks, uint64_t *free_blocks, uint64_t *inodes, uint64_t *free_inodes);
/* 0 ou por que a montagem falhou: 1 a 3 disco, 4 não é ext4, 5 e 7 geometria, 6
 * recurso não suportado, 8 descritores de grupo, 9 posição dos metadados, 10 e 11
 * journal (inválido ou não suportado), 12 precisa do e2fsck, 13 superbloco. */
int ext4_mount_last_error(void);
/* Cache de blocos com escrita adiada: blocos escritos, gravações (e quantas
 * por falta de lugar) e pedidos de escrita mandados ao disco. */
void ext4_cache_stats(uint64_t *block_writes, uint64_t *flushes, uint64_t *room_flushes,
                      uint64_t *write_requests);
/* Journal: 1 ligado, 0 disco sem journal, -1 parado por uma falha (o disco só
 * aceita leitura até ser montado de novo). */
typedef struct {
    int state;
    uint32_t replayed; /* transações recuperadas ao montar */
    uint64_t commits, blocks;
} ext4_journal_stats_t;
void ext4_journal_stats(ext4_journal_stats_t *stats);
void ext4_journal_service(void);
/* Grava tudo e deixa o disco como desmontado. */
int ext4_shutdown(void);
int ext4_list(ext4_entry_t *entries, size_t capacity);
void ext4_capture_background_directory(void);
void ext4_use_background_directory(void);
void ext4_release_background_directory(void);
void ext4_capture_job_directory(void);
void ext4_use_job_directory(void);
void ext4_release_job_directory(void);
/* Inside a read/write stream: if another task waits for the fs lock, lets it
 * run, keeping the stream. Only at a point between two ext4 calls. */
void ext4_yield(void);
int ext4_chdir(const char *path);
int ext4_pwd(char *buffer, size_t capacity);
int ext4_resolve_path(const char *path, char *resolved, size_t capacity,
                      int allow_missing_leaf);
int ext4_inode_number(const char *path, uint32_t *inode);
int ext4_inode_size(uint32_t inode, uint32_t *size);
int ext4_readlink(const char *path, char *target, size_t capacity);
/* Returns 0 when absent, 1 for a file, 2 for a directory, or 3 for a symlink. */
/* Look up a name in the current directory: found (1), absent (0), error (-1). */
int ext4_entry_exists(const char *name);
int ext4_entry_type(const char *name);
/* Leitura e escrita vão em unidades de 1 KiB (index conta unidades), qualquer que
 * seja o tamanho do bloco do disco (1, 2 ou 4 KiB). */
int ext4_read_start(const char *name, uint32_t *size);
int ext4_read_block(uint32_t index, uint8_t *data);
void ext4_read_end(void);
int ext4_write_begin(const char *name);
int ext4_write_block(uint32_t index, const uint8_t *data, size_t size);
int ext4_write_finish(uint32_t size);
int ext4_write(const char *name, const uint8_t *data, size_t size);
/* Grava o cache de blocos (com journal, confirma a transação) e manda o disco tornar tudo durável (FLUSH). Só este
 * retorno garante que os dados sobrevivem a uma queda: ext4_write_finish()
 * apenas os entrega ao dispositivo.
 * Com seen_errors (valor inicial: ext4_write_errors()), devolve 0 também se uma
 * gravação adiada falhou desde a última chamada, e atualiza o contador: cada
 * falha é relatada uma vez a cada interessado. Com 0, só conta esta gravação. */
int ext4_sync(uint32_t *seen_errors);
uint32_t ext4_write_errors(void);
int ext4_write_private(const char *name, const uint8_t *data, size_t size);
int ext4_mkdir(const char *name);
int ext4_symlink(const char *target, const char *name);
int ext4_link(const char *existing_path, const char *new_path);
int ext4_unlink(const char *name);
int ext4_rename(const char *old_name, const char *new_name);
int ext4_rmdir(const char *name);
int ext4_delete(const char *name);

#endif
