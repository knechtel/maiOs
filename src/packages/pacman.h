#ifndef MAIOS_PACMAN_H
#define MAIOS_PACMAN_H

typedef void (*pacman_write_fn)(const char *text);
int pacman_list_installed(pacman_write_fn write, int quiet, const char *wanted);
int pacman_install_local(const char *archive_name);
int pacman_register_arch(const char *name, const char *version);
int pacman_package_installed(const char *name);
int pacman_last_database_error(void);
int pacman_remove(const char *package_name);

#include <stddef.h>

#define PACMAN_PACKAGE_LIMIT 256

typedef struct {
    char name[64];
    char version[96];
} pacman_package_t;

/* 1 = installed (version copied), 0 = absent, -1 = error. */
int pacman_installed_version(const char *name, char *version, size_t capacity);
/* Installed packages that came from Arch archives; returns the total count. */
int pacman_arch_packages(pacman_package_t *packages, size_t capacity);
/* Drops the database record only (the files stay): 1 removed, 0 absent, -1 error. */
int pacman_unregister(const char *package_name);
/* <0, 0, >0 like libalpm's vercmp for "[epoch:]version[-release]". */
int pacman_vercmp(const char *left, const char *right);
/* Chama visit para cada arquivo de um pacote Arch instalado, sem a barra inicial
 * (diretórios terminam em '/'). 1, 0 se não há manifesto ou -1. */
int pacman_visit_files(const char *name, void (*visit)(const char *path, void *context), void *context);
int pacman_list_files(const char *name, pacman_write_fn write);
int pacman_owner(const char *path, pacman_write_fn write);
int pacman_required_by(const char *name, pacman_package_t *required_by, size_t capacity);
int pacman_show_info(const char *name, pacman_write_fn write);
int pacman_provider(const char *name, char *provider, size_t capacity);
int pacman_store_provides(const char *package, const char *text, size_t length);
int pacman_provides_recorded(const char *package);
/* Removes cached archives (all, or those not matching an installed version). */
int pacman_clean_cache(int remove_all, unsigned *kept);

#endif
