#!/bin/bash
# boot_test.sh ISO: sobe o maiOS no QEMU com um disco ext4 vazio e confere, pela
# serial, que ele monta o disco e chega à criação da conta. Sem janela e sem
# tocar nas imagens de images/.
set -u
iso=${1:?uso: boot_test.sh ISO}
limit=${BOOT_TEST_TIMEOUT:-300}
work=$(mktemp -d)
log=$work/serial.log
qemu=
finish() {
    [ -n "$qemu" ] && kill "$qemu" 2>/dev/null && wait "$qemu" 2>/dev/null
    rm -rf "$work"
}
trap finish EXIT
fail() {
    echo "boot-test: $1"
    echo "--- serial ---"; cat "$log" 2>/dev/null
    echo "--- qemu ---"; cat "$work/qemu.log" 2>/dev/null
    exit 1
}

truncate -s 64M "$work/disk.img"
# O formato das imagens antigas; o guest_test.py usa o padrão do mkfs.ext4.
mke2fs -q -F -t ext4 -b 1024 \
    -O ^has_journal,^metadata_csum,^64bit,extent,^flex_bg,^dir_index "$work/disk.img" || exit 1
touch "$log"

qemu-system-x86_64 -accel kvm -accel tcg -display none -m 2048M -cpu max -smp 2 \
    -cdrom "$iso" -boot d \
    -drive if=none,id=d,file="$work/disk.img",format=raw \
    -device virtio-blk-pci,drive=d,disable-modern=on \
    -nic user,model=e1000 -serial file:"$log" -monitor none -no-reboot \
    >"$work/qemu.log" 2>&1 &
qemu=$!

# Última mensagem do boot: depende do disco, do escalonador e do RDRAND.
until grep -qa "Crie a conta local" "$log"; do
    grep -qa "maiOS: excecao" "$log" && fail "exceção durante o boot"
    kill -0 "$qemu" 2>/dev/null || fail "o QEMU terminou antes do fim do boot"
    [ "$SECONDS" -lt "$limit" ] || fail "sem resposta em $limit s"
    sleep 1
done
sleep 2 # uma falha logo depois da tela de login também conta
grep -qa "maiOS: excecao" "$log" && fail "exceção depois do boot"
kill -0 "$qemu" 2>/dev/null || fail "o QEMU terminou depois do boot"
for expected in "Disco pronto." "E1000 inicializada" "CPUs: 2 de 2 online"; do
    grep -qaF "$expected" "$log" || fail "faltou na serial: $expected"
done
echo "boot-test: OK (${SECONDS} s)"
