#!/usr/bin/env python3
"""Roda programas de teste DENTRO do maiOS, comandado pela serial.

uso: guest_test.py ISO SIGNALS FILES NETWORK EVENTS

Sobe a ISO no QEMU com um disco vazio (não toca em images/), cria a conta, sai do
desktop para o console de texto, roda os programas de tools/tests/guest e confere também o
Ctrl+C digitado no terminal. No fim, passa o e2fsck no disco usado.
"""
import os
import re
import select
import socket
import subprocess
import sys
import tempfile
import time

import guest_pacman

PASSWORD = "senha-de-teste-1234"
CPUS = os.environ.get("GUEST_TEST_CPUS", "4")


class Guest:
    def __init__(self, iso, disk, work):
        path = os.path.join(work, "serial.sock")
        self.log = b""
        self.position = 0
        with socket.socket() as probe:  # porta livre no hospedeiro para a 9000 do maiOS
            probe.bind(("127.0.0.1", 0))
            self.port = probe.getsockname()[1]
        self.qemu = subprocess.Popen([
            "qemu-system-x86_64", "-accel", "kvm", "-accel", "tcg", "-display", "none",
            "-m", "4096M", "-cpu", "max", "-smp", CPUS, "-cdrom", iso, "-boot", "d",
            "-drive", f"if=none,id=d,file={disk},format=raw",
            "-device", "virtio-blk-pci,drive=d,disable-modern=on",
            "-nic", f"user,model=e1000,hostfwd=tcp:127.0.0.1:{self.port}-:9000", "-monitor", "none", "-no-reboot",
            "-serial", f"unix:{path},server=on,wait=off"])
        self.serial = socket.socket(socket.AF_UNIX)
        for _ in range(100):
            try:
                self.serial.connect(path)
                break
            except OSError:
                time.sleep(0.1)
        else:
            raise SystemExit("guest-test: o QEMU não abriu a serial")

    def expect(self, text, timeout=60):
        """Espera text (regex) depois do que já foi casado; devolve o casamento."""
        pattern, deadline = re.compile(text.encode()), time.monotonic() + timeout
        while True:
            found = pattern.search(self.log, self.position)
            if found:
                self.position = found.end()
                return found
            left = deadline - time.monotonic()
            if left <= 0 or self.qemu.poll() is not None:
                raise AssertionError(f"não apareceu na serial: {text}")
            if select.select([self.serial], [], [], min(left, 1))[0]:
                self.log += self.serial.recv(65536)

    def pause(self, seconds):
        """Dorme lendo a serial: o socket enche com umas 300 escritas de 1 byte e
        a UART passa a segurar o maiOS."""
        deadline = time.monotonic() + seconds
        while (left := deadline - time.monotonic()) > 0:
            if select.select([self.serial], [], [], left)[0]:
                self.log += self.serial.recv(65536)

    def send(self, text):
        for byte in text.encode():  # a UART emulada guarda poucos bytes
            self.serial.sendall(bytes([byte]))
            time.sleep(0.01)

    def close(self):
        self.qemu.kill()
        self.qemu.wait()


