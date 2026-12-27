"""Pacotes de teste para o pacman do maiOS: scripts .INSTALL e hooks.

guest_test.py os grava no disco antes do boot e depois chama scenario(). O bash e as
bibliotecas dele vêm do hospedeiro.
"""
import io
import os
import re
import shutil
import subprocess
import tarfile

HOOKS = "usr/share/libalpm/hooks/"


def package(name, version, files, install=None, links=()):
    """Um .pkg.tar como os do makepkg: metadados primeiro, depois a árvore."""
    data = io.BytesIO()
    with tarfile.open(fileobj=data, mode="w", format=tarfile.USTAR_FORMAT) as tar:
        def add(path, content=None, link=None):
            entry = tarfile.TarInfo(path)
            entry.mode = 0o755
            if link:
                entry.type, entry.linkname = tarfile.SYMTYPE, link
            elif content is None:
                entry.type = tarfile.DIRTYPE
            else:
                entry.mode, entry.size = 0o644, len(content)
            tar.addfile(entry, io.BytesIO(content) if content else None)

        add(".PKGINFO", f"pkgname = {name}\npkgver = {version}\n".encode())
        if install:
            add(".INSTALL", install.encode())
        directories = set()
        for path in sorted([*files, *dict(links)]):
            parts = path.split("/")[:-1]
            for depth in range(1, len(parts) + 1):
                directory = "/".join(parts[:depth])
                if directory not in directories:
                    directories.add(directory)
                    add(directory)
            if path in files:
                add(path, files[path].encode())
            else:
                add(path, link=dict(links)[path])
    return data.getvalue()


def hook(when, operations, kind, targets, command, extra=""):
    lines = ["[Trigger]", *(f"Operation = {o}" for o in operations), f"Type = {kind}",
             *(f"Target = {t}" for t in targets), "", "[Action]", f"Description = {command[:20]}",
             f"When = {when}", f"Exec = {command}", extra]
    return "\n".join(lines) + "\n"


SCRIPT = """
# aspas ' e "$variaveis" nao podem atrapalhar
pre_install() { echo "S:pre_install $# $1 $(ls_doc)"; }
post_install() { echo "S:post_install $# $1 $(ls_doc)"; echo linha >> etc/feito; read -r x; echo "S:entrada <$x>"; }
pre_upgrade() { echo "S:pre_upgrade $1 $2 $(vercmp $2 1.5) $(ls_doc)"; }
post_upgrade() { echo "S:post_upgrade $1 $2 $(vercmp "$1" "$2") $(ls_doc)"; false; }
pre_remove() { echo "S:pre_remove $1 $(ls_doc)"; }
post_remove() { echo "S:post_remove $1 $(ls_doc)"; }
ls_doc() { local f; for f in usr/share/doc/*; do echo -n "[${f##*/}]"; done; }
"""

ALL = ("Install", "Upgrade", "Remove")
# O arquivo de alvos vem na entrada padrão, em qualquer ordem.
SHOW = "/usr/bin/bash -c 'while read -r f; do echo \"%s:$f\"; done; echo \"%s:fim\"'"


def packages():
    hooks = {
        HOOKS + "50-pos.hook": hook("PostTransaction", ALL, "Path", ["usr/share/doc/*", "!*.oculto"],
                                    SHOW % ("P", "P"), "NeedsTargets"),
        HOOKS + "40-novo.hook": hook("PostTransaction", ["Install"], "Path", ["usr/share/doc/*.txt"],
                                     "/usr/bin/bash -c \"echo 'H:novo  arquivo'\""),
        HOOKS + "60-pacote.hook": hook("PostTransaction", ["Upgrade"], "Package", ["pro[t-w]a"],
                                       SHOW % ("K", "K"), "NeedsTargets"),
        HOOKS + "10-antes.hook": hook("PreTransaction", ["Remove"], "Path", ["usr/share/doc/*"],
                                      SHOW % ("A", "A"), "NeedsTargets"),
        HOOKS + "70-calado.hook": hook("PostTransaction", ALL, "Package", ["*"], "/usr/bin/bash -c 'echo H:calado'"),
        HOOKS + "80-falta.hook": hook("PostTransaction", ALL, "Package", ["prova"], "/usr/bin/nao-existe",
                                      "Depends = nao-instalado"),
        HOOKS + "90-ruim.hook": "[Trigger]\nOperation = Explodir\n",
    }
    guard = hook("PreTransaction", ["Remove"], "Package", ["prova"], "/usr/bin/bash -c 'echo H:guarda; exit 3'",
                 "AbortOnFail")
    return {
        "ganchos.pkg.tar": package("ganchos", "1-1", hooks,
                                   links={"etc/pacman.d/hooks/70-calado.hook": "/dev/null"}.items()),
        "prova-1.pkg.tar": package("prova", "1.0-1", {
            "usr/share/doc/fica.txt": "1", "usr/share/doc/sai.txt": "1", "usr/share/doc/x.oculto": "1"}, SCRIPT),
        "prova-2.pkg.tar.zst": package("prova", "1:2.0-1", {
            "usr/share/doc/fica.txt": "2", "usr/share/doc/chega.txt": "2"}, SCRIPT),
        "guarda.pkg.tar": package("guarda", "1-1", {HOOKS + "00-guarda.hook": guard}),
        "lento.pkg.tar": package("lento", "1-1", {"usr/share/lento": ""},
                                 "post_install() { echo S:lento; while :; do :; done; }\n"),
    }


