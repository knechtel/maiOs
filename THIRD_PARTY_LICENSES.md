# Licenças de terceiros

O código próprio do maiOS usa a GPL v3 (veja `LICENSE`). Os componentes abaixo
mantêm a licença e os avisos dos seus autores.

| Componente | Onde | Licença |
|---|---|---|
| Dropbear | `vendor/dropbear-2026.94.tar.bz2` | MIT e outras permissivas (`LICENSE` dentro do pacote) |
| BearSSL | `third_party/bearssl` | MIT (`LICENSE.txt`) |
| CPython | `third_party/cpython` | PSF License (`LICENSE`) |
| MicroPython | `third_party/micropython` | MIT (`LICENSE`; partes com avisos próprios) |
| zstd | `third_party/zstd` | BSD ou GPL v2, à escolha (`LICENSE`, `COPYING`) |
| SQLite | `third_party/sqlite` (`sqlite3.c`, `sqlite3.h`) | Domínio público |
| Django, Django REST framework, asgiref, sqlparse | `third_party/django_wheels` | BSD (`LICENSE` dentro de cada `.whl`) |
| Fontes DejaVu | `assets/*.bin` | Bitstream Vera / Arev (`assets/*-LICENSE`) |

A pasta `cad_os_django.recuperado/` também contém cópias de arquivos do Django,
do Django REST framework e das bibliotecas que eles incluem, com as licenças
originais.
