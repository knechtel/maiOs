#ifndef MAIOS_TRANSACTION_H
#define MAIOS_TRANSACTION_H

#include <stddef.h>

/* Transação do pacman: instala, atualiza e remove pacotes Arch, com os scripts
 * .INSTALL e os hooks (alpm-hooks(5)) na mesma ordem do pacman de verdade:
 *   hooks PreTransaction; para cada pacote, pre_*, arquivos, registro e post_*;
 *   hooks PostTransaction, se tudo deu certo.
 * Os scripts são executados pelo /usr/bin/bash do disco. */

enum {
    TRANSACTION_ERROR_NONE = 0,
    TRANSACTION_ERROR_HOOK,         /* um hook com AbortOnFail falhou */
    TRANSACTION_ERROR_EXTRACT,      /* detalhe em archpkg_last_error() */
    TRANSACTION_ERROR_PACKAGE_INFO,
    TRANSACTION_ERROR_REGISTER,
    TRANSACTION_ERROR_REMOVE_OLD,
    TRANSACTION_ERROR_REMOVE
};

typedef struct {
    void (*print)(const char *text);
    /* Executa um script com o bash; devolve o código de saída, ou -1 se não pôde
     * (e já explicou por quê). */
    int (*run)(const char *script_path);
    /* Mostra o andamento: antes de mexer em cada pacote e depois de instalá-lo. */
    void (*starting)(const char *name, int removing, size_t position, size_t total);
    void (*installed)(const char *name, const char *version);
    int skip_scriptlets; /* --noscriptlet */
} transaction_ui_t;

void transaction_begin(const transaction_ui_t *ui);
/* name pode ser 0 (pacman -U): vale o do .PKGINFO. replace apaga os arquivos da
 * versão anterior antes de extrair. 0 se a transação está cheia. */
int transaction_install(const char *name, const char *archive_path, int replace);
int transaction_remove(const char *name);
size_t transaction_count(void);
int transaction_commit(void);
int transaction_last_error(void);
const char *transaction_failed_package(void);

#endif
