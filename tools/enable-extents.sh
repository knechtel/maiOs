#!/bin/sh
# Liga extents numa imagem ext4 do maiOS criada sem eles e converte os arquivos
# que já existem. Depois disso, versões do maiOS sem extents não a montam.
set -eu

if [ "$#" -ne 1 ]; then
    echo "Uso: $0 DISCO" >&2
    exit 2
fi
disk=$1
features=$(dumpe2fs -h "$disk" 2>/dev/null | grep '^Filesystem features:') || {
    echo "$disk nao e uma imagem ext4." >&2
    exit 1
}
case "$features " in
    *" extent "*) echo "$disk ja tem extents."; exit 0 ;;
esac
if pgrep -af '^qemu-system-x86_64' >/dev/null; then
    echo "Feche o QEMU antes de executar make extents." >&2
    exit 1
fi
"$(dirname "$0")/replay-journal.sh" "$disk"
# Uma passada nem sempre basta (o Makefile faz o mesmo ao criar o disco).
repair() {
    for pass in 1 2 3; do
        e2fsck -fy $1 "$disk" >/dev/null 2>&1 || true
        e2fsck -fn "$disk" >/dev/null 2>&1 && return 0
    done
    echo "O e2fsck nao conseguiu corrigir $disk." >&2
    exit 1
}
repair ""
tune2fs -O extents "$disk" >/dev/null
repair "-E bmap2extent"
echo "Extents ligados em $disk."
