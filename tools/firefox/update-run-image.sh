#!/bin/sh
set -eu

if [ "$#" -ne 3 ]; then
    echo "Uso: $0 DISCO PACOTE DESTINO_TEMPORARIO" >&2
    exit 2
fi

disk=$1
package=$2
compositor=$3
stage=${compositor}.assets
commands=${compositor}.debugfs
icons=/apps/firefox/icons

# Do not edit an ext4 image while QEMU may still have it open.
if pgrep -af '^qemu-system-x86_64' >/dev/null; then
    echo "Feche a instancia atual do QEMU antes de executar make run-grub." >&2
    exit 1
fi

"$(dirname "$0")/../replay-journal.sh" "$disk"

mkdir -p "$(dirname "$compositor")"
tar --zstd -xOf "$package" apps/firefox/bin/maios-wayland > "$compositor"
chmod 755 "$compositor"
mkdir -p "$stage"
tar --zstd -xf "$package" -C "$stage" \
    apps/firefox/fonts.conf apps/firefox/schemas apps/firefox/defaults/pref/maios.js \
    apps/firefox/fonts/DejaVuSans.ttf apps/firefox/fonts/DejaVuSans-Bold.ttf \
    apps/firefox/fonts/DejaVuSansMono.ttf apps/firefox/fonts/DejaVuSerif.ttf \
    apps/firefox/fonts/DejaVu-LICENSE \
    apps/firefox/lib/libgdk_pixbuf-2.0.so.0 apps/firefox/lib/libpng16.so.16 \
    apps/firefox/icons/Adwaita apps/firefox/icons/default

# Put the just-built Wayland compositor into the image used by run-grub, so
# the ISO's kernel changes and the Firefox protocol fix are tested together.
{
    for directory in "$icons/Adwaita" "$icons/Adwaita/cursors" \
                     "$icons/default" "$icons/default/cursors" \
                     /apps/firefox/schemas /apps/firefox/fonts \
                     /apps/firefox/defaults /apps/firefox/defaults/pref \
                     /usr/share/icons /usr/share/icons/Adwaita \
                     /usr/share/icons/Adwaita/cursors /usr/share/icons/default \
                     /usr/share/icons/default/cursors; do
        info=$(debugfs -R "stat $directory" "$disk" 2>&1)
        case "$info" in
            *"Inode:"*) ;;
            *)
            echo "mkdir $directory"
                ;;
        esac
    done
    echo 'rm /apps/firefox/bin/maios-wayland'
    echo "write $compositor /apps/firefox/bin/maios-wayland"
    echo 'set_inode_field /apps/firefox/bin/maios-wayland mode 0100755'
    echo 'rm /apps/firefox/defaults/pref/maios.js'
    echo "write $stage/apps/firefox/defaults/pref/maios.js /apps/firefox/defaults/pref/maios.js"
    for library in libgdk_pixbuf-2.0.so.0 libpng16.so.16; do
        echo "rm /apps/firefox/lib/$library"
        echo "write $stage/apps/firefox/lib/$library /apps/firefox/lib/$library"
    done
    echo 'rm /apps/firefox/fonts.conf'
    echo "write $stage/apps/firefox/fonts.conf /apps/firefox/fonts.conf"
    for file in "$stage"/apps/firefox/fonts/DejaVu*; do
        name=${file##*/}
        echo "rm /apps/firefox/fonts/$name"
        echo "write $file /apps/firefox/fonts/$name"
    done
    find "$stage/apps/firefox/schemas" -type f -print |
        while IFS= read -r file; do
            name=${file##*/}
            echo "rm /apps/firefox/schemas/$name"
            echo "write $file /apps/firefox/schemas/$name"
        done
    echo 'rm /apps/firefox/icons/Adwaita/index.theme'
    echo "write $stage/apps/firefox/icons/Adwaita/index.theme /apps/firefox/icons/Adwaita/index.theme"
    echo 'rm /usr/share/icons/Adwaita/index.theme'
    echo "write $stage/apps/firefox/icons/Adwaita/index.theme /usr/share/icons/Adwaita/index.theme"
    echo 'rm /apps/firefox/icons/default/index.theme'
    echo "write $stage/apps/firefox/icons/default/index.theme /apps/firefox/icons/default/index.theme"
    echo 'rm /usr/share/icons/default/index.theme'
    echo "write $stage/apps/firefox/icons/default/index.theme /usr/share/icons/default/index.theme"
    for theme in Adwaita default; do
        find "$stage/apps/firefox/icons/$theme/cursors" -type f -print |
            while IFS= read -r file; do
                relative=${file#"$stage"}
                echo "rm $relative"
                echo "write $file $relative"
                if [ "$theme" = Adwaita ]; then
                    name=${file##*/}
                    echo "rm /usr/share/icons/Adwaita/cursors/$name"
                    echo "write $file /usr/share/icons/Adwaita/cursors/$name"
                else
                    name=${file##*/}
                    echo "rm /usr/share/icons/default/cursors/$name"
                    echo "write $file /usr/share/icons/default/cursors/$name"
                fi
            done
    done
} > "$commands"
debugfs -w -f "$commands" "$disk" >/dev/null 2>&1
for path in /apps/firefox/bin/maios-wayland /apps/firefox/fonts.conf \
            /apps/firefox/defaults/pref/maios.js \
            /apps/firefox/lib/libgdk_pixbuf-2.0.so.0 /apps/firefox/lib/libpng16.so.16 \
            /apps/firefox/fonts/DejaVuSans.ttf \
            /apps/firefox/schemas/gschemas.compiled \
            /apps/firefox/icons/default/index.theme \
            /apps/firefox/icons/default/cursors/left_ptr \
            /usr/share/icons/default/cursors/left_ptr \
            /usr/share/icons/Adwaita/cursors/left_ptr; do
    info=$(debugfs -R "stat $path" "$disk" 2>&1)
    case "$info" in
        *"Inode:"*) ;;
        *) echo "Falha ao instalar $path em $disk" >&2; exit 1 ;;
    esac
done
echo "Compositor Firefox atualizado em $disk"
