#!/bin/sh
# Põe um journal numa imagem ext4 do maiOS que ainda não tem. Corrige antes a
# imagem com o e2fsck: o journal protege o que vier depois, não erros antigos.
set -eu

if [ "$#" -ne 1 ]; then
    echo "Uso: $0 DISCO" >&2
    exit 2
fi
disk=$1
case "$(dumpe2fs -h "$disk" 2>/dev/null)" in
    *has_journal*) echo "$disk ja tem journal."; exit 0 ;;
    *"Filesystem features"*) ;;
    *) echo "$disk nao e uma imagem ext4." >&2; exit 1 ;;
esac
if pgrep -af '^qemu-system-x86_64' >/dev/null; then
    echo "Feche o QEMU antes de executar make journal." >&2
    exit 1
fi
# Uma passada nem sempre basta (o Makefile faz o mesmo ao criar o disco).
for pass in 1 2 3; do
    e2fsck -fy "$disk" || true
    e2fsck -fn "$disk" >/dev/null 2>&1 && break
done
if ! e2fsck -fn "$disk" >/dev/null 2>&1; then
    echo "O e2fsck nao conseguiu corrigir $disk." >&2
    exit 1
fi
# O tune2fs cria o journal com blocos indiretos, os únicos que o maiOS lê.
tune2fs -j "$disk"
e2fsck -fn "$disk" >/dev/null 2>&1 || { echo "e2fsck encontrou problemas em $disk." >&2; exit 1; }
echo "Journal criado em $disk."
