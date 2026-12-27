#ifndef MAIOS_ARCHREPO_H
#define MAIOS_ARCHREPO_H

typedef void (*archrepo_log_fn)(const char *text);

enum {
    ARCHREPO_ERROR_NONE = 0,
    ARCHREPO_ERROR_PACKAGE_NAME,
    ARCHREPO_ERROR_PACKAGE_DATABASE,
    ARCHREPO_ERROR_METADATA,
    ARCHREPO_ERROR_DEPENDENCY,
    ARCHREPO_ERROR_CACHE,
    ARCHREPO_ERROR_DOWNLOAD
};

#include <stddef.h>
#include <stdint.h>

typedef struct {
    char name[64];
    char local_version[96];
    char remote_version[112];
    uint32_t download_size;
} archrepo_update_t;

typedef void (*archrepo_result_fn)(const char *repository, const char *name,
                                   const char *version, const char *description, void *context);

/* Resolve um pacote e as dependências que faltam, baixa tudo e põe na transação
 * (transaction.h), sem instalar nada. archrepo_begin vem antes do primeiro. */
void archrepo_begin(void);
int archrepo_prepare(const char *package_name, archrepo_log_fn log);
int archrepo_last_error(void);
/* Compares every installed Arch package with core/extra; returns how many are
 * out of date (the first `capacity` are stored), or -1. log names each check. */
int archrepo_check_updates(archrepo_update_t *updates, size_t capacity, archrepo_log_fn log);
/* O mesmo para pacotes já instalados; os que dependem de outro da lista vêm depois. */
int archrepo_prepare_upgrades(const archrepo_update_t *updates, size_t count, archrepo_log_fn log);
/* pacman -Si: prints the repository record; 1 found, 0 absent, -1 error. */
int archrepo_info(const char *name, archrepo_log_fn write);
/* pacman -Ss: calls result for each match; returns the number of matches or -1. */
int archrepo_search(const char *term, archrepo_result_fn result, void *context);

#endif
