#!/usr/bin/env bash
# Grava os arquivos do pacote gcc PIE direto na imagem ext4 do maiOS (com o
# QEMU fechado), substituindo os do gcc do Arch, que não roda no maiOS. Faz o
# mesmo que "pacman -U" do pacote, sem os minutos de extração dentro do maiOS;
# a base do pacman continua com "gcc" na mesma versão.
#
# Uso: tools/gcc/install-disk.sh PACOTE.pkg.tar.zst IMAGEM.img
set -euo pipefail

package=$(realpath "$1")
disk=$(realpath "$2")
[[ -f $package && -f $disk ]] || { echo "Uso: $0 PACOTE.pkg.tar.zst IMAGEM.img" >&2; exit 1; }
if pgrep -f '^qemu-system-x86_64' >/dev/null; then
    echo "Feche o QEMU antes de gravar no disco." >&2; exit 1
fi

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir "$work/root"
tar --zstd -xf "$package" -C "$work/root" usr

# Cópia de segurança instantânea (reflink) quando o sistema de arquivos permite.
if cp --reflink=always "$disk" "$disk.antes-gcc" 2>/dev/null; then
    echo "Copia de seguranca: $disk.antes-gcc"
fi

# Corrige erros pequenos já existentes antes de gravar.
e2fsck -fy "$disk" >/dev/null 2>&1 || true

commands=$work/commands
(
    cd "$work/root"
    find usr -mindepth 1 -type d | sort | while read -r dir; do
        echo "mkdir \"/$dir\""
    done
    find usr \( -type f -o -type l \) | sort | while read -r path; do
        echo "rm \"/$path\""
        if [[ -L $path ]]; then
            echo "symlink \"/$path\" \"$(readlink "$path")\""
        else
            echo "write \"$work/root/$path\" \"/$path\""
        fi
    done
) > "$commands"

count=$(grep -c '^write\|^symlink' "$commands")
echo "Gravando $count arquivos do gcc PIE em $disk..."
debugfs -w -f "$commands" "$disk" >"$work/log" 2>&1 || true
if grep -q "write: \|symlink: \|Could not allocate" "$work/log"; then
    grep "write: \|symlink: \|Could not allocate" "$work/log" | head -5 >&2
    echo "Falha ao gravar alguns arquivos." >&2; exit 1
fi

# Confere: o gcc e o cc1 no disco agora são PIE.
for path in usr/bin/gcc usr/lib/gcc/x86_64-pc-linux-gnu/16/cc1; do
    debugfs -R "dump /$path $work/check" "$disk" >/dev/null 2>&1
    if ! file "$work/check" | grep -q "pie executable"; then
        echo "/$path no disco nao e PIE." >&2; exit 1
    fi
done
e2fsck -fn "$disk" >/dev/null 2>&1 || { echo "e2fsck encontrou problemas na imagem." >&2; exit 1; }
echo "gcc PIE instalado no disco. No maiOS: gcc arquivo.c -o programa"
