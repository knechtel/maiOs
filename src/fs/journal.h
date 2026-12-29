#ifndef MAIOS_JOURNAL_H
#define MAIOS_JOURNAL_H

#include <stdint.h>

/* Journal do ext4 no formato JBD2 do Linux: o Linux e o e2fsck recuperam o que
 * o maiOS deixou e vice-versa. Só guarda metadados (modo "ordered"): o ext4
 * grava os dados no lugar definitivo antes de confirmar a transação.
 *
 * Há uma transação aberta por vez, em memória. journal_commit() a grava no log,
 * a confirma e em seguida escreve os blocos no lugar (checkpoint), então o log
 * tem no máximo as duas últimas transações. Quem chama segura o fs lock. */

#define JOURNAL_MAX_BLOCKS 131072u /* o maior que o mke2fs cria até 128 GiB */

typedef struct {
    /* Grava no superbloco do ext4, no lugar, a marca "precisa de recuperação". */
    int (*set_recovery)(int needed);
    /* Um bloco confirmado chegou ao lugar definitivo. */
    void (*written)(uint32_t block, const uint8_t *data);
} journal_host_t;

/* Abre o journal cujos blocos estão em journal_map() e refaz as transações
 * confirmadas que não chegaram ao lugar. 1, 0 (erro de disco ou log inválido)
 * ou -1 (recurso não suportado: só o e2fsck resolve). */
uint32_t *journal_map(void);
int journal_open(uint32_t length, uint32_t fs_blocks, uint32_t block_bytes,
                 const journal_host_t *host, uint32_t *replayed);
void journal_reset(void); /* esquece tudo, sem gravar */

/* Cópia do bloco na transação aberta, ou 0. */
const uint8_t *journal_find(uint32_t block);
int journal_write(uint32_t block, const uint8_t *data);
void journal_forget(uint32_t block); /* o bloco foi liberado */
uint32_t journal_count(void);
uint32_t journal_capacity(void);

/* Durável ao voltar 1. Uma falha desliga a escrita até a próxima montagem. */
int journal_commit(void);
/* Sem transação aberta: esvazia o log no disco, que fica como desmontado. */
int journal_quiesce(void);
int journal_quiet(void);
int journal_aborted(void);

#endif
