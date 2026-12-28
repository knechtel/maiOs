#!/bin/sh
# Recupera o journal de uma imagem deixada no meio do uso (QEMU fechado sem
# desligar o maiOS). Tem de rodar antes de qualquer debugfs -w: senão a próxima
# montagem refaria o log por cima do que o debugfs gravou.
set -eu

if [ "$#" -ne 1 ]; then
    echo "Uso: $0 DISCO" >&2
    exit 2
fi
case "$(dumpe2fs -h "$1" 2>/dev/null)" in
    *needs_recovery*) ;;
    *) exit 0 ;;
esac
if pgrep -af '^qemu-system-x86_64' >/dev/null; then
    echo "Feche o QEMU antes de alterar $1." >&2
    exit 1
fi
status=0
e2fsck -p -E journal_only "$1" >/dev/null || status=$?
if [ "$status" -gt 1 ]; then
    echo "Nao foi possivel recuperar o journal de $1; rode e2fsck -f nela." >&2
    exit 1
fi
echo "Journal de $1 recuperado."