def scenario(guest):
    guest.expect("Crie a conta local", 300)
    guest.expect("Login: ")
    guest.send("teste\n")
    for _ in range(2):
        guest.expect("[Ss]enha[^\n]*: ")
        guest.send(PASSWORD + "\n")
    guest.expect("Verificando credenciais")
    for attempt in range(20):  # Esc no desktop, assim que ele abrir
        guest.pause(1)
        guest.send("\x1b")
        try:
            guest.expect("maiOs:.*# ", 1)
            break
        except AssertionError:
            if attempt == 19:
                raise

    guest.send("run signals\n")
    result = guest.expect(r"SINAIS: (\d+) falhas em (\d+) verificacoes", 120)
    print(result.group().decode())
    failed = result.group(1) != b"0"
    guest.expect("maiOs:.*# ")

    guest.send("run files\n")
    result = guest.expect(r"ARQUIVOS: (\d+) falhas em (\d+) verificacoes", 240)
    print(result.group().decode())
    failed |= result.group(1) != b"0"
    guest.expect("maiOs:.*# ")

    guest.send("run events\n")
    result = guest.expect(r"EVENTOS: (\d+) falhas em (\d+) verificacoes", 240)
    print(result.group().decode())
    failed |= result.group(1) != b"0"
    guest.expect("maiOs:.*# ")

    guest.send("run network\n")
    result = guest.expect(r"REDE: (\d+) falhas em (\d+) verificacoes", 120)
    print(re.search(rb"20 MiB em .* s", guest.log).group().decode())
    print(result.group().decode())
    failed |= result.group(1) != b"0"
    guest.expect("maiOs:.*# ")

    failed |= guest_pacman.scenario(guest)

    # Conexões de fora: várias abertas ao mesmo tempo num servidor Linux.
    guest.send("run network servidor 9000\n")
    guest.expect("SERVIDOR pronto")
    clients = [socket.create_connection(("127.0.0.1", guest.port), 20) for _ in range(8)]
    payload = bytes(range(256)) * 400
    for number, client in reversed(list(enumerate(clients))):
        client.sendall(bytes([number]) + payload)
    for number, client in enumerate(clients):
        reply = b""
        while len(reply) <= len(payload):
            piece = client.recv(65536)
            assert piece, "conexão de fora encerrada antes da hora"
            reply += piece
        assert reply == bytes([number]) + payload, "eco de fora com dados errados"
    clients[0].sendall(b"fim")
    guest.expect("SERVIDOR encerrado")
    for client in clients:
        client.close()
    print("Conexoes de fora: ok")
    guest.expect("maiOs:.*# ")

    # Ctrl+C num programa que calcula, num que dorme e num que lê o teclado.
    for mode in ("spin", "sleep", "read"):
        guest.send(f"run /signals {mode}\n")
        guest.expect(f"PRONTO {mode}")
        guest.pause(0.3)
        started = time.monotonic()
        guest.send("\x03")
        guest.expect("codigo 130", 10)
        print(f"Ctrl+C em {mode}: ok ({time.monotonic() - started:.2f} s)")
        guest.expect("maiOs:.*# ")
    guest.send("run /signals catch\n")
    guest.expect("PRONTO catch")
    guest.pause(0.3)
    guest.send("\x03")
    guest.expect("PEGOU[^S]*SEGUIU")
    guest.expect("codigo 5")
    # Ctrl+Z e Ctrl+C vão só para o job em primeiro plano, não para o shell dele.
    guest.expect("maiOs:.*# ")
    guest.send("run /signals job\n")
    guest.expect("JOB pronto")
    guest.pause(0.3)
    guest.send("\x1a")
    guest.expect("JOB parou 20", 10)
    guest.expect("JOB continua")
    guest.pause(0.3)
    guest.send("\x03")
    guest.expect("JOB morreu 2, shell viu 0", 10)
    guest.expect("codigo 4")
    print("Ctrl+Z e Ctrl+C num job: ok")
    # O processo raiz encerrado por outra thread e por uma falha.
    guest.send("run /signals thread\n")
    guest.expect("codigo 9")
    guest.send("run /signals segv\n")
    guest.expect("codigo 139")
    # O que se digita durante um programa chega ao shell depois dele.
    guest.expect("maiOs:.*# ")
    guest.send("run /signals sleep\n")
    guest.expect("PRONTO sleep")
    guest.send("\x03")
    guest.expect("codigo 130")
    guest.expect("maiOs:.*# ")
    guest.send("echo ainda-vivo\n")
    guest.expect("ainda-vivo\r?\n")
    guest.expect("ainda-vivo")
    if b"kernel vetor" in guest.log or b"desbalanceado" in guest.log or b"fs lock preso" in guest.log:
        raise AssertionError("o kernel relatou um erro interno")
    return failed


def main():
    iso, signals, files, network, events = sys.argv[1:6]
    with tempfile.TemporaryDirectory() as work:
        disk = os.path.join(work, "disk.img")
        with open(disk, "wb") as image:
            image.truncate(64 << 20)
        subprocess.run(["mke2fs", "-q", "-F", "-t", "ext4", "-b", "1024", "-O",
                        "^has_journal,^metadata_csum,^64bit,^extent,^flex_bg,^dir_index", disk],
                       check=True)
        for program, name in ((signals, "signals"), (files, "files"), (network, "network"),
                              (events, "events")):
            subprocess.run(["debugfs", "-w", "-R", f"write {program} {name}", disk],
                           check=True, stderr=subprocess.DEVNULL, stdout=subprocess.DEVNULL)
        guest_pacman.prepare(disk, work)
        guest = Guest(iso, disk, work)
        try:
            failed = scenario(guest)
        except AssertionError as error:
            print(f"guest-test: {error}")
            failed = True
        finally:
            guest.close()
        # Sem journal, o disco precisa estar íntegro assim que o prompt volta.
        check = subprocess.run(["e2fsck", "-fn", disk], capture_output=True, text=True)
        if check.returncode:
            print("e2fsck encontrou erros:\n" + check.stdout)
            failed = True
        if failed:
            print("--- serial ---")
            print(guest.log.decode("utf-8", "replace")[-12000:])
            return 1
    print("guest-test: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
