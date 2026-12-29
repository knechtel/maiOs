"""make disk-4k numa imagem pequena no formato antigo."""
import os
import pathlib
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
COPY = ROOT / "build/copy_disk"
OLD = "^has_journal,^metadata_csum,^64bit,extent,^flex_bg,^dir_index"


def run(*command):
    return subprocess.run([str(part) for part in command], capture_output=True, text=True)


@unittest.skipIf(run("pgrep", "-f", "^qemu-system-x86_64").returncode == 0, "o script recusa com um QEMU aberto")
class Disk4k(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.work = pathlib.Path(temporary.name)
        self.disk = self.work / "disco.img"
        tree = self.work / "raiz"
        (tree / "dir/sub").mkdir(parents=True)
        (tree / "dir/vazio").mkdir()
        (tree / "grande").mkdir()
        for number in range(1500):
            (tree / f"grande/arquivo-com-nome-comprido-{number}").write_text(str(number))
        (tree / "dir/dados").write_bytes(os.urandom(700_001))
        os.link(tree / "dir/dados", tree / "dir/sub/mesmo")
        with open(tree / "esparso", "wb") as sparse:
            sparse.seek(3_000_000)
            sparse.write(b"fim")
        (tree / "curto").symlink_to("dir/dados")
        (tree / "longo").symlink_to("x" * 200)
        os.mkfifo(tree / "fifo", 0o620)
        (tree / "programa").write_text("#!/bin/sh\n")
        (tree / "programa").chmod(0o4751)
        os.utime(tree / "programa", (1_111_111_111, 1_222_222_222))
        os.utime(tree / "dir", (1_111_111_111, 1_222_222_222))
        self.disk.touch()
        os.truncate(self.disk, 64 << 20)
        self.check("mke2fs", "-q", "-F", "-t", "ext4", "-b", "1024", "-O", OLD, "-d", tree, self.disk)
        self.check("debugfs", "-w", "-R", "set_inode_field programa uid 70000", self.disk)

    def check(self, *command):
        result = run(*command)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        return result.stdout

    def test_convert(self):
        before = self.disk.read_bytes()
        listing = self.check(COPY, self.disk)
        self.check(ROOT / "tools/disk-4k.sh", COPY, self.disk)
        self.assertEqual((self.work / "disco.img.antes-4k").read_bytes(), before)
        self.check("e2fsck", "-fn", self.disk)
        self.assertRegex(self.check("dumpe2fs", "-h", self.disk), r"Block size: +4096")
        self.assertEqual(sorted(self.check(COPY, self.disk).splitlines()), sorted(listing.splitlines()))
        # O debugfs, que não usa o driver do maiOS, vê o mesmo.
        stat = self.check("debugfs", "-R", "stat programa", self.disk)
        self.assertRegex(stat, r"Mode: +04751")
        self.assertRegex(stat, r"User: +70000")
        self.assertIn(f"mtime: 0x{1_222_222_222:08x}", stat)
        self.assertRegex(self.check("debugfs", "-R", "stat dir/dados", self.disk), r"Links: 2")
        self.assertRegex(self.check("debugfs", "-R", "stat esparso", self.disk), r"Blockcount: 8\b")
        for name in ("dir/sub/mesmo", "grande/arquivo-com-nome-comprido-1499"):
            self.check("debugfs", "-R", f"dump {name} {self.work}/saida", self.disk)
            self.assertEqual((self.work / "saida").read_bytes(), (self.work / "raiz" / name).read_bytes())
        # Repetir não faz nada.
        self.assertIn("ja tem", self.check(ROOT / "tools/disk-4k.sh", COPY, self.disk))

    def test_failure_keeps_disk(self):
        before = self.disk.read_bytes()
        broken = self.work / "copia"
        broken.write_text("#!/bin/sh\nexit 1\n")
        broken.chmod(0o755)
        self.assertNotEqual(run(ROOT / "tools/disk-4k.sh", broken, self.disk).returncode, 0)
        self.assertEqual(self.disk.read_bytes(), before)
        self.assertEqual([p.name for p in self.work.iterdir() if p.name.startswith("disco")], ["disco.img"])


if __name__ == "__main__":
    unittest.main()
