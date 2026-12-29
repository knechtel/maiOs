#!/bin/sh
# Passa uma imagem do maiOS para blocos de 4 KiB, com flex_bg e checksums. O
# tamanho do bloco não muda depois de criado: faz uma imagem nova, copia tudo,
# confere e só então troca as duas. A antiga fica em DISCO.antes-4k.
#
# Uso: disk-4k.sh COPY_DISK DISCO (COPY_DISK é tools/copy_disk.c compilado)
set -eu

if [ "$#" -ne 2 ]; then
    echo "Uso: $0 COPY_DISK DISCO" >&2
    exit 2
fi
copy=$1
disk=$2
new=$disk.4k.tmp
old=$disk.antes-4k

header=$(dumpe2fs -h "$disk" 2>/dev/null) || { echo "$disk nao e uma imagem ext4." >&2; exit 1; }
field() { echo "$header" | sed -n "s/^$1: *//p"; }
if [ "$(field 'Block size')" = 4096 ]; then
    echo "$disk ja tem blocos de 4 KiB."
    exit 0
fi
if pgrep -af '^qemu-system-x86_64' >/dev/null; then
    echo "Feche o QEMU antes de executar make disk-4k." >&2
    exit 1
fi
if [ -e "$old" ]; then
    echo "$old ja existe; mova-a ou apague-a antes." >&2
    exit 1
fi
"$(dirname "$0")/replay-journal.sh" "$disk"
if ! e2fsck -fn "$disk" >/dev/null 2>&1; then
    echo "$disk tem erros. Faca uma copia, rode e2fsck -fy $disk e tente de novo." >&2
    exit 1
fi

work=$(mktemp -d)
trap 'rm -rf "$work" "$new"' EXIT
trap 'exit 1' INT TERM
rm -f "$new"
truncate -s "$(stat -c %s "$disk")" "$new"
mke2fs -q -F -t ext4 -b 4096 -N "$(field 'Inode count')" "$new"

echo "Copiando $disk..."
"$copy" "$disk" "$new"
# Além de conferir, refaz o índice dos diretórios grandes. 1 é "corrigido".
status=0
e2fsck -fyD "$new" >"$work/fsck" 2>&1 || status=$?
if [ "$status" -gt 1 ] || ! e2fsck -fn "$new" >"$work/fsck" 2>&1; then
    cat "$work/fsck" >&2
    echo "A copia saiu com erros; $disk nao foi alterada." >&2
    exit 1
fi
echo "Conferindo a copia..."
"$copy" "$disk" | sort >"$work/antes"
"$copy" "$new" | sort >"$work/depois"
if [ ! -s "$work/antes" ] || ! cmp -s "$work/antes" "$work/depois"; then
    diff "$work/antes" "$work/depois" | head -n 20 >&2
    echo "A copia ficou diferente; $disk nao foi alterada." >&2
    exit 1
fi
sync "$new"
# Sem um instante em que $disk não exista: o make criaria outra no lugar.
ln "$disk" "$old"
mv "$new" "$disk"
echo "$disk agora tem blocos de 4 KiB. A anterior esta em $old."
