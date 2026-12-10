#ifndef MAIOS_FSLOCK_H
#define MAIOS_FSLOCK_H

/* Lock do sistema de arquivos.
 *
 * Protege o estado de linux_fs, ext4 e virtio-blk (tabelas de arquivos,
 * cache de blocos, diretório atual, o pedido em voo no disco). Existe para
 * que a espera pelo disco possa soltar o kernel lock: enquanto uma tarefa
 * espera o dispositivo, as outras CPUs seguem rodando o resto do kernel, e
 * quem quiser mexer em arquivos espera por este lock.
 *
 * É um mutex recursivo cujo dono é a tarefa (não a CPU), adquirido sempre
 * com o kernel lock em mãos. Quem o encontra ocupado dorme (ou, numa seção
 * crítica, gira sem o kernel lock) até o dono soltar; assim a ordem é
 * sempre "fs lock, depois kernel lock" e não há impasse entre os dois.
 *
 * As funções públicas de ext4, linux_fs e linux_elf (execve) o pegam
 * sozinhas; código que faz várias chamadas ext4 em sequência e depende de
 * estado compartilhado entre elas pode envolvê-las num par enter/leave. */

#define FS_LOCK_NO_OWNER 0xFFFFFFFFu

void fs_lock_enter(void);
void fs_lock_leave(void);
/* Solta o lock por completo se a tarefa atual for a dona (rede de segurança
 * contra um enter sem leave). */
void fs_lock_release_all(void);
/* Função chamada quando o lock vai ser solto por completo, ainda com ele em
 * mãos: o ext4 grava ali os blocos que adiou (cache com escrita adiada). */
void fs_lock_set_flush(int (*flush)(void));
/* Se outra tarefa espera o lock, entrega-o a ela e o retoma na mesma
 * profundidade (quem chama não pode ter operação de disco pela metade). */
void fs_lock_pass(void);
int fs_lock_waiters(void);
/* Tarefa dona do lock ou FS_LOCK_NO_OWNER. */
unsigned int fs_lock_owner(void);

#endif