def write(disk, commands):
    subprocess.run(["debugfs", "-w", "-f", "-", disk], input="\n".join(commands) + "\n", text=True,
                   check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def prepare(disk, work):
    commands = [f"mkdir /{d}" for d in ("usr", "usr/bin", "usr/lib", "lib64")]
    bash = shutil.which("bash")
    libraries = re.findall(r"(/\S+) \(0x", subprocess.run(["ldd", bash], capture_output=True, text=True,
                                                          check=True).stdout)
    for source, target in [(bash, "/usr/bin/bash")] + [
            (os.path.realpath(path), "/lib64/" + os.path.basename(path) if "ld-linux" in path
             else "/usr/lib/" + os.path.basename(path)) for path in libraries]:
        commands += [f"write {os.path.realpath(source)} {target}", f"sif {target} mode 0100755"]
    for name, data in packages().items():
        path = os.path.join(work, name)
        with open(path, "wb") as output:
            output.write(subprocess.run(["zstd", "-c"], input=data, capture_output=True, check=True).stdout
                         if name.endswith(".zst") else data)
        commands.append(f"write {path} {name}")
    write(disk, commands)


def run(guest, command):
    """Executa e devolve as linhas da saída."""
    guest.send(command + "\n")
    guest.expect(re.escape(command) + r"\r*\n")
    start = guest.position
    end = guest.expect("maiOs:.*# ", 60).start()
    return [line.strip("\r") for line in guest.log[start:end].decode("utf-8", "replace").split("\n")]


def scenario(guest):
    failures = checks = 0

    def check(output, marks, expected, ordered=True):
        nonlocal failures, checks
        checks += 1
        got = [line for line in output if line.startswith(marks)]
        if (got if ordered else sorted(got)) != (expected if ordered else sorted(expected)):
            failures += 1
            print("FALHOU pacman:\n  veio     %s\n  esperado %s\n  saida:\n    %s"
                  % (got, expected, "\n    ".join(output)))

    def contains(output, text, times=1):
        nonlocal failures, checks
        checks += 1
        if sum(text in line for line in output) != times:
            failures += 1
            print(f"FALHOU pacman: esperava {times}x {text!r}:\n    " + "\n    ".join(output))

    # Os hooks do próprio pacote valem já nesta transação; 70-calado está desligado em /etc.
    out = run(guest, "pacman -U ganchos.pkg.tar")
    check(out, ("H:", "P:", "K:", "A:", "S:"), [])
    contains(out, "hook invalido ignorado")
    out = run(guest, "pacman -U prova-1.pkg.tar")
    check(out, ("S:", "H:"), ["S:pre_install 1 1.0-1 [*]", "S:post_install 1 1.0-1 [fica.txt][sai.txt][x.oculto]",
                              "S:entrada <>", "H:novo  arquivo"])
    check(out, "P:", ["P:usr/share/doc/", "P:usr/share/doc/fica.txt", "P:usr/share/doc/sai.txt", "P:fim"], False)
    check(out, ("K:", "A:"), [])
    contains(out, "o hook precisa do pacote nao-instalado")
    # Sem apagar os antigos (pacman -U), mas os gatilhos seguem as listas dos pacotes.
    out = run(guest, "pacman -U prova-2.pkg.tar.zst")
    check(out, "S:", ["S:pre_upgrade 1:2.0-1 1.0-1 -1 [fica.txt][sai.txt][x.oculto]",
                      "S:post_upgrade 1:2.0-1 1.0-1 1 [chega.txt][fica.txt][sai.txt][x.oculto]"])
    contains(out, "o comando falhou (codigo 1)")
    check(out, "A:", ["A:usr/share/doc/sai.txt", "A:usr/share/doc/x.oculto", "A:fim"], False)
    check(out, "P:", ["P:usr/share/doc/", "P:usr/share/doc/fica.txt", "P:usr/share/doc/sai.txt",
                      "P:usr/share/doc/chega.txt", "P:fim"], False)
    check(out, ("K:", "H:"), ["H:novo  arquivo", "K:prova", "K:fim"])
    contains(run(guest, "pacman -Q prova"), "prova 1:2.0-1")
    # Um hook de pré-transação com AbortOnFail impede a remoção.
    run(guest, "pacman -U guarda.pkg.tar")
    out = run(guest, "pacman -R prova")
    check(out, ("H:", "S:", "P:"), ["H:guarda"])
    contains(out, "nada foi alterado")
    contains(run(guest, "pacman -Q prova"), "prova 1:2.0-1")
    run(guest, "pacman -R guarda")
    out = run(guest, "pacman -R prova")
    check(out, "S:", ["S:pre_remove 1:2.0-1 [chega.txt][fica.txt][sai.txt][x.oculto]",
                      "S:post_remove 1:2.0-1 [sai.txt][x.oculto]"])
    check(out, "A:", ["A:usr/share/doc/", "A:usr/share/doc/fica.txt", "A:usr/share/doc/chega.txt", "A:fim"], False)
    # --noscriptlet cala o .INSTALL, não os hooks.
    out = run(guest, "pacman -U --noscriptlet prova-1.pkg.tar")
    check(out, ("S:", "H:"), ["H:novo  arquivo"])
    # Ctrl+C encerra só o script.
    guest.send("pacman -U lento.pkg.tar\n")
    guest.expect("S:lento")
    guest.pause(0.3)
    guest.send("\x03")
    guest.expect(r"falhou \(codigo 130\)", 10)
    guest.expect("Pacote instalado: lento 1-1")
    guest.expect("maiOs:.*# ")
    # Não sobra nenhum arquivo temporário.
    out = run(guest, "run /usr/bin/bash -c 'echo\u0020/var/lib/pacman/.*'")
    contains(out, "/var/lib/pacman/.script", 0)
    checks += 3
    print(f"PACMAN: {failures} falhas em {checks} verificacoes")
    return failures != 0
