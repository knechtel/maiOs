#!/bin/sh
# Compila o gcc do Arch (mesmo commit e opções) com executáveis PIE e o
# empacota para o maiOS. O pacote gcc do Arch traz gcc, cpp, cc1, collect2...
# não-PIE, em 0x400000, onde o maiOS tem o kernel: o loader os recusa. Este
# pacote tem o mesmo nome e versão, então substitui o do Arch e o pacman não o
# troca de volta enquanto o Arch não publicar outra versão.
#
# Uso: tools/gcc/build-pie.sh DIRETORIO_DE_TRABALHO PACOTE_DE_SAIDA
set -eu

if [ "$#" -ne 2 ]; then
    echo "Uso: $0 DIRETORIO_DE_TRABALHO PACOTE_DE_SAIDA" >&2
    exit 2
fi

work=$1
output=$2
# Do PKGBUILD do Arch (gitlab.archlinux.org/archlinux/packaging/packages/gcc).
version=16.2.1+r23+gd564253eb6c8
release=1
commit=d564253eb6c859e266d3cae18e82fb4db9a88316
packaging=https://gitlab.archlinux.org/archlinux/packaging/packages/gcc/-/raw/main

mkdir -p "$work"
work=$(cd "$work" && pwd)
case $output in /*) ;; *) output=$(pwd)/$output ;; esac

if [ ! -d "$work/gcc" ]; then
    curl -fL --retry 2 -o "$work/gcc-src.tar.gz" "https://github.com/gcc-mirror/gcc/archive/$commit.tar.gz"
    curl -fL --retry 2 -o "$work/tune_branch_prediction_cost.patch" "$packaging/tune_branch_prediction_cost.patch"
    rm -rf "$work/gcc-$commit"
    tar -xzf "$work/gcc-src.tar.gz" -C "$work"
    sed -i '/m64=/s/lib64/lib/' "$work/gcc-$commit/gcc/config/i386/t-linux64"
    (cd "$work/gcc-$commit" && patch -Np1 < "$work/tune_branch_prediction_cost.patch")
    mv "$work/gcc-$commit" "$work/gcc"
fi

mkdir -p "$work/obj"
if [ ! -f "$work/obj/Makefile" ]; then
    # As opções do Arch, menos bootstrap/LTO e multilib (só para encurtar a
    # compilação), mais --enable-host-pie. Só C, C++ e LTO.
    (cd "$work/obj" && ../gcc/configure \
        --prefix=/usr --libdir=/usr/lib --libexecdir=/usr/lib \
        --mandir=/usr/share/man --infodir=/usr/share/info \
        --with-gcc-major-version-only --with-linker-hash-style=gnu --with-system-zlib \
        --enable-cet=auto --enable-checking=release --enable-clocale=gnu \
        --enable-default-pie --enable-default-ssp --enable-gnu-indirect-function \
        --enable-gnu-unique-object --enable-libstdcxx-backtrace --enable-linker-build-id \
        --enable-lto --enable-plugin --enable-shared --enable-threads=posix \
        --disable-fixincludes --disable-libssp --disable-libstdcxx-pch --disable-werror \
        --enable-host-pie --disable-bootstrap --disable-multilib --disable-libsanitizer \
        --enable-languages=c,c++,lto)
fi
make -C "$work/obj" -j"$(nproc)"

root=$work/root
rm -rf "$root"
make -C "$work/obj" DESTDIR="$root" install
# As bibliotecas de runtime (.so versionadas) vêm dos pacotes libgcc,
# libstdc++, libgomp... do Arch, que são mais novos ou iguais: não sobrescrever.
find "$root/usr/lib" -maxdepth 1 -name 'lib*.so.*' -delete
rm -rf "$root/usr/share/man" "$root/usr/share/info" "$root/usr/share/locale" "$root/usr/lib64"
ln -sf gcc "$root/usr/bin/cc"
# Sem informação de depuração, como o Arch empacota (eram 1,7 GB).
find "$root" -type f | while read -r file; do
    case $(head -c 4 "$file" | od -An -c | tr -d ' ') in
        177ELF) case $file in
                    *.o) strip --strip-debug "$file" ;;
                    *.so|*.so.*) strip --strip-unneeded "$file" ;;
                    *) strip --strip-all "$file" ;;
                esac ;;
        '!<ar') strip --strip-debug "$file" 2>/dev/null || true ;;
    esac
done

# Todos os executáveis precisam ser PIE (ET_DYN) para o maiOS.
bad=$(find "$root" -type f -perm -u+x -exec sh -c \
    'readelf -h "$1" 2>/dev/null | grep -q "Type:.*EXEC" && echo "$1"' _ {} \;)
if [ -n "$bad" ]; then
    echo "Executaveis nao-PIE no pacote:" >&2
    echo "$bad" >&2
    exit 1
fi

size=$(du -sb "$root" | cut -f1)
cat > "$root/.PKGINFO" <<EOF
pkgname = gcc
pkgbase = gcc
pkgver = $version-$release
pkgdesc = The GNU Compiler Collection - C and C++ frontends (PIE build for maiOS)
url = https://gcc.gnu.org
builddate = $(date +%s)
packager = maiOS
size = $size
arch = x86_64
license = GPL-3.0-with-GCC-exception
depend = binutils
depend = glibc
depend = gmp
depend = libgcc
depend = libisl
depend = libmpc
depend = libstdc++
depend = mpfr
depend = zlib
depend = zstd
EOF

mkdir -p "$(dirname "$output")"
# pax, como os pacotes do Arch: o pacman do maiOS lê cabeçalhos pax, não os
# nomes longos do formato GNU (entradas L).
(cd "$root" && LC_ALL=C tar --zstd --format=pax --owner=0 --group=0 -cf "$output.tmp" .PKGINFO usr)
mv "$output.tmp" "$output"
echo "Pacote: $output"
