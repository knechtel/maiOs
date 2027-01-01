#ifndef MAIOS_LINUX_OBJECT_H
#define MAIOS_LINUX_OBJECT_H

#include <stdint.h>

/* FIFOs, timerfd, signalfd e inotify.
 *
 * Os descritores deles ficam na tabela de linux_socket.c (campo object), que já
 * cuida de dup, fork, FD_CLOEXEC, SCM_RIGHTS e de dormir até haver algo a fazer.
 * Aqui nenhuma função dorme: -EAGAIN diz que a operação precisa esperar.
 *
 * Um handle é um inteiro positivo de até 8 bits: uma abertura de FIFO, um timer,
 * um conjunto de sinais ou uma instância do inotify. */

typedef struct {
    uint64_t device, inode;
    uint32_t mode, uid, gid;
} linux_object_stat_t;

void linux_object_reset(void);
void linux_object_release(unsigned int handle);
uint32_t linux_object_poll(unsigned int handle); /* bits de poll */
int64_t linux_object_read(unsigned int handle, uint64_t buffer, uint64_t count);
/* whole: escreve tudo ou nada (até PIPE_BUF). */
int64_t linux_object_write(unsigned int handle, uint64_t buffer, uint64_t count, int whole);
int linux_object_available(unsigned int handle); /* FIONREAD, ou -errno */
unsigned int linux_object_access(unsigned int handle); /* O_RDONLY, O_WRONLY ou O_RDWR */
void linux_object_stat(unsigned int handle, linux_object_stat_t *stat);
const char *linux_object_name(unsigned int handle); /* "anon_inode:..."; 0 para um FIFO */

/* Abre uma ponta do FIFO (access: O_ACCMODE); devolve o handle ou -errno. */
int64_t linux_fifo_open(const linux_object_stat_t *file, unsigned int access, int nonblock);
/* A outra ponta já foi aberta alguma vez desde linux_fifo_open? */
int linux_fifo_has_partner(unsigned int handle);
/* O inode foi apagado: quem o tem aberto continua, mas o número pode ser
 * reaproveitado por outro FIFO. */
void linux_fifo_forget(uint64_t device, uint64_t inode);

/* ---- inotify: chamado por linux_fs.c ------------------------------------- */

#define IN_ACCESS 0x001u
#define IN_MODIFY 0x002u
#define IN_ATTRIB 0x004u
#define IN_CLOSE_WRITE 0x008u
#define IN_CLOSE_NOWRITE 0x010u
#define IN_OPEN 0x020u
#define IN_MOVED_FROM 0x040u
#define IN_MOVED_TO 0x080u
#define IN_CREATE 0x100u
#define IN_DELETE 0x200u
#define IN_DELETE_SELF 0x400u
#define IN_MOVE_SELF 0x800u
#define IN_ISDIR 0x40000000u

/* key identifica o inode vigiado (0: nenhum). name é o nome dentro do diretório
 * vigiado, ou 0 se o evento é do próprio inode. removed: o nome já foi apagado e
 * o arquivo continua aberto (IN_EXCL_UNLINK). */
void linux_inotify_event(uint64_t key, uint32_t mask, uint32_t cookie, const char *name, int removed);
/* O inode deixou de existir: IN_DELETE_SELF, e as vigias dele acabam. */
void linux_inotify_deleted(uint64_t key);

/* timerfd_*, signalfd*, inotify_*. */
int64_t linux_object_syscall(uint64_t number, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4);

#endif
