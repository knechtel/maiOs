/* Os discos em que os testes do ext4 rodam. O disco começa cheio de lixo e o
 * mke2fs deixa por gravar o que puder: o que as marcas UNINIT dizem não estar no
 * disco não está mesmo. */
#ifndef MAIOS_TEST_EXT4_FORMATS_H
#define MAIOS_TEST_EXT4_FORMATS_H

typedef struct { const char *name, *options; } ext4_format_t;
static const ext4_format_t ext4_formats[] = {
    {"antigo", "-b 1024 -O ^has_journal,^metadata_csum,^64bit,extent,^flex_bg,^dir_index"},
    {"indireto", "-b 1024 -O ^has_journal,^metadata_csum,^64bit,^extent,^flex_bg,^dir_index"},
    {"padrao 4K", "-b 4096"},
    {"padrao 1K", "-b 1024"},
    {"gdt_csum 2K", "-b 2048 -O ^metadata_csum,uninit_bg"},
    {"indireto 4K", "-b 4096 -O ^extent,^64bit"},
};
#define EXT4_FORMATS (sizeof(ext4_formats) / sizeof(ext4_formats[0]))

static void ext4_format_image(const char *path, unsigned int format, int journal, size_t size)
{
    char line[512];
    FILE *file = fopen(path, "wb");
    assert(file);
    for (size_t i = 0; i < size; ++i) putc((int)(i * 2654435761u >> 13 & 255u), file);
    assert(!fclose(file));
    snprintf(line, sizeof(line), "mke2fs -q -F -t ext4 -E nodiscard,lazy_itable_init=1 %s %s",
             ext4_formats[format].options, path);
    assert(!system(line));
    snprintf(line, sizeof(line), "dumpe2fs -h %s 2>/dev/null | grep -q has_journal", path);
    int has = !system(line);
    if (has == journal) return;
    snprintf(line, sizeof(line), "tune2fs %s %s >/dev/null 2>&1", journal ? "-j" : "-O ^has_journal,^orphan_file", path);
    assert(!system(line));
}

#endif
