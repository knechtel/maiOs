#!/usr/bin/env python3
"""Roda programas de teste DENTRO do maiOS, comandado pela serial.

uso: guest_test.py ISO SIGNALS FILES NETWORK EVENTS PROC SESSIONS

Sobe a ISO no QEMU com um disco vazio (não toca em images/), cria a conta, abre
vários terminais no desktop, sai dele para o console de texto, roda os programas de tools/tests/guest e confere também o
Ctrl+C digitado no terminal. No fim, passa o e2fsck no disco usado.
"""
import os
import re
import select
import shutil
import socket
import subprocess
import sys
import tempfile
import time

import guest_pacman

PASSWORD = "senha-de-teste-1234"
CPUS = os.environ.get("GUEST_TEST_CPUS", "4")
# GUEST_TEST_DISK=antigo: blocos de 1 KiB sem flex_bg nem checksums, em vez do padrão
# do mkfs.ext4. Só nele valem as outras duas variáveis.
OLD_DISK = os.environ.get("GUEST_TEST_DISK") == "antigo"
# GUEST_TEST_EXTENTS=0: um disco com blocos indiretos, como os antigos.
EXTENTS = "^extent" if os.environ.get("GUEST_TEST_EXTENTS") == "0" else "extent"
JOURNAL = not OLD_DISK or os.environ.get("GUEST_TEST_JOURNAL", "1") != "0"


class Guest:
    def __init__(self, iso, disk, work):
        path = os.path.join(work, "serial.sock")
        self.monitor = os.path.join(work, "monitor.sock")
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
            "-nic", f"user,model=e1000,hostfwd=tcp:127.0.0.1:{self.port}-:9000", "-no-reboot",
            "-monitor", f"unix:{self.monitor},server=on,wait=off",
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

    def keys(self, *names):
        """Teclas do PS/2: da serial, o desktop só lê o Esc."""
        with socket.socket(socket.AF_UNIX) as monitor:
            monitor.connect(self.monitor)
            for name in names:
                monitor.sendall(f"sendkey {name} 20\n".encode())
                self.pause(0.05)
            self.pause(0.3)

    def type(self, text):
        special = {" ": "spc", "/": "ro", "\n": "ret"}
        self.keys(*(special.get(character, character) for character in text))

    def close(self):
        self.qemu.kill()
        self.qemu.wait()


def sessions(guest):
    """Programas em terminais diferentes ao mesmo tempo. O desktop não aparece na
    serial: só os avisos do kernel de que um processo começou ou acabou."""
    started, ended = "maiOS Linux: start", "maiOS Linux: (exit|killed)"
    guest.pause(1)
    guest.keys("meta_l-ret")
    guest.pause(1)
    guest.type("run /sessions servidor\n")
    guest.expect(started)
    guest.pause(0.7)
    guest.keys("meta_l-ret")
    guest.type("run /sessions cliente\n")
    guest.expect(started)
    guest.pause(0.7)
    guest.keys("ctrl-c")
    guest.expect(ended, 10)
    guest.pause(0.3)
    guest.type("run /sessions janela\n")
    guest.expect(started)
    guest.pause(0.7)
    guest.keys("meta_l-q")
    guest.expect(ended, 10)
    guest.pause(0.5)
    guest.keys("ctrl-c")  # o foco voltou ao servidor
    guest.expect(ended, 10)
    guest.pause(0.5)


def scenario(guest):
    guest.expect("Crie a conta local", 300)
    guest.expect("Login: ")
    guest.send("teste\n")
    for _ in range(2):
        guest.expect("[Ss]enha[^\n]*: ")
        guest.send(PASSWORD + "\n")
    guest.expect("Verificando credenciais")
    guest.pause(6)
    sessions(guest)
    for attempt in range(20):  # Esc no desktop, assim que ele abrir
        guest.pause(1)
        guest.send("\x1b")
        try:
            guest.expect("maiOs:.*# ", 1)
            break
        except AssertionError:
            if attempt == 19:
                raise

    guest.send("run sessions resultado\n")
    result = guest.expect(r"SESSOES: (\d+) falhas em (\d+) verificacoes", 20)
    print(result.group().decode())
    failed = result.group(1) != b"0"
    guest.expect("maiOs:.*# ")

    guest.send("run signals\n")
    result = guest.expect(r"SINAIS: (\d+) falhas em (\d+) verificacoes", 120)
    print(result.group().decode())
    failed |= result.group(1) != b"0"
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

    guest.send("run procfs\n")
    result = guest.expect(r"PROC: (\d+) falhas em (\d+) verificacoes", 120)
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


