#ifndef MAIOS_EXT4_INODE_H
#define MAIOS_EXT4_INODE_H

#include <stddef.h>
#include <stdint.h>

/* Operações por número de inode, usadas pela camada Linux (linux_fs.c), que
 * resolve ela mesma os caminhos. Não dependem do diretório atual do ext4. As que
 * recebem um diretório tratam `name` como um nome simples, sem seguir links.
 *
 * As que devolvem int "0 ou -errno" usam os números do Linux; as outras devolvem
 * 1 em caso de sucesso e 0 em caso de erro. */

#define EXT4_ROOT_INODE 2u

typedef struct {
    uint32_t inode, size, sectors, uid, gid; /* sectors: de 512 bytes */
    uint32_t atime, mtime, ctime;
    uint16_t mode, links;
} ext4_info_t;

#define EXT4_SET_MODE 1u
#define EXT4_SET_UID 2u
#define EXT4_SET_GID 4u
#define EXT4_SET_ATIME 8u
#define EXT4_SET_MTIME 16u

/* Hora atual em segundos (nunca 0: ctime 0 marca os arquivos antigos). */
uint32_t ext4_time(void);

/* 1 achou, 0 não existe, -1 erro de leitura. */
int ext4_lookup(uint32_t directory, const char *name, uint32_t *inode, uint16_t *mode);
/* Arquivos gravados antes de o maiOS guardar permissões (ctime 0) têm modo
 * 0644; os que começam com ELF ou "#!" aparecem como executáveis. */
int ext4_inode_info(uint32_t inode, ext4_info_t *info);
/* Muda os campos de info escolhidos em which (EXT4_SET_*) e atualiza o ctime. */
int ext4_inode_set(uint32_t inode, unsigned int which, const ext4_info_t *info);
/* Destino de um link; devolve o comprimento. */
int ext4_inode_target(uint32_t inode, char *target, size_t capacity);

/* Como ext4_read_start/ext4_write_begin, sem procurar o nome. */
int ext4_inode_read_start(uint32_t inode, uint32_t *size);
int ext4_inode_write_begin(uint32_t inode);
/* ext4_write_finish com o mtime da última escrita do programa. */
int ext4_write_finish_time(uint32_t size, uint32_t time);

/* Próxima entrada (inclusive "." e "..") a partir de *position, que é um
 * deslocamento em bytes e continua válido se outras entradas forem apagadas.
 * type é o do ext4: 1 arquivo, 2 diretório, 5 FIFO, 7 link. 1, 0 no fim ou -1. */
int ext4_next_entry(uint32_t directory, uint32_t *position, char name[256],
                    uint32_t *inode, uint8_t *type);

/* 0 ou -errno. */
int ext4_create_at(uint32_t directory, const char *name, uint16_t mode, uint32_t *inode);
int ext4_mkdir_at(uint32_t directory, const char *name, uint16_t mode);
int ext4_fifo_at(uint32_t directory, const char *name, uint16_t mode);
int ext4_symlink_at(uint32_t directory, const char *name, const char *target);
int ext4_link_at(uint32_t inode, uint32_t directory, const char *name);
int ext4_remove_at(uint32_t directory, const char *name, int want_directory);
int ext4_rename_at(uint32_t old_directory, const char *old_name,
                   uint32_t new_directory, const char *new_name);

/* Atributos de um arquivo já gravado, pelo caminho (segue links). */
int ext4_set_attributes(const char *path, uint16_t mode, uint32_t uid, uint32_t gid, uint32_t mtime);

#endif
