#!/bin/sh
# Installs the C.UTF-8 locale into the maiOS disk when it is missing. glibc
# does not build it in: without /usr/lib/locale/C.utf8, setlocale() fails and
# programs such as Vim fall back to Latin-1 instead of UTF-8.
set -eu

if [ "$#" -ne 1 ]; then
    echo "Uso: $0 DISCO" >&2
    exit 2
fi

disk=$1
source=/usr/lib/locale/C.utf8
target=/usr/lib/locale/C.utf8

case "$(debugfs -R "stat $target/LC_CTYPE" "$disk" 2>&1)" in
    *"Inode:"*) exit 0 ;;
esac
if [ ! -f "$source/LC_CTYPE" ]; then
    echo "Locale $source ausente no host; os programas do maiOS ficarao sem UTF-8." >&2
    exit 0
fi
if pgrep -af '^qemu-system-x86_64' >/dev/null; then
    echo "Feche a instancia atual do QEMU antes de instalar o locale." >&2
    exit 1
fi

"$(dirname "$0")/replay-journal.sh" "$disk"

commands=$(mktemp)
trap 'rm -f "$commands"' EXIT
{
    for directory in /usr/lib/locale "$target" "$target/LC_MESSAGES"; do
        case "$(debugfs -R "stat $directory" "$disk" 2>&1)" in
            *"Inode:"*) ;;
            *) echo "mkdir $directory" ;;
        esac
    done
    (cd "$source" && find . -type f) | while IFS= read -r file; do
        echo "write $source/${file#./} $target/${file#./}"
    done
} > "$commands"
debugfs -w -f "$commands" "$disk" >/dev/null 2>&1
case "$(debugfs -R "stat $target/LC_CTYPE" "$disk" 2>&1)" in
    *"Inode:"*) echo "Locale C.UTF-8 instalado em $disk" ;;
    *) echo "Falha ao instalar o locale C.UTF-8 em $disk" >&2; exit 1 ;;
esac