def login(guest, new):
    guest.expect("Login: ", 300)
    guest.send("teste\n")
    guest.expect("[Ss]enha[^\n]*: ")
    guest.send(PASSWORD + "\n")
    if new:
        guest.expect("[Ss]enha[^\n]*: ")
        guest.send(PASSWORD + "\n")
    for _ in range(20):  # sai do desktop, que abre sozinho
        guest.pause(1)
        guest.send("\x1b")
        try:
            guest.expect("maiOs:.*# ", 1)
            return
        except AssertionError:
            pass
    raise AssertionError("o console de texto não abriu")


def power_loss(iso, disk, work):
    """Mata o QEMU no meio de gravações e sobe o maiOS de novo no mesmo disco."""
    recovered = 0
    for turn in range(3):
        guest = Guest(iso, disk, work)
        try:
            login(guest, False)
            guest.send(f"write duravel{turn} conteudo-{turn}\n")
            guest.expect("maiOs:.*# ")
            guest.pause(3)  # o commit sai 1 s depois da última escrita
            # Um diretório por rodada: o programa não aceita os restos da anterior.
            for command in (f"mkdir queda{turn}", f"cd queda{turn}"):
                guest.send(command + "\n")
                guest.expect("maiOs:.*# ")
            guest.send("run /files\n")
            if turn < 2:  # no meio do programa
                for _ in range(3 + turn * 3):  # são 8 testes
                    guest.expect("teste [^\n]*: ok", 120)
            else:  # logo depois do commit, antes de o log ser esvaziado
                guest.expect("ARQUIVOS: ", 240)
                guest.pause(1.6)
        finally:
            guest.close()
        check = os.path.join(work, "check.img")
        shutil.copyfile(disk, check)
        subprocess.run(["e2fsck", "-p", "-E", "journal_only", check], stdout=subprocess.DEVNULL)
        result = subprocess.run(["e2fsck", "-fn", check], capture_output=True, text=True)
        if result.returncode:
            print("queda: e2fsck encontrou erros:\n" + result.stdout)
            return True
        guest = Guest(iso, disk, work)
        try:
            login(guest, False)
            recovered += b"transacoes recuperadas" in guest.log
            guest.send(f"cat duravel{turn}\n")
            guest.expect(f"conteudo-{turn}\r?\n")
            guest.pause(3)
        finally:
            guest.close()
    if not recovered:
        print("queda: nenhuma tinha journal a recuperar")
        return True
    print(f"Quedas no meio de gravacoes: ok ({recovered} de 3 com journal a recuperar)")
    return False


def main():
    iso, signals, files, network, events, proc, sessions_program = sys.argv[1:8]
    with tempfile.TemporaryDirectory() as work:
        disk = os.path.join(work, "disk.img")
        with open(disk, "wb") as image:
            image.truncate(64 << 20)
        options = ["-b", "1024", "-O", f"^has_journal,^metadata_csum,^64bit,{EXTENTS},^flex_bg,^dir_index"]
        subprocess.run(["mke2fs", "-q", "-F", "-t", "ext4", *(options if OLD_DISK else ["-b", "4096"]), disk],
                       check=True)
        # GUEST_TEST_JOURNAL=0: um disco como os criados antes de haver journal.
        if OLD_DISK and JOURNAL:
            subprocess.run(["tune2fs", "-j", disk], check=True, stdout=subprocess.DEVNULL)
        for program, name in ((signals, "signals"), (files, "files"), (network, "network"),
                              (events, "events"), (proc, "procfs"), (sessions_program, "sessions")):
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
        if JOURNAL and not failed:
            try:
                failed = power_loss(iso, disk, work)
            except AssertionError as error:
                print(f"queda: {error}")
                failed = True
        # Recuperado o journal (ou sem ele), o disco precisa estar íntegro.
        if JOURNAL:
            subprocess.run(["e2fsck", "-p", "-E", "journal_only", disk], stdout=subprocess.DEVNULL)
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
