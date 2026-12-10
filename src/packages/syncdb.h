#ifndef MAIOS_SYNCDB_H
#define MAIOS_SYNCDB_H

#include <stddef.h>
#include <stdint.h>

/* Reads a repository database (REPO.db: tar compressed with gzip, as the Arch
 * mirrors serve it) and writes one line per provided name to index:
 * "VIRTUAL PACKAGE\n", without versions ("libisl.so=23-64" becomes
 * "libisl.so libisl"). Returns the bytes written, or -1 when the archive is
 * damaged or the index does not fit. */
long syncdb_provides_index(const uint8_t *archive, size_t length,
                           char *index, size_t capacity);

#endif
