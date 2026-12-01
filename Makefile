CC = gcc
AS = gcc
LD = ld
AR = ar
CFLAGS = -m64 -march=x86-64 -mno-red-zone -std=c11 -ffreestanding -fno-pie -fno-stack-protector \
         -fno-asynchronous-unwind-tables -Wall -Wextra -O2
# Keep compiler temporaries on the project filesystem instead of the often
# quota-limited system /tmp (GCC and the assembler honor TMPDIR).
export TMPDIR := $(CURDIR)/build/tmp
BEARSSL_CFLAGS = -m64 -march=x86-64 -mno-red-zone -std=c99 -ffreestanding -fno-pie \
                 -fno-stack-protector -fno-builtin -Os -Ithird_party/bearssl/port \
                 -Ithird_party/bearssl/inc \
                 -Ithird_party/bearssl/src -DBR_USE_URANDOM=0 -DBR_USE_UNIX_TIME=0
ASFLAGS = -m64 -ffreestanding -fno-pie
LDFLAGS = -m elf_x86_64 -T linker.ld
BEARSSL_SOURCES := $(shell find third_party/bearssl/src -name '*.c')
BEARSSL_OBJECTS := $(patsubst third_party/bearssl/src/%.c,build/bearssl/%.o,$(BEARSSL_SOURCES))
MICROPYTHON_PORT = third_party/micropython/ports/maios
MICROPYTHON_LIBRARY = $(MICROPYTHON_PORT)/build/libmicropython-maios.a
MICROPYTHON_GIT_TAG = v1.30.0-preview
MICROPYTHON_GIT_HASH = c1c4e7b
CPYTHON_PORT = third_party/cpython/ports/maios
CPYTHON_BUILD = build/cpython-maios-x86_64
CPYTHON_SYSROOT = $(CURDIR)/$(CPYTHON_PORT)/sysroot
CPYTHON_CC = $(CC) -m64
CPYTHON_CFLAGS = -m64 -march=x86-64 -mno-red-zone -O2 -ffreestanding -fno-pie -fno-stack-protector -I$(CURDIR)/third_party/sqlite
CPYTHON_STAMP = $(CPYTHON_BUILD)/.configured
CPYTHON_ARCHIVE = $(CPYTHON_BUILD)/libpython3.11.a
CPYTHON_RUNTIME = $(CPYTHON_BUILD)/libmaiosrt.a
CPYTHON_ADAPTER = $(CPYTHON_BUILD)/cpython_port.o
CPYTHON_HOST_BUILD = build/cpython-freeze-host
CPYTHON_HOST_STAMP = $(CPYTHON_HOST_BUILD)/.configured
CPYTHON_FREEZER = $(abspath $(CPYTHON_HOST_BUILD)/Programs/_freeze_module)
CPYTHON_RUNTIME_SOURCES = $(wildcard $(CPYTHON_PORT)/runtime/*.c) $(wildcard third_party/micropython/lib/libm_dbl/*.c)
CPYTHON_LIBGCC = $(shell $(CC) -m64 -print-libgcc-file-name)
CPYTHON_KERNEL_OBJECT = build/cpython-kernel.o
PYTHON_STDLIB_ZIP = build/python311.zip
PYTHON311 ?= python3.11
PYTHON_WHEELS := $(wildcard third_party/django_wheels/*.whl)
KERNEL_IMAGE ?= kernel-cpython.elf
DROPBEAR_VERSION = 2026.94
DROPBEAR_ARCHIVE = vendor/dropbear-$(DROPBEAR_VERSION).tar.bz2
DROPBEAR_SOURCE = $(CURDIR)/build/dropbear-$(DROPBEAR_VERSION)
DROPBEAR_BUILD = $(CURDIR)/build/dropbear-build
DROPBEAR_BINARY = $(DROPBEAR_BUILD)/ssh-server
DROPBEAR_OBJECT = $(DROPBEAR_BUILD)/ssh_server.o
SSH_SHELL_BINARY = $(CURDIR)/build/maios-ssh-shell
SSH_SHELL_OBJECT = $(CURDIR)/build/maios_ssh_shell.o
MAIOS_DISK ?= ext4-2g.recuperada.img
GRUB_ISO = maios-grub.iso
GRUB_ISO_ROOT = build/grub/iso
ARCH_STAMP = build/x86_64.stamp
# Prefer hardware virtualization when the host exposes KVM; QEMU falls back
# to software emulation if KVM is unavailable. Override with QEMU_ACCEL=tcg.
QEMU_ACCEL ?= kvm
QEMU_ACCEL_FLAGS = -accel $(QEMU_ACCEL) $(if $(filter kvm,$(QEMU_ACCEL)),-accel tcg,)
QEMU_DISPLAY_FLAGS ?= -display gtk,zoom-to-fit=off

.PHONY: all run run-grub run-pvh grub-iso clean micropython-force install-python-stdlib

all: $(KERNEL_IMAGE)

$(TMPDIR)/.ready:
	@mkdir -p $(dir $@)
	@touch $@

$(ARCH_STAMP): $(TMPDIR)/.ready
	@mkdir -p $(dir $@) $(TMPDIR)
	@touch $@

$(KERNEL_IMAGE) kernel.elf: boot.o scheduler.o linux_compat.o linux_socket.o linux_pty.o linux_elf.o linux_fs.o memory.o archpkg.o archrepo.o zstd.o $(CPYTHON_KERNEL_OBJECT) terminal_auth.o build/login_screen.o build/platform_power.o $(DROPBEAR_OBJECT) $(SSH_SHELL_OBJECT) pacman.o gitpack.o ext4.o virtio_blk.o e1000.o net.o https.o https_roots.o freestanding.o libbearssl-maios.a $(CPYTHON_ARCHIVE) $(CPYTHON_RUNTIME) $(CPYTHON_ADAPTER) linker.ld
	$(LD) $(LDFLAGS) -o $@ boot.o scheduler.o linux_compat.o linux_socket.o linux_pty.o linux_elf.o linux_fs.o memory.o archpkg.o archrepo.o zstd.o $(CPYTHON_KERNEL_OBJECT) terminal_auth.o build/login_screen.o build/platform_power.o $(DROPBEAR_OBJECT) $(SSH_SHELL_OBJECT) pacman.o gitpack.o ext4.o virtio_blk.o e1000.o net.o https.o https_roots.o freestanding.o libbearssl-maios.a $(CPYTHON_ADAPTER) $(CPYTHON_ARCHIVE) $(CPYTHON_RUNTIME) $(CPYTHON_LIBGCC)

kernel-pvh.elf: boot.o scheduler.o linux_compat.o linux_socket.o linux_pty.o linux_elf.o linux_fs.o memory.o archpkg.o archrepo.o zstd.o $(CPYTHON_KERNEL_OBJECT) terminal_auth.o build/login_screen.o build/platform_power.o $(DROPBEAR_OBJECT) $(SSH_SHELL_OBJECT) pacman.o gitpack.o ext4.o virtio_blk.o e1000.o net.o https.o https_roots.o freestanding.o libbearssl-maios.a $(CPYTHON_ARCHIVE) $(CPYTHON_RUNTIME) $(CPYTHON_ADAPTER) linker-pvh.ld
	$(LD) -m elf_x86_64 -T linker-pvh.ld -o $@ boot.o scheduler.o linux_compat.o linux_socket.o linux_pty.o linux_elf.o linux_fs.o memory.o archpkg.o archrepo.o zstd.o $(CPYTHON_KERNEL_OBJECT) terminal_auth.o build/login_screen.o build/platform_power.o $(DROPBEAR_OBJECT) $(SSH_SHELL_OBJECT) pacman.o gitpack.o ext4.o virtio_blk.o e1000.o net.o https.o https_roots.o freestanding.o libbearssl-maios.a $(CPYTHON_ADAPTER) $(CPYTHON_ARCHIVE) $(CPYTHON_RUNTIME) $(CPYTHON_LIBGCC)

virtio_blk.o: virtio_blk.c virtio_blk.h $(ARCH_STAMP)
	$(CC) $(CFLAGS) -c $< -o $@

archpkg.o: archpkg.c archpkg.h ext4.h $(ARCH_STAMP)
	$(CC) $(CFLAGS) -Ithird_party/zstd -c $< -o $@

archrepo.o: archrepo.c archrepo.h archpkg.h pacman.h net.h ext4.h $(ARCH_STAMP)
	$(CC) $(CFLAGS) -c $< -o $@

zstd.o: third_party/zstd/zstddeclib.c third_party/zstd/zstd.h third_party/zstd/zstd_errors.h $(ARCH_STAMP)
	$(CC) $(CFLAGS) -fno-builtin -Ithird_party/zstd -c $< -o $@

boot.o: boot.s $(ARCH_STAMP)
	$(AS) $(ASFLAGS) -c $< -o $@

scheduler.o: scheduler.c scheduler.h linux_compat.h memory.h $(ARCH_STAMP)
	$(CC) $(CFLAGS) -c $< -o $@

pacman.o: pacman.c pacman.h archpkg.h ext4.h $(ARCH_STAMP)
	$(CC) $(CFLAGS) -c $< -o $@

linux_compat.o: linux_compat.c linux_compat.h linux_fs.h linux_socket.h linux_pty.h $(ARCH_STAMP)
	$(CC) $(CFLAGS) -c $< -o $@

linux_socket.o: linux_socket.c linux_socket.h memory.h net.h scheduler.h $(ARCH_STAMP)
	$(CC) $(CFLAGS) -c $< -o $@

linux_pty.o: linux_pty.c linux_pty.h memory.h scheduler.h $(ARCH_STAMP)
	$(CC) $(CFLAGS) -c $< -o $@

$(DROPBEAR_SOURCE)/.ready: $(DROPBEAR_ARCHIVE)
	@mkdir -p build
	tar -xjf $(DROPBEAR_ARCHIVE) -C build
	@touch $@

$(DROPBEAR_SOURCE)/.maios-patched: $(DROPBEAR_SOURCE)/.ready vendor/patch_dropbear_maios.py
	python3 vendor/patch_dropbear_maios.py $(DROPBEAR_SOURCE)/src
	@touch $@

$(DROPBEAR_BUILD)/.configured: $(DROPBEAR_SOURCE)/.maios-patched vendor/dropbear-maios-options.h
	@mkdir -p $(DROPBEAR_BUILD)
	cp vendor/dropbear-maios-options.h $(DROPBEAR_BUILD)/localoptions.h
	cd $(DROPBEAR_BUILD) && ac_cv_func_crypt=no ac_cv_lib_crypt_crypt=no $(DROPBEAR_SOURCE)/configure --enable-static --disable-zlib --disable-syslog --disable-lastlog --disable-utmp --disable-utmpx --disable-wtmp --disable-wtmpx --disable-shadow --disable-pam
	@touch $@

$(DROPBEAR_BUILD)/dropbear: $(DROPBEAR_BUILD)/.configured Makefile
	$(MAKE) -C $(DROPBEAR_BUILD) PROGRAMS=dropbear LDFLAGS=-static-pie

$(DROPBEAR_BINARY): $(DROPBEAR_BUILD)/dropbear
	cp $< $@

$(DROPBEAR_OBJECT): $(DROPBEAR_BINARY)
	cd $(DROPBEAR_BUILD) && objcopy -I binary -O elf64-x86-64 -B i386:x86-64 ssh-server ssh_server.o

$(SSH_SHELL_BINARY): maios_ssh_shell.c linux_compat.h
	@mkdir -p $(dir $@)
	$(CC) -m64 -march=x86-64 -mcmodel=large -mno-red-zone -Os -ffreestanding -fno-pie -fno-stack-protector -nostdlib -static -no-pie -Wl,-Ttext-segment=0x4000400000 -Wl,-e,_start -Wl,--build-id=none -o $@ $<

$(SSH_SHELL_OBJECT): $(SSH_SHELL_BINARY)
	cd build && objcopy -I binary -O elf64-x86-64 -B i386:x86-64 maios-ssh-shell maios_ssh_shell.o

linux_elf.o: linux_elf.c linux_elf.h linux_compat.h memory.h ext4.h $(ARCH_STAMP)
	$(CC) $(CFLAGS) -c $< -o $@

linux_fs.o: linux_fs.c linux_fs.h linux_pty.h ext4.h memory.h $(ARCH_STAMP)
	$(CC) $(CFLAGS) -c $< -o $@

memory.o: memory.c memory.h $(ARCH_STAMP)
	$(CC) $(CFLAGS) -c $< -o $@

kernel.o: kernel.c terminal_auth.h login_screen.h platform_power.h third_party/cpython/ports/maios/cpython_port.h scheduler.h pacman.h archrepo.h memory.h linux_elf.h linux_compat.h virtio_blk.h $(ARCH_STAMP)
	$(CC) $(CFLAGS) -I$(CPYTHON_PORT) -c $< -o $@

$(CPYTHON_KERNEL_OBJECT): kernel.c terminal_auth.h login_screen.h platform_power.h third_party/cpython/ports/maios/cpython_port.h scheduler.h pacman.h archpkg.h archrepo.h memory.h linux_elf.h linux_compat.h virtio_blk.h $(ARCH_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -I$(CPYTHON_PORT) -c $< -o $@

build/login_screen.o: login_screen.c login_screen.h assets/login-font.bin assets/login-logo-font.bin $(ARCH_STAMP)
	$(CC) $(CFLAGS) -c $< -o $@

build/platform_power.o: platform_power.c platform_power.h $(ARCH_STAMP)
	$(CC) $(CFLAGS) -c $< -o $@

terminal_auth.o: terminal_auth.c terminal_auth.h ext4.h $(ARCH_STAMP)
	$(CC) $(CFLAGS) -Ithird_party/bearssl/inc -c $< -o $@

$(CPYTHON_STAMP): $(CPYTHON_PORT)/Makefile $(CPYTHON_PORT)/config.site $(CPYTHON_PORT)/Modules.Setup.local.example third_party/cpython/Include/patchlevel.h third_party/cpython/config.sub third_party/cpython/configure third_party/cpython/configure.ac third_party/cpython/Makefile.pre.in third_party/cpython/Tools/scripts/freeze_modules.py
	$(MAKE) -C $(CPYTHON_PORT) configure CC='$(CPYTHON_CC)' CFLAGS='$(CPYTHON_CFLAGS)' SYSROOT='$(CPYTHON_SYSROOT)' BUILD_DIR='$(abspath $(CPYTHON_BUILD))'
	printf '%s\n' '_sqlite3 _sqlite/blob.c _sqlite/connection.c _sqlite/cursor.c _sqlite/microprotocols.c _sqlite/module.c _sqlite/prepare_protocol.c _sqlite/row.c _sqlite/statement.c _sqlite/util.c ../../../third_party/sqlite/sqlite3_maios.c ../../../third_party/sqlite/maios_vfs.c' >> $(CPYTHON_BUILD)/Modules/Setup.local
	@touch $@

$(CPYTHON_HOST_STAMP): third_party/cpython/Include/patchlevel.h third_party/cpython/config.sub third_party/cpython/configure third_party/cpython/configure.ac third_party/cpython/Makefile.pre.in
	@mkdir -p $(CPYTHON_HOST_BUILD)
	cd $(CPYTHON_HOST_BUILD) && ../../third_party/cpython/configure --without-ensurepip
	@touch $@

$(CPYTHON_FREEZER): $(CPYTHON_HOST_STAMP)
	$(MAKE) -C $(CPYTHON_HOST_BUILD) -j2 Programs/_freeze_module

$(CPYTHON_ARCHIVE): $(CPYTHON_STAMP) $(CPYTHON_FREEZER) third_party/cpython/Include/patchlevel.h third_party/cpython/Include/pyport.h third_party/cpython/Python/pylifecycle.c third_party/cpython/Python/frozen.c third_party/cpython/Objects/typeobject.c third_party/cpython/Lib/json/__init__.py third_party/cpython/Lib/json/decoder.py third_party/cpython/Lib/json/encoder.py third_party/cpython/Lib/json/scanner.py third_party/cpython/Lib/re/__init__.py third_party/cpython/Lib/re/_compiler.py third_party/cpython/Lib/re/_parser.py third_party/cpython/Lib/re/_constants.py third_party/cpython/Lib/enum.py third_party/cpython/Lib/copyreg.py third_party/cpython/Lib/select.py third_party/cpython/Lib/subprocess.py third_party/cpython/Modules/_json.c third_party/cpython/Modules/arraymodule.c third_party/cpython/Modules/clinic/arraymodule.c.h $(CPYTHON_PORT)/Modules.Setup.local.example $(CPYTHON_PORT)/maios_signal.c $(CPYTHON_PORT)/webserver.c $(CPYTHON_PORT)/maiosposix.c $(CPYTHON_PORT)/maiosfs.c $(CPYTHON_PORT)/maios_time.c third_party/sqlite/sqlite3_maios.c third_party/sqlite/sqlite3.c third_party/sqlite/sqlite3.h third_party/sqlite/maios_vfs.c
	cp $(CPYTHON_PORT)/Modules.Setup.local.example $(CPYTHON_BUILD)/Modules/Setup.local
	printf '%s\n' '_sqlite3 _sqlite/blob.c _sqlite/connection.c _sqlite/cursor.c _sqlite/microprotocols.c _sqlite/module.c _sqlite/prepare_protocol.c _sqlite/row.c _sqlite/statement.c _sqlite/util.c ../../../third_party/sqlite/sqlite3_maios.c ../../../third_party/sqlite/maios_vfs.c' >> $(CPYTHON_BUILD)/Modules/Setup.local
	$(MAKE) -C $(CPYTHON_PORT) core BUILD_DIR='$(abspath $(CPYTHON_BUILD))' FREEZE_MODULE='$(CPYTHON_FREEZER)'

$(PYTHON_STDLIB_ZIP): tools/package_python_stdlib.py third_party/cpython/Include/patchlevel.h third_party/cpython/Lib/hashlib.py third_party/cpython/Lib/select.py third_party/cpython/Lib/subprocess.py third_party/cpython/Lib/maios_wsgi.py third_party/cpython/ports/maios/stdlib/maios_django_admin.py third_party/cpython/ports/maios/stdlib/socket.py third_party/cpython/ports/maios/stdlib/zlib.py third_party/cpython/ports/maios/stdlib/_sysconfigdata__maios_.py $(PYTHON_WHEELS)
	$(PYTHON311) tools/package_python_stdlib.py third_party/cpython/Lib $@ $(PYTHON_WHEELS) --overlay third_party/cpython/ports/maios/stdlib

$(CPYTHON_RUNTIME): $(CPYTHON_STAMP) $(CPYTHON_PORT)/Makefile $(CPYTHON_RUNTIME_SOURCES)
	$(MAKE) -C $(CPYTHON_PORT) runtime CC='$(CPYTHON_CC)' CFLAGS='$(CPYTHON_CFLAGS)' SYSROOT='$(CPYTHON_SYSROOT)' BUILD_DIR='$(abspath $(CPYTHON_BUILD))'

$(CPYTHON_ADAPTER): $(CPYTHON_STAMP) $(CPYTHON_PORT)/cpython_port.c $(CPYTHON_PORT)/cpython_port.h
	$(MAKE) -C $(CPYTHON_PORT) adapter CC='$(CPYTHON_CC)' CFLAGS='$(CPYTHON_CFLAGS)' SYSROOT='$(CPYTHON_SYSROOT)' BUILD_DIR='$(abspath $(CPYTHON_BUILD))'

$(MICROPYTHON_LIBRARY): micropython-force
	MICROPY_GIT_TAG=$(MICROPYTHON_GIT_TAG) MICROPY_GIT_HASH=$(MICROPYTHON_GIT_HASH) $(MAKE) -C $(MICROPYTHON_PORT)

micropython-force:

gitpack.o: gitpack.c gitpack.h ext4.h third_party/bearssl/inc/bearssl.h $(ARCH_STAMP)
	$(CC) $(CFLAGS) -Ithird_party/bearssl/port -Ithird_party/bearssl/inc -c $< -o $@

ext4.o: ext4.c ext4.h scheduler.h $(ARCH_STAMP)
	$(CC) $(CFLAGS) -c $< -o $@

e1000.o: e1000.c e1000.h $(ARCH_STAMP)
	$(CC) $(CFLAGS) -c $< -o $@

net.o: net.c net.h e1000.h scheduler.h $(ARCH_STAMP)
	$(CC) $(CFLAGS) -c $< -o $@

https.o: https.c net.h third_party/bearssl/inc/bearssl.h $(ARCH_STAMP)
	$(CC) $(CFLAGS) -Ithird_party/bearssl/port -Ithird_party/bearssl/inc -c $< -o $@

https_roots.o: https_roots.c third_party/bearssl/inc/bearssl.h $(ARCH_STAMP)
	$(CC) $(CFLAGS) -Ithird_party/bearssl/port -Ithird_party/bearssl/inc -c $< -o $@

freestanding.o: freestanding.c $(ARCH_STAMP)
	$(CC) $(CFLAGS) -fno-builtin -c $< -o $@

build/bearssl/%.o: third_party/bearssl/src/%.c $(ARCH_STAMP)
	mkdir -p $(dir $@)
	$(CC) $(BEARSSL_CFLAGS) -c $< -o $@

libbearssl-maios.a: $(BEARSSL_OBJECTS)
	$(AR) rcs $@ $(BEARSSL_OBJECTS)

disk.img:
	truncate -s 1M disk.img

ext4-2g.img:
	truncate -s 2G ext4-2g.img
	mke2fs -q -F -t ext4 -b 1024 -O ^has_journal,^metadata_csum,^64bit,^extent,^flex_bg,^dir_index ext4-2g.img

install-python-stdlib: ext4-2g.img $(PYTHON_STDLIB_ZIP)
	python3 tools/install_python_stdlib.py ext4-2g.img $(PYTHON_STDLIB_ZIP)

run: run-grub

run-pvh: kernel-pvh.elf $(MAIOS_DISK)
	qemu-system-x86_64 $(QEMU_ACCEL_FLAGS) $(QEMU_DISPLAY_FLAGS) -m 4096M -cpu max -k pt-br -kernel kernel-pvh.elf -drive if=none,id=maiosdisk,file=$(MAIOS_DISK),format=raw -device virtio-blk-pci,drive=maiosdisk,disable-modern=on -nic user,model=e1000,hostfwd=tcp:127.0.0.1:8070-:8070,hostfwd=tcp:127.0.0.1:2222-:22 -serial stdio -no-reboot

grub-iso: $(KERNEL_IMAGE) grub/grub.cfg
	command -v grub-mkrescue >/dev/null || { echo "Falta grub-mkrescue. No Arch: sudo pacman -S grub xorriso mtools; no Debian/Ubuntu: sudo apt install grub-pc-bin grub-common xorriso mtools."; exit 1; }
	command -v grub-file >/dev/null || { echo "Falta grub-file. No Arch: sudo pacman -S grub; no Debian/Ubuntu: sudo apt install grub-common."; exit 1; }
	command -v xorriso >/dev/null || { echo "Falta xorriso. No Arch: sudo pacman -S xorriso; no Debian/Ubuntu: sudo apt install xorriso."; exit 1; }
	command -v mformat >/dev/null || { echo "Falta mformat. No Arch: sudo pacman -S mtools; no Debian/Ubuntu: sudo apt install mtools."; exit 1; }
	grub-file --is-x86-multiboot $(KERNEL_IMAGE)
	mkdir -p $(GRUB_ISO_ROOT)/boot/grub
	cp $(KERNEL_IMAGE) $(GRUB_ISO_ROOT)/boot/kernel.elf
	cp grub/grub.cfg $(GRUB_ISO_ROOT)/boot/grub/grub.cfg
	grub-mkrescue -o $(GRUB_ISO) $(GRUB_ISO_ROOT)

run-grub: grub-iso $(MAIOS_DISK)
	qemu-system-x86_64 $(QEMU_ACCEL_FLAGS) $(QEMU_DISPLAY_FLAGS) -m 4096M -cpu max -k pt-br -cdrom $(GRUB_ISO) -boot d -drive if=none,id=maiosdisk,file=$(MAIOS_DISK),format=raw -device virtio-blk-pci,drive=maiosdisk,disable-modern=on -nic user,model=e1000,hostfwd=tcp:127.0.0.1:8070-:8070,hostfwd=tcp:127.0.0.1:2222-:22 -serial stdio -no-reboot

clean:
	rm -f boot.o scheduler.o kernel.o terminal_auth.o build/login_screen.o build/platform_power.o pacman.o archpkg.o archrepo.o zstd.o linux_compat.o linux_socket.o linux_pty.o linux_elf.o linux_fs.o memory.o gitpack.o ext4.o virtio_blk.o e1000.o net.o https.o https_roots.o freestanding.o libbearssl-maios.a kernel.elf kernel-cpython.elf kernel-pvh.elf $(GRUB_ISO)
	rm -rf build/bearssl
	rm -f $(ARCH_STAMP)
	rm -rf $(CPYTHON_BUILD)
	$(MAKE) -C $(MICROPYTHON_PORT) clean
