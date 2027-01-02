CC = gcc
AS = gcc
LD = ld
AR = ar
# O gcc do Ubuntu liga _FORTIFY_SOURCE sozinho e passa a chamar __memcpy_chk e
# afins, que só existem na glibc.
NO_FORTIFY = -U_FORTIFY_SOURCE
CFLAGS = -m64 -march=x86-64 -mno-red-zone -std=c11 -ffreestanding -fno-pie -fno-stack-protector \
         -fno-asynchronous-unwind-tables -Wall -Wextra -O2 $(NO_FORTIFY)
# Keep compiler temporaries on the project filesystem instead of the often
# quota-limited system /tmp (GCC and the assembler honor TMPDIR).
export TMPDIR := $(CURDIR)/build/tmp
BEARSSL_CFLAGS = -m64 -march=x86-64 -mno-red-zone -std=c99 -ffreestanding -fno-pie \
                 -fno-stack-protector -fno-builtin -Os -Ithird_party/bearssl/port \
                 -Ithird_party/bearssl/inc \
                 -Ithird_party/bearssl/src -DBR_USE_URANDOM=0 -DBR_USE_UNIX_TIME=0
ASFLAGS = -m64 -ffreestanding -fno-pie
# Layout do projeto:
#   src/arch/x86_64  boot.s, linker scripts e grub.cfg
#   src/kernel       núcleo (kernel.c, scheduler, memória, energia, libc freestanding)
#   src/shell        terminal: linha de comando e um cmd_*.c por família de comandos
#   src/ui           console, teclado, login e desktop (gui_*.c)
#   src/{fs,net,linux,packages}  subsistemas
#   include/         cabeçalhos públicos usados também pelos ports em third_party
#   images/          imagens de disco ext4 (não versionadas)
#   build/           todas as saídas de compilação (objetos, kernels, ISO)
ARCH_DIR = src/arch/x86_64
OBJ_DIR = build/maios
LINKER_SCRIPT = $(ARCH_DIR)/linker.ld
LINKER_SCRIPT_PVH = $(ARCH_DIR)/linker-pvh.ld
LDFLAGS = -m elf_x86_64 -T $(LINKER_SCRIPT)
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
CPYTHON_CFLAGS = -m64 -march=x86-64 -mno-red-zone -O2 $(NO_FORTIFY) -ffreestanding -fno-pie -fno-stack-protector -I$(CURDIR)/include -I$(CURDIR)/third_party/sqlite
CPYTHON_STAMP = $(CPYTHON_BUILD)/.configured
CPYTHON_ARCHIVE = $(CPYTHON_BUILD)/libpython3.11.a
CPYTHON_RUNTIME = $(CPYTHON_BUILD)/libmaiosrt.a
CPYTHON_ADAPTER = $(CPYTHON_BUILD)/cpython_port.o
CPYTHON_HOST_BUILD = build/cpython-freeze-host
CPYTHON_HOST_STAMP = $(CPYTHON_HOST_BUILD)/.configured
CPYTHON_FREEZER = $(abspath $(CPYTHON_HOST_BUILD)/Programs/_freeze_module)
CPYTHON_RUNTIME_SOURCES = $(wildcard $(CPYTHON_PORT)/runtime/*.c) $(wildcard third_party/micropython/lib/libm_dbl/*.c)
# Objetos do CPython que usam include/ext4.h. O make do CPython não sabe desse
# cabeçalho: sem recompilá-los quando ele muda, o kernel e o CPython discordam
# do tamanho de ext4_entry_t e listar um diretório corrompe a pilha.
CPYTHON_EXT4_OBJECTS = $(CPYTHON_BUILD)/ports/maios/maiosposix.o $(CPYTHON_BUILD)/ports/maios/maiosfs.o \
	$(CPYTHON_BUILD)/ports/maios/webserver.o $(CPYTHON_BUILD)/ports/maios/maios_signal.o \
	$(CPYTHON_BUILD)/ports/maios/maios_time.o third_party/sqlite/maios_vfs.o third_party/sqlite/sqlite3_maios.o
CPYTHON_LIBGCC = $(shell $(CC) -m64 -print-libgcc-file-name)
PYTHON_STDLIB_ZIP = build/python311.zip
PYTHON311 ?= python3.11
PYTHON_WHEELS := $(wildcard third_party/django_wheels/*.whl)
KERNEL_IMAGE ?= build/kernel-cpython.elf
KERNEL_PVH_IMAGE = build/kernel-pvh.elf
BEARSSL_LIBRARY = build/libbearssl-maios.a
ZSTD_OBJECT = build/zstd.o
DROPBEAR_VERSION = 2026.94
DROPBEAR_ARCHIVE = vendor/dropbear-$(DROPBEAR_VERSION).tar.bz2
DROPBEAR_SOURCE = $(CURDIR)/build/dropbear-$(DROPBEAR_VERSION)
DROPBEAR_BUILD = $(CURDIR)/build/dropbear-build
DROPBEAR_BINARY = $(DROPBEAR_BUILD)/ssh-server
DROPBEAR_OBJECT = $(DROPBEAR_BUILD)/ssh_server.o
SSH_SHELL_BINARY = $(CURDIR)/build/maios-ssh-shell
SSH_SHELL_OBJECT = $(CURDIR)/build/maios_ssh_shell.o
IMAGES_DIR = images
# Disco do sistema: imagem de 5 GiB criada a partir da de 2 GiB (make disk).
# Para usar outra: make run-grub MAIOS_DISK=images/ext4-2g.netsurf.img
MAIOS_DISK_SIZE ?= 5G
MAIOS_DISK ?= $(IMAGES_DIR)/ext4-5g.img
MAIOS_DISK_SOURCE ?= $(IMAGES_DIR)/ext4-2g.netsurf.img
BLANK_DISK = $(IMAGES_DIR)/ext4-2g.img
FIREFOX_VERSION = 161.0.1
FIREFOX_ARCHIVE ?= build/firefox-$(FIREFOX_VERSION).tar.xz
FIREFOX_ARCHIVE_URL = https://archive.mozilla.org/pub/firefox/releases/$(FIREFOX_VERSION)/linux-x86_64/en-US/firefox-$(FIREFOX_VERSION).tar.xz
FIREFOX_PIXBUF_ARCHIVE = build/gdk-pixbuf-2.44.8.tar.xz
FIREFOX_PACKAGE = build/firefox-maios-161.0.1-1-x86_64.pkg.tar.zst
# gcc do Arch recompilado com executáveis PIE (o do Arch não carrega no maiOS).
GCC_PIE_NAME = gcc-16.2.1+r23+gd564253eb6c8-1-x86_64.pkg.tar.zst
GCC_PIE_PACKAGE = build/gcc-pie/$(GCC_PIE_NAME)
GRUB_ISO = build/maios-grub.iso
GRUB_CFG = $(ARCH_DIR)/grub.cfg
GRUB_ISO_ROOT = build/grub/iso
ARCH_STAMP = build/x86_64.stamp
# Prefer hardware virtualization when the host exposes KVM; QEMU falls back
# to software emulation if KVM is unavailable. Override with QEMU_ACCEL=tcg.
QEMU_ACCEL ?= kvm
QEMU_ACCEL_FLAGS = -accel $(QEMU_ACCEL) $(if $(filter kvm,$(QEMU_ACCEL)),-accel tcg,)
# zoom-to-fit scales the guest screen to the window: a 1920x1080 guest does not
# fit 1:1 on HiDPI hosts, and an oversized window makes the absolute pointer jitter.
QEMU_DISPLAY_FLAGS ?= -display gtk,zoom-to-fit=on
# Número de CPUs da VM: o BSP roda o escalonador e os APs são acordados via
# INIT/SIPI. Use QEMU_SMP=1 para testar o caminho de uma CPU só.
QEMU_SMP ?= 4

.PHONY: all run run-grub run-pvh grub-iso clean micropython-force install-python-stdlib firefox-package firefox-stage gcc-package gcc-stage gcc-install disk disk-4k journal extents test boot-test guest-test

all: $(KERNEL_IMAGE)

$(TMPDIR)/.ready:
	@mkdir -p $(dir $@)
	@touch $@

$(ARCH_STAMP): $(TMPDIR)/.ready
	@mkdir -p $(dir $@) $(TMPDIR)
	@touch $@

MAIOS_CPPFLAGS = -Iinclude -Isrc/kernel -Isrc/net -Isrc/fs -Isrc/linux -Isrc/packages -Isrc/ui -Isrc/shell
KERNEL_OBJECTS = \
    $(OBJ_DIR)/arch/x86_64/boot.o $(OBJ_DIR)/arch/x86_64/ap_trampoline.o \
    $(OBJ_DIR)/kernel/scheduler.o $(OBJ_DIR)/kernel/memory.o $(OBJ_DIR)/kernel/platform_power.o \
    $(OBJ_DIR)/kernel/apic.o $(OBJ_DIR)/kernel/acpi.o $(OBJ_DIR)/kernel/smp.o $(OBJ_DIR)/kernel/klock.o $(OBJ_DIR)/kernel/percpu.o $(OBJ_DIR)/kernel/tlb.o $(OBJ_DIR)/kernel/fslock.o $(OBJ_DIR)/kernel/ioapic.o \
    $(OBJ_DIR)/kernel/kernel.o $(OBJ_DIR)/kernel/rtc.o \
    $(addprefix $(OBJ_DIR)/shell/,shell.o autocomplete.o run.o text.o cmd_files.o cmd_git.o cmd_https.o cmd_net.o \
        cmd_pacman.o cmd_python.o cmd_ssh.o cmd_system.o) \
    $(addprefix $(OBJ_DIR)/ui/,console.o ansi.o keyboard.o login.o desktop.o gui_draw.o gui_terminal.o gui_mouse.o \
        gui_files.o gui_apps.o gui_browser.o gui_dock.o gui_tiling.o gui_config.o gui_clipboard.o) \
    $(OBJ_DIR)/linux/linux_compat.o $(OBJ_DIR)/linux/linux_socket.o $(OBJ_DIR)/linux/linux_pty.o \
    $(OBJ_DIR)/linux/linux_memfd.o $(OBJ_DIR)/linux/linux_tmpfs.o $(OBJ_DIR)/linux/linux_elf.o \
    $(OBJ_DIR)/linux/linux_fs.o $(OBJ_DIR)/linux/linux_signal.o $(OBJ_DIR)/linux/linux_job.o $(OBJ_DIR)/linux/linux_object.o $(OBJ_DIR)/linux/linux_proc.o \
    $(OBJ_DIR)/packages/archpkg.o $(OBJ_DIR)/packages/archrepo.o $(OBJ_DIR)/packages/pacman.o \
    $(OBJ_DIR)/packages/transaction.o \
    $(OBJ_DIR)/packages/gitpack.o $(OBJ_DIR)/packages/syncdb.o \
    $(OBJ_DIR)/ui/terminal_auth.o $(OBJ_DIR)/ui/login_screen.o $(OBJ_DIR)/ui/desktop_theme.o \
    $(OBJ_DIR)/fs/ext4.o $(OBJ_DIR)/fs/journal.o $(OBJ_DIR)/fs/crc32c.o $(OBJ_DIR)/fs/virtio_blk.o \
    $(OBJ_DIR)/net/e1000.o $(OBJ_DIR)/net/net.o $(OBJ_DIR)/net/netsock.o $(OBJ_DIR)/net/netthread.o \
    $(OBJ_DIR)/net/https.o $(OBJ_DIR)/net/https_roots.o \
    $(DROPBEAR_OBJECT) $(SSH_SHELL_OBJECT) \
    $(ZSTD_OBJECT) $(OBJ_DIR)/kernel/freestanding.o $(BEARSSL_LIBRARY)
MAIOS_C_OBJECTS = $(filter-out $(OBJ_DIR)/arch/%,$(filter $(OBJ_DIR)/%.o,$(KERNEL_OBJECTS)))
KERNEL_LIBRARIES = $(CPYTHON_ADAPTER) $(CPYTHON_ARCHIVE) $(CPYTHON_RUNTIME)

$(KERNEL_IMAGE) build/kernel.elf: $(KERNEL_OBJECTS) $(KERNEL_LIBRARIES) $(LINKER_SCRIPT)
	$(LD) $(LDFLAGS) -o $@ $(KERNEL_OBJECTS) $(KERNEL_LIBRARIES) $(CPYTHON_LIBGCC)

$(KERNEL_PVH_IMAGE): $(KERNEL_OBJECTS) $(KERNEL_LIBRARIES) $(LINKER_SCRIPT_PVH)
	$(LD) -m elf_x86_64 -T $(LINKER_SCRIPT_PVH) -o $@ $(KERNEL_OBJECTS) $(KERNEL_LIBRARIES) $(CPYTHON_LIBGCC)

# Flags extras por objeto
$(OBJ_DIR)/shell/cmd_python.o: private CPPFLAGS += -I$(CPYTHON_PORT)
$(OBJ_DIR)/kernel/freestanding.o: private CFLAGS += -fno-builtin
$(OBJ_DIR)/packages/archpkg.o: private CPPFLAGS += -Ithird_party/zstd
$(OBJ_DIR)/packages/gitpack.o $(OBJ_DIR)/net/https.o $(OBJ_DIR)/net/https_roots.o: private CPPFLAGS += -Ithird_party/bearssl/port -Ithird_party/bearssl/inc
$(OBJ_DIR)/ui/terminal_auth.o: private CPPFLAGS += -Ithird_party/bearssl/inc
$(OBJ_DIR)/ui/login_screen.o: assets/login-font.bin assets/login-logo-font.bin
$(OBJ_DIR)/ui/desktop_theme.o: assets/ui-mono-font.bin

# Regra única para todo C do kernel: src/<dir>/<arq>.c -> build/maios/<dir>/<arq>.o
$(MAIOS_C_OBJECTS): $(OBJ_DIR)/%.o: src/%.c Makefile $(ARCH_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(MAIOS_CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

# Assembly: src/arch/<arq>.s -> build/maios/arch/<arq>.o
$(OBJ_DIR)/arch/%.o: src/arch/%.s $(ARCH_STAMP)
	@mkdir -p $(dir $@)
	$(AS) $(ASFLAGS) -c $< -o $@

-include $(MAIOS_C_OBJECTS:.o=.d)

$(ZSTD_OBJECT): third_party/zstd/zstddeclib.c third_party/zstd/zstd.h third_party/zstd/zstd_errors.h $(ARCH_STAMP)
	$(CC) $(CFLAGS) -fno-builtin -Ithird_party/zstd -c $< -o $@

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

$(SSH_SHELL_BINARY): src/net/maios_ssh_shell.c src/linux/linux_compat.h Makefile
	@mkdir -p $(dir $@)
	$(CC) $(MAIOS_CPPFLAGS) -m64 -march=x86-64 -mcmodel=large -mno-red-zone -Os -ffreestanding -fno-pie -fno-stack-protector -nostdlib -static -no-pie -Wl,-Ttext-segment=0x4000400000 -Wl,-e,_start -Wl,--build-id=none -o $@ $<

$(SSH_SHELL_OBJECT): $(SSH_SHELL_BINARY)
	cd build && objcopy -I binary -O elf64-x86-64 -B i386:x86-64 maios-ssh-shell maios_ssh_shell.o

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

$(CPYTHON_ARCHIVE): $(CPYTHON_STAMP) $(CPYTHON_FREEZER) third_party/cpython/Include/patchlevel.h third_party/cpython/Include/pyport.h third_party/cpython/Python/pylifecycle.c third_party/cpython/Python/frozen.c third_party/cpython/Objects/typeobject.c third_party/cpython/Lib/json/__init__.py third_party/cpython/Lib/json/decoder.py third_party/cpython/Lib/json/encoder.py third_party/cpython/Lib/json/scanner.py third_party/cpython/Lib/re/__init__.py third_party/cpython/Lib/re/_compiler.py third_party/cpython/Lib/re/_parser.py third_party/cpython/Lib/re/_constants.py third_party/cpython/Lib/enum.py third_party/cpython/Lib/copyreg.py third_party/cpython/Lib/select.py third_party/cpython/Lib/subprocess.py third_party/cpython/Modules/_json.c third_party/cpython/Modules/arraymodule.c third_party/cpython/Modules/clinic/arraymodule.c.h $(CPYTHON_PORT)/Modules.Setup.local.example $(CPYTHON_PORT)/maios_signal.c $(CPYTHON_PORT)/webserver.c $(CPYTHON_PORT)/maiosposix.c $(CPYTHON_PORT)/maiosfs.c $(CPYTHON_PORT)/maios_time.c third_party/sqlite/sqlite3_maios.c third_party/sqlite/sqlite3.c third_party/sqlite/sqlite3.h third_party/sqlite/maios_vfs.c include/ext4.h
	rm -f $(CPYTHON_EXT4_OBJECTS)
	cp $(CPYTHON_PORT)/Modules.Setup.local.example $(CPYTHON_BUILD)/Modules/Setup.local
	printf '%s\n' '_sqlite3 _sqlite/blob.c _sqlite/connection.c _sqlite/cursor.c _sqlite/microprotocols.c _sqlite/module.c _sqlite/prepare_protocol.c _sqlite/row.c _sqlite/statement.c _sqlite/util.c ../../../third_party/sqlite/sqlite3_maios.c ../../../third_party/sqlite/maios_vfs.c' >> $(CPYTHON_BUILD)/Modules/Setup.local
	$(MAKE) -C $(CPYTHON_PORT) core BUILD_DIR='$(abspath $(CPYTHON_BUILD))' FREEZE_MODULE='$(CPYTHON_FREEZER)'

$(PYTHON_STDLIB_ZIP): tools/package_python_stdlib.py third_party/cpython/Include/patchlevel.h third_party/cpython/Lib/hashlib.py third_party/cpython/Lib/select.py third_party/cpython/Lib/subprocess.py third_party/cpython/Lib/maios_wsgi.py third_party/cpython/ports/maios/stdlib/maios_django_admin.py third_party/cpython/ports/maios/stdlib/socket.py third_party/cpython/ports/maios/stdlib/zlib.py third_party/cpython/ports/maios/stdlib/_sysconfigdata__maios_.py $(PYTHON_WHEELS)
	$(PYTHON311) tools/package_python_stdlib.py third_party/cpython/Lib $@ $(PYTHON_WHEELS) --overlay third_party/cpython/ports/maios/stdlib

$(CPYTHON_RUNTIME): $(CPYTHON_STAMP) $(CPYTHON_PORT)/Makefile $(CPYTHON_RUNTIME_SOURCES) include/ext4.h
	rm -f $(CPYTHON_BUILD)/runtime_fs.o
	$(MAKE) -C $(CPYTHON_PORT) runtime CC='$(CPYTHON_CC)' CFLAGS='$(CPYTHON_CFLAGS)' SYSROOT='$(CPYTHON_SYSROOT)' BUILD_DIR='$(abspath $(CPYTHON_BUILD))'

$(CPYTHON_ADAPTER): $(CPYTHON_STAMP) $(CPYTHON_PORT)/cpython_port.c $(CPYTHON_PORT)/cpython_port.h include/ext4.h
	rm -f $@
	$(MAKE) -C $(CPYTHON_PORT) adapter CC='$(CPYTHON_CC)' CFLAGS='$(CPYTHON_CFLAGS)' SYSROOT='$(CPYTHON_SYSROOT)' BUILD_DIR='$(abspath $(CPYTHON_BUILD))'

$(MICROPYTHON_LIBRARY): micropython-force
	MICROPY_GIT_TAG=$(MICROPYTHON_GIT_TAG) MICROPY_GIT_HASH=$(MICROPYTHON_GIT_HASH) $(MAKE) -C $(MICROPYTHON_PORT)

micropython-force:

build/bearssl/%.o: third_party/bearssl/src/%.c $(ARCH_STAMP)
	mkdir -p $(dir $@)
	$(CC) $(BEARSSL_CFLAGS) -c $< -o $@

$(BEARSSL_LIBRARY): $(BEARSSL_OBJECTS)
	$(AR) rcs $@ $(BEARSSL_OBJECTS)

# O formato padrão do mkfs.ext4, que o maiOS lê desde que tem flex_bg e checksums.
MAKE_EXT4 = mke2fs -q -F -t ext4 -b 4096

$(BLANK_DISK):
	@mkdir -p $(dir $@)
	truncate -s 2G $@
	$(MAKE_EXT4) $@

# Copia a imagem de origem (mantendo o que já está instalado), corrige-a com
# e2fsck (resize2fs exige um sistema de arquivos limpo) e a aumenta. Sem a
# origem, cria uma imagem vazia do tamanho pedido. A cópia mantém os blocos da
# origem: com os de 1 KiB o driver do maiOS aceita até 8 GiB; com os de 4 KiB, 128.
$(MAIOS_DISK):
	@mkdir -p $(dir $@)
	@if [ -f "$(MAIOS_DISK_SOURCE)" ]; then \
		echo "Criando $@ ($(MAIOS_DISK_SIZE)) a partir de $(MAIOS_DISK_SOURCE)"; \
		cp --sparse=always "$(MAIOS_DISK_SOURCE)" "$@.tmp" && \
		{ for pass in 1 2 3; do e2fsck -fy "$@.tmp" >/dev/null 2>&1; \
			e2fsck -fn "$@.tmp" >/dev/null 2>&1 && break; done; } && \
		e2fsck -fn "$@.tmp" >/dev/null 2>&1 && \
		truncate -s $(MAIOS_DISK_SIZE) "$@.tmp" && \
		resize2fs "$@.tmp" && \
		{ dumpe2fs -h "$@.tmp" 2>/dev/null | grep -q has_journal || tune2fs -j "$@.tmp"; } && \
		tools/enable-extents.sh "$@.tmp" && \
		e2fsck -fn "$@.tmp" && \
		mv "$@.tmp" "$@" || { rm -f "$@.tmp"; exit 1; }; \
	else \
		echo "Criando $@ vazia ($(MAIOS_DISK_SIZE))"; \
		truncate -s $(MAIOS_DISK_SIZE) "$@.tmp" && \
		$(MAKE_EXT4) "$@.tmp" && \
		mv "$@.tmp" "$@" || { rm -f "$@.tmp"; exit 1; }; \
	fi

disk: $(MAIOS_DISK)

# Põe journal numa imagem criada antes de o maiOS ter um.
journal: $(MAIOS_DISK)
	tools/add-journal.sh $(MAIOS_DISK)

# Liga extents numa imagem criada sem eles e converte os arquivos.
extents: $(MAIOS_DISK)
	tools/enable-extents.sh $(MAIOS_DISK)

# Refaz a imagem com blocos de 4 KiB, flex_bg e checksums; guarda a antiga.
disk-4k: $(MAIOS_DISK) build/copy_disk
	tools/disk-4k.sh build/copy_disk $(MAIOS_DISK)

build/copy_disk: tools/copy_disk.c Makefile $(ARCH_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(MAIOS_CPPFLAGS) -std=gnu11 -O2 -g -Wall -Wextra -MMD -MP $< -o $@

-include build/copy_disk.d

install-python-stdlib: $(BLANK_DISK) $(PYTHON_STDLIB_ZIP)
	tools/replay-journal.sh $(BLANK_DISK)
	python3 tools/install_python_stdlib.py $(BLANK_DISK) $(PYTHON_STDLIB_ZIP)

$(FIREFOX_PIXBUF_ARCHIVE):
	mkdir -p $(dir $@)
	curl -fsSL --retry 2 https://download.gnome.org/sources/gdk-pixbuf/2.44/gdk-pixbuf-2.44.8.tar.xz -o $@.tmp
	printf '%s  %s\n' 919f529512961a12e81cd4b4b466a48c3933469e7f9a310c6513cd4fb252ba3c $@.tmp | sha256sum --check
	mv $@.tmp $@

$(FIREFOX_ARCHIVE):
	mkdir -p $(dir $@)
	curl -fL --retry 2 $(FIREFOX_ARCHIVE_URL) -o $@.tmp
	mv $@.tmp $@

$(FIREFOX_PACKAGE): tools/firefox/build.py tools/firefox/maios_wayland.c src/linux/maios_display.h tools/firefox/fonts.conf tools/firefox/maios.js tools/firefox/org.gnome.desktop.interface.gschema.xml $(FIREFOX_PIXBUF_ARCHIVE) | $(FIREFOX_ARCHIVE)
	python3 tools/firefox/build.py $(FIREFOX_ARCHIVE) --pixbuf-archive $(FIREFOX_PIXBUF_ARCHIVE) --output $@

firefox-package: $(FIREFOX_PACKAGE)

firefox-stage: $(FIREFOX_PACKAGE) $(MAIOS_DISK)
	tools/replay-journal.sh $(MAIOS_DISK)
	debugfs -w -R "write $(FIREFOX_PACKAGE) /root/firefox-maios-161.0.1-1-x86_64.pkg.tar.zst" $(MAIOS_DISK)

$(GCC_PIE_PACKAGE): tools/gcc/build-pie.sh
	tools/gcc/build-pie.sh build/gcc-pie $@

gcc-package: $(GCC_PIE_PACKAGE)

# Copia o pacote para /root do disco; no maiOS: pacman -U /root/$(GCC_PIE_NAME)
gcc-stage: $(GCC_PIE_PACKAGE) $(MAIOS_DISK)
	@if pgrep -af '^qemu-system-x86_64' >/dev/null; then echo "Feche o QEMU antes de executar make gcc-stage."; exit 1; fi
	tools/replay-journal.sh $(MAIOS_DISK)
	debugfs -w -R "rm /root/$(GCC_PIE_NAME)" $(MAIOS_DISK) >/dev/null 2>&1 || true
	debugfs -w -R "write $(GCC_PIE_PACKAGE) /root/$(GCC_PIE_NAME)" $(MAIOS_DISK)

# Grava o gcc PIE direto no disco (sem pacman -U dentro do maiOS).
gcc-install: $(GCC_PIE_PACKAGE) $(MAIOS_DISK)
	tools/gcc/install-disk.sh $(GCC_PIE_PACKAGE) $(MAIOS_DISK)

run: run-grub

run-pvh: $(KERNEL_PVH_IMAGE) $(MAIOS_DISK)
	tools/install-locale.sh $(MAIOS_DISK)
	qemu-system-x86_64 $(QEMU_ACCEL_FLAGS) $(QEMU_DISPLAY_FLAGS) -m 8192M -cpu max -smp $(QEMU_SMP) -k pt-br -kernel $(KERNEL_PVH_IMAGE) -drive if=none,id=maiosdisk,file=$(MAIOS_DISK),format=raw -device virtio-blk-pci,drive=maiosdisk,disable-modern=on -nic user,model=e1000,hostfwd=tcp:127.0.0.1:8070-:8070,hostfwd=tcp:127.0.0.1:2222-:22 -serial stdio -no-reboot

grub-iso: $(KERNEL_IMAGE) $(GRUB_CFG)
	command -v grub-mkrescue >/dev/null || { echo "Falta grub-mkrescue. No Arch: sudo pacman -S grub xorriso mtools; no Debian/Ubuntu: sudo apt install grub-pc-bin grub-common xorriso mtools."; exit 1; }
	command -v grub-file >/dev/null || { echo "Falta grub-file. No Arch: sudo pacman -S grub; no Debian/Ubuntu: sudo apt install grub-common."; exit 1; }
	command -v xorriso >/dev/null || { echo "Falta xorriso. No Arch: sudo pacman -S xorriso; no Debian/Ubuntu: sudo apt install xorriso."; exit 1; }
	command -v mformat >/dev/null || { echo "Falta mformat. No Arch: sudo pacman -S mtools; no Debian/Ubuntu: sudo apt install mtools."; exit 1; }
	grub-file --is-x86-multiboot $(KERNEL_IMAGE)
	mkdir -p $(GRUB_ISO_ROOT)/boot/grub
	cp $(KERNEL_IMAGE) $(GRUB_ISO_ROOT)/boot/kernel.elf
	cp $(GRUB_CFG) $(GRUB_ISO_ROOT)/boot/grub/grub.cfg
	grub-mkrescue -o $(GRUB_ISO) $(GRUB_ISO_ROOT)

run-grub: grub-iso $(MAIOS_DISK) $(FIREFOX_PACKAGE)
	tools/firefox/update-run-image.sh $(MAIOS_DISK) $(FIREFOX_PACKAGE) $(CURDIR)/build/maios-wayland-run-image
	tools/install-locale.sh $(MAIOS_DISK)
	qemu-system-x86_64 $(QEMU_ACCEL_FLAGS) $(QEMU_DISPLAY_FLAGS) -m 8192M -cpu max -smp $(QEMU_SMP) -k pt-br -cdrom $(GRUB_ISO) -boot d -drive if=none,id=maiosdisk,file=$(MAIOS_DISK),format=raw -device virtio-blk-pci,drive=maiosdisk,disable-modern=on -nic user,model=e1000,hostfwd=tcp:127.0.0.1:8070-:8070,hostfwd=tcp:127.0.0.1:2222-:22 -serial stdio -no-reboot

# Testes que rodam no hospedeiro: cada test_*.c inclui o arquivo do kernel que
# testa e o liga com os substitutos de kernel_stubs.h.
HOST_TESTS = $(patsubst tools/tests/%.c,build/tests/%,$(wildcard tools/tests/test_*.c))

build/tests/%: tools/tests/%.c tools/tests/kernel_stubs.h Makefile $(ARCH_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(MAIOS_CPPFLAGS) -std=gnu11 -g -Wall -Wextra -fsanitize=address,undefined -MMD -MP $< -o $@

build/tests/test_git_checkout: private MAIOS_CPPFLAGS += -Ithird_party/bearssl/inc -Ithird_party/bearssl/src

-include $(HOST_TESTS:=.d)

test: $(HOST_TESTS) build/copy_disk
	@printf '%s\n' $(HOST_TESTS) | xargs -P 4 -I{} sh -c './{} && echo "{}: OK"'
	python3 -m unittest discover -s tools/tests -p 'test_*.py'

# Sobe a ISO no QEMU com um disco vazio e confere a serial.
boot-test: grub-iso
	tools/tests/boot_test.sh $(GRUB_ISO)

# Roda tools/tests/guest/*.c dentro do maiOS e testa o Ctrl+C pela serial.
build/tests/guest-%: tools/tests/guest/%.c
	@mkdir -p $(dir $@)
	$(CC) -O1 -Wall -Wextra -Wno-infinite-recursion -static-pie -fPIE $< -o $@

guest-test: grub-iso build/tests/guest-signals build/tests/guest-files build/tests/guest-network build/tests/guest-events build/tests/guest-proc build/tests/guest-sessions
	python3 tools/tests/guest_test.py $(GRUB_ISO) build/tests/guest-signals build/tests/guest-files build/tests/guest-network build/tests/guest-events build/tests/guest-proc build/tests/guest-sessions

clean:
	rm -rf $(OBJ_DIR) build/bearssl
	rm -f $(ZSTD_OBJECT) $(BEARSSL_LIBRARY) build/kernel.elf $(KERNEL_IMAGE) $(KERNEL_PVH_IMAGE) $(GRUB_ISO)
	rm -f $(ARCH_STAMP)
	rm -rf $(CPYTHON_BUILD)
	$(MAKE) -C $(MICROPYTHON_PORT) clean
