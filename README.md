# Kernel mínimo em C no QEMU

Este exemplo inicializa um kernel x86_64 Multiboot/PVH com um terminal
interativo de texto VGA. O kernel lê o teclado PS/2 e oferece comandos internos
simples; o pequeno arquivo assembly prepara a pilha e chama `kernel_main`.
O mapa do kernel segue ABNT2, com Shift, Caps Lock e AltGr (Alt direito).
`make run` passa `-k pt-br` ao QEMU. O terminal VGA ainda não oferece suporte
Unicode geral para acentos.

O escalonador alterna tarefas a 100 Hz usando o LAPIC timer, calibrado pelo
canal 2 do PIT (sem LAPIC, volta ao PIT no IRQ0). O relógio (`scheduler_ticks`,
também usado por `clock_gettime`) vem do TSC, calibrado no mesmo canal: contar
interrupções perdia ticks sempre que a CPU 0 ficava com interrupções desligadas. No boot, o kernel lê a MADT
(ACPI) e acorda os demais núcleos com INIT/SIPI/SIPI: cada AP entra em long
mode pelo trampolim em `0x8000`, carrega o próprio TSS, liga o LAPIC timer e
passa a rodar o escalonador. Sem tarefa pronta, a CPU fica num laço ocioso
em `hlt`.

A exclusão mútua é um "big kernel lock" (`src/kernel/klock.c`, ticket lock
recursivo): código de kernel (tarefas de kernel, syscalls, falhas de página)
roda com o lock, e só código de usuário das aplicações Linux roda em paralelo
nos vários núcleos, inclusive threads do mesmo processo ao mesmo tempo.
Quando uma tarefa fica pronta, uma CPU ociosa é acordada por IPI; quando
tabelas de página mudam, `src/kernel/tlb.c` invalida o TLB das outras CPUs
que usam aquele espaço de endereçamento (TLB shootdown). O estado de cada
CPU fica em `src/kernel/percpu.c`, e o kernel identifica a CPU pelo
registrador TR.

Arquivos têm um lock próprio (`src/kernel/fslock.c`): um mutex recursivo, por
tarefa, que protege linux_fs, ext4 e virtio-blk. Com ele, a espera pelo disco
solta o kernel lock: a tarefa gira ~100 µs e depois dorme até a interrupção
MSI-X do virtio-blk (vetor `0xF2`) avisar que o pedido terminou, enquanto as
outras CPUs seguem rodando o resto do kernel. Quem precisa de arquivos nesse
meio-tempo dorme esperando o fs lock. Antes, cada escrita (vários
milissegundos no QEMU) parava as quatro CPUs.

A rede tem uma tarefa de kernel própria (`src/net/netthread.c`): a interrupção
do e1000 chega pelo IOAPIC (`src/kernel/ioapic.c`, vetor `0xF3`; o e1000 do
QEMU não tem MSI) e acorda a tarefa, que processa os quadros, os timers TCP e
as saídas do netsock. Antes, os pacotes só eram processados quando alguma
syscall chamava `netsock_service()`, no máximo uma vez por tick. Quem espera
em `poll`, `epoll`, `read`/`accept` de sockets e `eventfd` dorme num evento de
E/S (`io_event_wait`) que pipes, sockets Unix, eventfd e a rede sinalizam, em
vez de conferir de novo só no próximo tick; o tick continua como prazo de
segurança. `clock_gettime` e `gettimeofday` têm resolução de nanossegundos
(TSC). No QEMU, a ida e volta de um `fetch` do Firefox ao host caiu de ~80 ms
para ~6 ms.

O comando `about` mostra a ocupação, as trocas de tarefa, os IPIs e o tempo
esperando o kernel lock de cada CPU, além dos pedidos ao disco, da tarefa de
rede, das esperas de E/S e do cache de escrita do ext4; `make run QEMU_SMP=N` escolhe quantas CPUs a VM tem (padrão 4).
`parallel` inicia duas tarefas de cálculo concorrentes e `tasks` mostra quantas
continuam ativas. Código do kernel pode criar tarefas com `task_create()` e
ceder a CPU com `task_yield()`. As tarefas compartilham memória e executam no
mesmo núcleo; APIs de dispositivos e subsistemas com estado global não devem
ser chamadas por tarefas concorrentes sem sincronização.

Comandos disponíveis: `help`, `clear`, `echo`, `about`, `date`, `time`, `tasks`, `parallel`, `ls`, `cd`, `pwd`, `vi`,
`touch`, `mkdir`, `rmdir`, `rm`, `delete`, `mv`, `write`, `cat`, `python`, `python-stop`, `sqlite3`, `curl`, `halt` e `reboot`. O kernel lê e grava uma imagem ext4
por um dispositivo virtio-blk com filas DMA. `make run` conecta `images/ext4-5g.img` (altere com `MAIOS_DISK=...`).
Essa imagem de 5 GiB é criada por `make disk` (ou na primeira execução) a partir de
uma cópia de `images/ext4-2g.netsurf.img`: o `e2fsck` corrige a cópia e o
`resize2fs` a aumenta, mantendo tudo o que estava instalado (e os blocos de 1 KiB,
que não mudam depois de criados); a imagem de 2 GiB não é alterada. O tamanho vem de `MAIOS_DISK_SIZE` (padrão `5G`) e a origem de
`MAIOS_DISK_SOURCE`; sem a origem, é criada uma imagem vazia no formato padrão do
`mkfs.ext4`, com blocos de 4 KiB. O driver ext4 do maiOS aceita até 128 GiB com esses
blocos e até 8 GiB com os de 1 KiB. Para outro tamanho, use outro nome, por
exemplo `make disk MAIOS_DISK=images/ext4-8g.img MAIOS_DISK_SIZE=8G`.
`make install-python-stdlib` cria `images/ext4-2g.img`, uma imagem ext4 de 2 GiB.
O driver mapeia extents e, nos arquivos antigos, blocos diretos e indiretos.
O comando `help` pagina a lista; pressione qualquer tecla para avançar ou `q`
para sair.

O gerenciador de pacotes `pacman` usa a base local
`/var/lib/pacman/local.db` e, para cada pacote Arch, um manifesto
`NOME.files` e a lista de dependências `NOME.deps`. Operações:

| Comando | Ação |
|---|---|
| `pacman -Q [NOME...]` / `-Qq` | lista pacotes instalados (só nomes com `-Qq`) |
| `pacman -Qi NOME...` | versão, origem, dependências, quem depende dele e número de arquivos |
| `pacman -Ql NOME...` | arquivos instalados pelo pacote |
| `pacman -Qo CAMINHO...` | pacote dono de um arquivo (aceita caminhos relativos) |
| `pacman -Qu` | pacotes com versão mais nova em core/extra |
| `pacman -S NOME...` | instala do Arch com dependências; ignora o que já está instalado |
| `pacman -Ss TERMO [FILTRO...]` | busca em core/extra; termos extras filtram nome/descrição |
| `pacman -Si NOME...` | ficha do repositório (versão, dependências, tamanhos...) |
| `pacman -Syu` / `-Su` | atualiza todos os pacotes Arch instalados |
| `pacman -Sc` / `-Scc` | limpa `/var/cache/pacman/pkg` (mantendo ou não as versões instaladas) |
| `pacman -U ARQUIVO...` | instala `.mpk`, `.pkg.tar` ou `.pkg.tar.zst` locais |
| `pacman -R NOME...` | remove; recusa se outro pacote depende dele |
| `pacman -Rdd NOME...` | remove sem verificar dependências |

As versões são comparadas com o mesmo algoritmo do libalpm (`epoch:versão-release`).
Não há base de sincronização local: `-S`, `-Ss`, `-Si` e `-Syu` consultam a
interface JSON de archlinux.org a cada operação, então `-Sy` não tem o que
baixar. Os arquivos vêm de `geo.mirror.pkgbuild.com` (ou `mirrors.kernel.org`)
e o tamanho baixado é conferido com o anunciado pelo repositório. Na
atualização, a nova versão e dependências novas são baixadas antes de remover os
arquivos da versão anterior. Quando um pacote transforma um diretório real em
link (o `filesystem` do Arch faz `/bin -> usr/bin` e `/lib64 -> usr/lib`), o
conteúdo do diretório é movido para o destino antes de criar o link.
Dependências virtuais (`provides`) são resolvidas pelos pacotes instalados:
o `ruby` fornece `ruby-reline`, então `pacman -S ruby-irb` não procura esse nome
no repositório. A lista de cada pacote fica em `/var/lib/pacman/NOME.provides`;
para pacotes instalados antes dela existir, o pacman consulta a ficha do pacote
de nome prefixo (`ruby` para `ruby-reline`) e grava a lista na primeira vez.
Um nome que não é pacote nem é fornecido por algo instalado (`libverto-module-base`,
sonames como `libisl.so`) é procurado no banco do repositório: o pacman baixa
`core.db`/`extra.db` e grava em `/var/lib/pacman/sync/REPO.provides` qual pacote
fornece cada nome, refazendo o índice no máximo uma vez por boot quando um nome
não aparece nele. Metapacotes sem arquivos (`ca-certificates`) também instalam.
Dono, modo e data dos arquivos vêm do pacote. Assinaturas PGP, dependências opcionais,
`conflicts` e o motivo de instalação (explícito ou dependência, usado
por `-Rs`/`-Qdt`) ainda não são tratados.

Cada comando é uma transação: tudo é resolvido e baixado antes de mexer nos
arquivos, e uma falha até ali não altera nada. Os scripts `.INSTALL` dos pacotes
(`pre_install`, `post_upgrade`, `pre_remove`...) e os hooks de
`/usr/share/libalpm/hooks` e `/etc/pacman.d/hooks` rodam na mesma ordem do Arch:

- Quem os executa é o `/usr/bin/bash` do disco; sem o pacote `bash`, são pulados
  com um aviso. O `.INSTALL` fica em `/var/lib/pacman/NOME.install` para a remoção.
- Um script que falha é relatado e a transação continua; só um hook de
  pré-transação com `AbortOnFail` a cancela. `--noscriptlet` não roda os `.INSTALL`.
- Um hook em `/etc/pacman.d/hooks` substitui o de mesmo nome, e um link para
  `/dev/null` o desliga.
- `vercmp`, que os scripts usam, existe dentro deles mesmo sem o pacote `pacman`.
  Os que chamam o `systemctl` falham sem maiores efeitos: não há systemd.
- Os scripts rodam ao lado dos programas que estiverem abertos nas outras janelas.
- Pacotes instalados antes desta versão não têm o `.INSTALL` guardado, e os hooks
  deles só rodam na próxima atualização.

No desktop, o `pacman` roda numa tarefa própria: o mouse, as janelas e os outros
terminais seguem funcionando durante downloads e extrações. A saída aparece no
terminal que iniciou o comando, e esse
terminal só aceita Ctrl+C, que cancela o download ou o script em andamento, até o
pacman terminar. Fechar esse terminal também cancela o download e descarta a saída.
Só um `pacman` roda por vez, e enquanto ele usa a rede outros comandos de rede
(`curl` etc.) respondem que a rede está ocupada. Para isso o pacman tem diretório
atual próprio no ext4, e as leituras e gravações longas emprestam o lock do
sistema de arquivos a quem espera por ele. No modo texto e por SSH ele continua
rodando em primeiro plano.

Pacotes maiOS (`.mpk`) contêm um único arquivo, instalado em `/apps`; podem ser
criados no host com `python3 tools/make_maios_package.py NOME VERSAO ARQUIVO
SAIDA.mpk`. O formato é uma linha `MAIOSPKG1 nome versão arquivo` terminada
por newline, seguida pelos bytes do arquivo. Por exemplo, para instalar um
script Python, coloque o `.mpk` no diretório atual do maiOS, rode `pacman -U
SAIDA.mpk`, depois `cd /apps` e `python arquivo.py`.

Programas instalados pelo `pacman` rodam pelo nome: um comando que o shell não
conhece é procurado em `/usr/local/bin`, `/usr/bin` e `/bin` (por exemplo,
`pacman -S nano` e depois `nano arquivo.txt`). Scripts que começam com `#!`
rodam pelo interpretador indicado, inclusive `#!/usr/bin/env PROGRAMA` (por
exemplo, `pacman -S ruby-irb` e depois `irb`). O `execve` também aceita scripts,
com as regras do Linux: o resto da linha `#!` é um argumento só, e o
interpretador pode ser outro script (até 5 níveis). Um comando com `/`
(`/caminho/programa`, `./programa`) roda direto aquele arquivo.

O maiOS só carrega programas PIE: o kernel ocupa os endereços baixos onde
executáveis não-PIE (como o `gcc` do Arch, em `0x400000`) precisam ficar, e o
loader os recusa com uma mensagem. Para ter gcc e g++, `make gcc-package` compila
o mesmo gcc do Arch com `--enable-host-pie` (`tools/gcc/build-pie.sh`, uns 15
minutos). Com o QEMU fechado, `make gcc-install` grava o gcc PIE direto no
disco (substitui o gcc do Arch, se já instalado, e guarda uma cópia do disco em
`ext4-5g.img.antes-gcc`). Outra opção é `make gcc-stage`, que copia o pacote
para `/root` do disco, e instalar no maiOS:

```
pacman -S binutils libisl libmpc
pacman -U /root/gcc-16.2.1+r23+gd564253eb6c8-1-x86_64.pkg.tar.zst
gcc arquivo.c -o programa
```

O pacote tem o mesmo nome e versão do `gcc` do Arch e o substitui; depois de
uma atualização do gcc no Arch, `pacman -Syu` traria de volta o não-PIE.

Gems do Ruby instalam com `gem install`, em `/.local/share/gem/ruby/VERSÃO`;
os executáveis delas (`rails`, `rake`...) também são achados pelo nome, nesse
`bin/`. Gems com extensão nativa compilam com `pacman -S gcc make`, ou podem vir
prontas do pacman. Para o Rails:

```
pacman -S ruby-bigdecimal ruby-racc ruby-nio4r ruby-websocket-driver
gem install rails
rails -v
```

O `rails new` precisa do `git` (ou de `--skip-git`). O `bundle install` funciona
com `pacman -S ruby-bundler gcc make`, inclusive com gems que compilam extensões,
como `puma`.

### Compilar programas e usar o git

```
pacman -S gcc make git perl sed gawk grep diffutils tar gzip
```

Os certificados que `git`, `curl` e `gem` usam no HTTPS são gerados por um hook do
`ca-certificates-utils`; se ele foi instalado por uma versão antiga do maiOS, rode
`run /usr/bin/update-ca-trust` uma vez. Com isso foram
testados `./configure`, `make` e `make install` do GNU hello 2.12.1, um
repositório git (commit, merge, `gc`, `fsck` e `clone` por HTTPS) e o
`bundle install` do `puma`. O `make -jN` divide as tarefas entre os `make`
filhos por um FIFO em `/tmp`.

### Arquivos e permissões

- Cada processo Linux tem seu diretório atual e seu `umask`, e pode entrar em
  `/tmp`. Caminhos têm até 511 bytes, com nomes de até 255.
- `chmod`, `chown` e `utimensat` gravam no ext4 (datas em segundos inteiros). Como
  tudo roda como root, só a permissão de execução tem efeito: sem nenhum bit `x`,
  `execve` devolve `EACCES`, e o shell do maiOS recusa `./script`. O comando
  `run ARQUIVO` continua aceitando qualquer arquivo.
- Arquivos gravados por versões antigas do maiOS não têm permissões guardadas. Os
  que são ELF ou começam com `#!` contam como executáveis até a primeira escrita ou
  `chmod`.
- `uname` responde `Linux`, porque os programas escolhem o que fazer por esse nome.

### FIFO, timerfd, signalfd e inotify

- `mkfifo` cria FIFOs no ext4 e em `/tmp`; `mknod` também cria arquivos comuns,
  mas não dispositivos nem sockets (`EPERM`). Até 32 FIFOs abertos ao mesmo tempo.
- `timerfd` tem a precisão do tick (10 ms), como as outras esperas.
- `inotify` avisa do que os programas Linux fazem com os arquivos. O que o shell,
  o pacman e o desktop do maiOS mudam não gera eventos. `IN_DELETE_SELF` chega assim
  que o último nome é apagado, mesmo com o arquivo ainda aberto. Limites: 16
  instâncias, 4096 vigias e 64 KiB de eventos por ler em cada instância.
- Os quatro funcionam com `poll`, `select`, `epoll`, `dup`, `fork` e `FD_CLOEXEC`
  (`src/linux/linux_object.c`).

### /proc

- `ps`, `top`, `free`, `uptime`, `vmstat`, `pgrep` e `htop` do Arch funcionam. O
  conteúdo é gerado a cada leitura (`src/linux/linux_proc.c`).
- Do sistema: `cpuinfo`, `filesystems`, `loadavg`, `meminfo`, `mounts`, `stat`,
  `swaps`, `uptime`, `version`, `vmstat` e parte de `/proc/sys/kernel`. De cada
  processo: `stat`, `status`, `statm`, `cmdline`, `comm`, `maps`, `exe`, `cwd`,
  `root`, `fd/` e `task/`, entre outros.
- Aparecem os processos Linux de todas as janelas; o shell, o desktop e as tarefas do
  kernel não. O processo 1 é o `init`, que é o próprio kernel: ele adota os órfãos e
  recolhe os que terminam.
- `maps` traz os endereços e as permissões, sem o nome do arquivo de cada trecho.
- `MemAvailable` é a memória livre: o cache de arquivos, que é
  devolvido quando a memória acaba, conta como usado.
- `/sys` tem só `devices/system/cpu`, que o `htop` usa para contar as CPUs.
- `capget` mostra todas as capacidades e `capset` é aceito sem efeito, porque tudo
  roda como root.

Para obter Vim dos repositórios Arch, conecte a rede no maiOS e rode
`pacman -S vim`. Abra o editor com `vi [ARQUIVO]`; o comando inicia
`/usr/bin/vim` e repassa os argumentos. O terminal compatível oferece
`TERM=vt100` e 80x25.

A base de boot transita do modo protegido de 32 bits para long mode e usa
tabelas de páginas de 2 MiB. `run EXECUTAVEL [ARGS...]` carrega ELF64 x86_64
do ext4 em ring 3; o carregador também lê `PT_INTERP` e inicia o interpretador
dinâmico em um mapa de usuário que cobre os endereços x86_64 usuais. A camada
de syscalls inclui memória (`brk`, `mmap` anônimo e de arquivo, `mprotect`,
`munmap`), TLS, chamadas de arquivo ext4, sinais e console com termios,
setas e um subconjunto ANSI. O Vim 9.2 do Arch foi testado no console serial
do QEMU, incluindo a gravação de um arquivo. A ABI Linux continua incompleta.
Para programas Linux, `/tmp` é um tmpfs em memória (até 512 MiB): arquivos ali
não tocam o ext4, são comuns a todos os programas e duram até o desligamento. O
perfil do Firefox fica em `/tmp/firefox-profile`.
Programas Linux têm rede IPv4: sockets TCP (vários simultâneos, não
bloqueantes) e UDP usam portas 40000-48999, e o resolvedor do glibc lê um
`/etc/resolv.conf` gerado com o DNS do kernel. Não há IPv6.
Servidores Linux escutam em qualquer porta, com várias conexões ao mesmo tempo, e
`127.0.0.1` (`localhost`) funciona em TCP e UDP. O Django do maiOS
(`django-admin runserver &`) também atende em `http://127.0.0.1:8070/`, inclusive
no Firefox. Um servidor numa janela atende clientes em outras, pela rede local ou
por sockets Unix.
`/dev/urandom` e `/dev/random` existem. Arquivos ext4 abertos só para leitura
ficam num cache de páginas compartilhado (mapeado copy-on-write), e `mmap`
anônimo recebe páginas físicas só no primeiro acesso.
`make run` configura 256 MiB para o pool de páginas de usuário.

Para gravar várias linhas, use `write NOME`, digite o conteúdo e finalize com um
ponto sozinho em uma linha. `cat NOME` lê os blocos do arquivo em sequência.
Use `rm NOME` para apagar um arquivo e `rmdir NOME` para apagar um diretório
vazio no diretório atual. `delete NOME` apaga recursivamente um diretório e seu
conteúdo, incluindo arquivos e subdiretórios. Esses comandos aceitam nomes
simples, sem caminhos.
Use `mv NOME_ATUAL NOVO_NOME` para renomear um arquivo no diretório atual; o
destino não pode existir.
Use `touch NOME` para criar um arquivo vazio no diretório atual. Se o arquivo
já existir, o conteúdo é preservado.
`python` abre o REPL CPython; `python ARQUIVO.py` executa um script salvo no
diretório atual. Exemplo:

```text
python
>>> print(6 * 7)
42
```

Pressione `Ctrl+D` para voltar ao shell. Para executar um arquivo:

```text
write exemplo.py print("oi do maiOs")
python exemplo.py
```

Para manter um servidor Python ativo enquanto usa o prompt, inicie o script
com `python server.py &`. O comando `python-stop` solicita que o servidor em
segundo plano pare. Enquanto ele estiver ativo, o CPython e a rede ficam
reservados para essa tarefa; comandos locais do shell continuam disponíveis.
Saída Python fica oculta para não sobrescrever a linha de comando. Comandos de
rede e `sqlite3` ficam indisponíveis até o servidor parar. `write` coleta o
texto antes de gravar no ext4 e aceita até 64 KiB.

O comando `sqlite3 [ARQUIVO]` abre um terminal SQL interativo; sem argumento,
usa `maios.db`. Encerre com `.quit` ou Ctrl+D. O mesmo banco fica disponível no
CPython por `import sqlite3`, incluindo a API DB-API padrão. Os arquivos de
banco são limitados a 4 MiB e precisam ter nomes simples no diretório atual.
Use o journal padrão `DELETE`; WAL não está disponível, e o VFS não oferece
bloqueios para acesso concorrente ao mesmo banco.

O kernel padrão usa CPython 3.11.18, compilado para x86_64 com um runtime freestanding.
O interpretador suporta scripts do ext4, REPL e os módulos built-in descritos
abaixo. `json` também está incluído: o pacote e seu acelerador `_json` ficam no
binário, sem exigir arquivos de biblioteca no ext4. O comando `python` mantém a
instância CPython ativa entre chamadas.

O módulo embutido `maiosfs` acessa arquivos do diretório atual no ext4:

```python
import maiosfs

maiosfs.write("nota.txt", "conteúdo")  # cria ou substitui; aceita str ou bytes
conteudo = maiosfs.read("nota.txt")    # retorna bytes
maiosfs.remove("nota.txt")
```

O módulo `sqlite3` usa o mecanismo SQLite 3.54.1 e o ext4 do maiOs. Exemplo:

```python
import sqlite3

db = sqlite3.connect("dados.db")
db.execute("CREATE TABLE IF NOT EXISTS notas (texto TEXT)")
db.execute("INSERT INTO notas VALUES (?)", ("ola",))
print(db.execute("SELECT texto FROM notas").fetchall())
db.commit()
db.close()
```

Por enquanto os nomes precisam ser simples, sem subdiretórios, e os arquivos
transferidos são limitados a 64 KiB.

O módulo CPython built-in `webserver` oferece um servidor HTTP sequencial.
Grave o script como `server.py` e execute `python server.py`:

```python
import webserver

def page(method, path, body):
    return "maiOs diz ola! Voce pediu " + path

webserver.serve(page)  # porta TCP 8070; também aceita webserver.serve(page, 8080)
```

O servidor mantém até 16 sessões em memória. `webserver.session()` retorna o
dicionário da requisição atual; os valores ficam disponíveis nas próximas
requisições que enviarem o cookie de sessão. O servidor cria o cookie
`maios_session` quando necessário, com `HttpOnly` e `SameSite=Lax`:

```python
import webserver

def page(method, path, body):
    session = webserver.session()
    session["visitas"] = session.get("visitas", 0) + 1
    return "Visitas nesta sessão: " + str(session["visitas"])

webserver.serve(page)
```

As sessões existem somente enquanto o processo do servidor estiver ativo; ao
atingir 16 sessões, uma sessão antiga é substituída. `session()` só pode ser
chamada durante o callback de uma requisição. Durante a execução do servidor,
`Ctrl+C` interrompe `webserver.serve()` e retorna ao terminal do maiOs.
Para execução em segundo plano, use `python server.py &` e encerre com
`python-stop`.

Com `make run`, o QEMU encaminha `127.0.0.1:8070` do host para o maiOs. Acesse
`http://127.0.0.1:8070/`. O callback recebe método, caminho e corpo como `bytes`
e deve retornar `str` ou `bytes`. O corpo é lido conforme `Content-Length`, até
16 KiB. O servidor mantém até oito conexões, recebendo requisições e enviando
respostas sem aguardar uma conexão lenta antes de avançar as outras. O callback
Python continua processando uma requisição por vez; enquanto ele estiver em
execução, a rede não avança. A resposta do callback é limitada a 16 KiB.
Respostas usam HTTP 200; requisições malformadas e erros do callback recebem
400 e 500, respectivamente.

O alvo `make install-python-stdlib` instala ou atualiza somente `/python311.zip`
na imagem ext4, com CPython e os pacotes puros Django 5.2.19, asgiref 3.13.0 e
sqlparse 0.6.1. Execute esse alvo explicitamente depois de atualizar o código
empacotado. `make run` reutiliza a imagem existente sem substituir arquivos.
Como o servidor HTTP permanece ativo, inicie-o em segundo plano no terminal do
maiOs com `python django &`; assim o prompt continua disponível. Acesse
`http://127.0.0.1:8070/` no host e use `python-stop` para encerrar o servidor.
A aplicação demonstra Django via WSGI e responde na rota `/`. O exemplo usa
`USE_TZ=False`, pois a imagem ainda não inclui uma base de dados de fusos
horários. Os wheels usados na compilação estão em `third_party/django_wheels/`.

O shell inclui `django-admin startproject NOME` e `django-admin startapp NOME`.
Por exemplo, `django-admin startproject site` cria `site/` no diretório atual;
depois, `cd site` e `django-admin startapp core` cria a aplicação `core/`.
Para iniciar o projeto e liberar o terminal para outras tarefas, ainda dentro
de `site/`, use `django-admin runserver &`. Ele serve a aplicação WSGI na porta
8070, encaminhada para `http://127.0.0.1:8070/`; use `python-stop` para
encerrá-lo. Sem `&`, o servidor ocupa o terminal até receber Ctrl+C. Enquanto
estiver em segundo plano, o CPython e os comandos de rede ficam indisponíveis
para outras tarefas.

O shell interativo por SSH também aceita `django-admin runserver &`. No
console do maiOs, inicie o SSH com `ssh-server`. Na sessão SSH, entre na pasta
do projeto e execute o comando. O prompt volta enquanto o Django inicia na
porta 8070. Digite `exit` para fechar a sessão SSH. O Django continua ativo após a desconexão. Use
`python-stop` no shell SSH ou no console do maiOs para encerrá-lo.

Use `ssh-server &` para iniciar o SSH em segundo plano na porta 22 e liberar
o terminal local. Para escolher outra porta, use `ssh-server PORTA &`.
O servidor aceita uma sessão por vez e volta a escutar após a desconexão.
Use `ssh-stop` no terminal local para encerrá-lo. O SSH não impede o uso de outros
programas Linux. Ele grava o próprio `/bin/sh` no ext4 e por isso não inicia num disco
em que `/bin` é um link, como o de uma instalação com os pacotes base do Arch.

Após `django-admin runserver &`, execute `django-perf` para consultar as etapas
de inicialização e o tempo total, inclusive enquanto ela estiver em andamento.
Se a inicialização falhar em segundo plano, o comando também mostra o trecho
final da saída Python. Os tempos usam o relógio do escalonador (resolução de
10 ms) e podem divergir do relógio real sob emulação.
O comando usa os templates oficiais empacotados com o wheel Django e grava os
arquivos no ext4. O `runserver` do maiOs usa o servidor WSGI do kernel porque o
port não oferece sockets POSIX gerais. Arquivos estáticos gerados do admin e do
Django REST Framework são mantidos em um cache de até 2 MiB durante a execução
do servidor. Reinicie o servidor para atualizar esses arquivos; arquivos
estáticos próprios são relidos do disco.
O CPython do maiOs compila o módulo `array`, usado por `sqlite3` durante a
inicialização de `django.contrib.auth` e `django.contrib.admin`. Para usar o
admin, mantenha os apps e middlewares padrão do projeto, rode
`django-admin migrate` e crie um usuário administrador com
`django-admin createsuperuser` antes de acessar `/admin/`.

O driver abre imagens criadas pelo `mkfs.ext4` com as opções padrão: blocos de 1, 2 ou
4 KiB, `flex_bg`, `64bit` e checksums (`metadata_csum` ou o antigo `uninit_bg`), até 1024
grupos (128 GiB com blocos de 4 KiB, 8 GiB com os de 1 KiB):

- Os checksums são conferidos em cada leitura de metadados. Um que não confere é um erro
  de leitura, e a montagem falha se for o do superbloco ou de um descritor de grupo; o
  `e2fsck -f` corrige.
- Um diretório com índice de hashes (`dir_index`) é lido em sequência. Ao ganhar uma
  entrada, ele perde o índice; o `e2fsck -fyD` o refaz.
- Se o Linux caiu com a imagem montada, o maiOS pode recusá-la (diagnóstico 12): rode
  `e2fsck -f` nela. Isso acontece com o recurso `orphan_file`, ligado por padrão no
  e2fsprogs 1.47. O maiOS recupera o próprio log sozinho.
- Arquivos têm até 4 GiB; os maiores aparecem, mas não abrem. Partições, `bigalloc`,
  `inline_data`, `fast_commit`, cotas e criptografia não são suportados.
- Imagens com blocos de 1 KiB continuam funcionando. O `make disk-4k` refaz a
  imagem (ou a de `MAIOS_DISK=...`) com blocos de 4 KiB, `flex_bg` e checksums: feche o
  QEMU antes. Ele copia tudo para uma imagem nova, compara as duas e só então as troca; a
  antiga fica em `images/ext4-5g.img.antes-4k`, que pode ser apagada depois. Atributos
  estendidos, que o maiOS não usa, não são copiados.

A navegação por diretórios é limitada a 48 níveis.
Os arquivos novos usam extents: um trecho de até 32768 blocos seguidos ocupa uma
entrada de 12 bytes, em vez de um ponteiro por bloco, e o alocador procura blocos
seguidos. O formato vem da marca de cada inode, então uma imagem pode misturar os
dois. As imagens novas já saem com extents. Numa antiga, feche o QEMU, faça uma
cópia dela e rode `make extents`, que também converte os arquivos existentes; as
versões do maiOS sem extents não montam a imagem depois disso.
O driver usa um cache de blocos de 4 MiB (8 MiB com blocos de 4 KiB) com escrita adiada: gravações só
marcam o bloco como sujo, e no fim de cada operação de arquivos (quando o fs
lock é solto) os blocos sujos vão ao disco em ordem, com blocos contíguos
juntados num pedido só (até 32 KiB). Alocar um bloco escrevia bitmap,
descritor de grupo, superbloco, inode e dados em pedidos separados; agora cada
bloco vai uma vez por operação. Arquivos Linux abertos para escrita guardam o
trecho alterado e regravam só esses blocos no `fsync`/`close`.

O journal protege os metadados de uma queda de energia ou de o QEMU ser fechado no
meio de uma gravação. O formato é o JBD2 do Linux, no modo `ordered`, então o
Linux e o `e2fsck` também o recuperam:

- Cada operação de arquivos (criar, apagar, renomear...) entra inteira numa
  transação ou não entra. O conteúdo dos arquivos não passa pelo log, mas é gravado
  antes da transação que o referencia. Regravar um arquivo por cima não é atômico:
  uma queda pode deixar partes da versão nova e da antiga.
- O commit sai 1 s depois da última escrita, ou a cada 5 s sob escrita contínua, e
  na hora com `fsync`. Uma queda perde no máximo o que veio depois do último commit.
- No boot, o maiOS recupera o log e informa quantas transações refez. Com o sistema
  parado por alguns segundos, ou depois de `halt`, `reboot` e do desligamento, o log
  fica vazio e a imagem, limpa.
- Se uma gravação do journal falhar, o disco passa a só aceitar leitura até o próximo
  boot. O `about` mostra o estado e o número de commits.

As imagens novas já têm journal. Numa imagem criada antes disso, feche o QEMU, faça
uma cópia dela e rode `make journal` (ou `make journal MAIOS_DISK=...`): ele corrige
a imagem com o `e2fsck` e cria o journal com o `tune2fs`. Sem journal, o disco
funciona como antes, e uma queda durante a gravação pode corromper metadados.
Os comandos do Makefile que alteram a imagem recuperam o log antes; se usar o
`debugfs -w` à mão, rode primeiro `tools/replay-journal.sh IMAGEM`.

Evite montar a imagem simultaneamente no Linux e no QEMU.

O QEMU conecta uma E1000 com rede de usuário. No boot, o kernel procura a placa
PCI Intel 8086:100E, habilita acesso à memória e bus mastering, reseta o
dispositivo e mostra o endereço MAC. O driver configura anéis TX/RX de oito
descritores e oferece `e1000_send` e `e1000_receive` com polling. A camada de
rede implementa ARP, cabeçalhos/checksum IPv4 e ICMP Echo (`ping`), com
configuração estática `10.0.2.15/24` e gateway `10.0.2.2`; `ifconfig` mostra
essa configuração e `ping` sem argumento testa o gateway. A pilha também faz
configuração DHCP no boot (com fallback estático), transporte UDP e consulta DNS
de registros IPv4 tipo A. Use `dhcp` para renovar a configuração, `ifconfig` para
ver IP/máscara/gateway/DNS, e `dns exemplo.com` para resolver um nome. TCP
implementa conexões de saída e `accept` sequencial para uma conexão por vez. O
built-in CPython `webserver` usa essa API; retransmissão avançada e múltiplas
conexões simultâneas ainda não são suportadas. O comando `tcp IP PORT` testa o
handshake de saída e fecha a conexão. HTTPS usa BearSSL 0.6, valida certificados
contra raízes incluídas no kernel e lê a data do RTC. `make run` ativa RDRAND
no CPU virtual do QEMU para semear o TLS. O cliente HTTP/1.1 envia GET e POST,
envia corpos e lê respostas com `Content-Length`, `Transfer-Encoding: chunked`
ou delimitadas pelo fechamento da conexão. `https HOST [CAMINHO]` exibe o corpo;
`https-post HOST CAMINHO CORPO` envia formulário; `https-save HOST CAMINHO ARQUIVO`
transfere o corpo em fluxo para o ext4, sem manter a resposta toda na RAM. A
API também aceita um callback de destino para encaminhar os dados recebidos.
A pilha oferece `curl https://HOST/CAMINHO` para exibir respostas GET e
`curl -o ARQUIVO https://HOST/CAMINHO` para salvar o corpo no diretório atual do
ext4. A implementação aceita somente HTTPS, exibe até 2048 caracteres
imprimíveis no terminal e não implementa todas as opções do curl convencional.
A lista de autoridades certificadoras é uma fotografia do
repositório do sistema usado na compilação e precisa ser atualizada para manter
a validação compatível com futuras mudanças de certificados.
O cliente Git implementa descoberta HTTP, leitura de packs, descompressão,
verificação SHA-1, resolução de deltas e checkout. `git clone URL [DIRETORIO]`
descobre a branch padrão anunciada pelo servidor, cria o diretório, instala os
objetos e grava o checkout e metadados básicos em `.git`. O pack recebido fica
no arquivo oculto `.git-pack` dentro do clone. `git refs` lista referências e
`git fetch HOST REPO_PATH REF ARQUIVO_PACK` baixa um pack e atualiza o checkout
no diretório atual. Exemplo:

```text
git clone https://github.com/knechtel/read-text.git
git refs github.com /DONO/REPO.git
git fetch github.com /DONO/REPO.git refs/heads/main repo.pack
```

O suporte atual limita packs a 2048 objetos e objetos individuais a 4 MiB;
refs de tags anotadas e repositórios que usam SHA-256 ainda não são suportados.

Exemplos:

```text
write notas oi mundo
cat notas
ls
mkdir docs
cd docs
pwd
cd ..
```

## Sinais

Programas Linux recebem sinais como no Linux: `sigaction` com handler,
máscara, pilha alternativa e `SA_RESTART`, `kill`, `tgkill`, `sigqueue`,
`sigsuspend`, `sigtimedwait`, `alarm` e `setitimer(ITIMER_REAL)`. O fim de um
filho gera `SIGCHLD`, escrever em um pipe sem leitor gera `SIGPIPE`, e uma falha
de memória gera `SIGSEGV` em vez de parar a CPU. Quem envia só enfileira o sinal
e acorda o destino; a entrega ocorre quando a thread volta ao modo usuário, no
fim da chamada de sistema ou no tick do escalonador
(`src/linux/linux_signal.c`). `nanosleep`, `select` e `pselect6` agora esperam de
verdade e são interrompidos por sinais.

### Sessões e controle de jobs

Cada processo tem um grupo e uma sessão (`setpgid`, `setsid`), e cada terminal
tem uma sessão dona e um grupo em primeiro plano (`tcsetpgrp`), em
`src/linux/linux_job.c`. Com isso o bash tem controle de jobs: Ctrl+Z, `jobs`,
`fg`, `bg` e `kill %1`, também com pipelines.

- Ctrl+C (`SIGINT`), Ctrl+\ (`SIGQUIT`) e Ctrl+Z (`SIGTSTP`) vão só para o grupo
  em primeiro plano, a não ser que ele desligue `ISIG` no termios (como fazem o
  Vim e o nano). Um programa morto por sinal termina com o código 128 + número
  do sinal: 130 para Ctrl+C.
- Um processo parado continua com `SIGCONT`, e o pai fica sabendo por `SIGCHLD`
  e por `waitpid` com `WUNTRACED` e `WCONTINUED`.
- Quem lê o terminal em segundo plano recebe `SIGTTIN`; quem o configura,
  `SIGTTOU`. Quando o terminal some ou o líder da sessão sai, os processos dela
  recebem `SIGHUP`.
- `/dev/tty` e `dup` de um descritor do console funcionam.

Cada `run` cria um processo numa tabela única, líder de uma sessão nova
(`linux_launch`, em `src/linux/linux_console.h`), e vários rodam ao mesmo tempo:

- Cada terminal do desktop tem a própria tela, entrada, modo do termios, tamanho e
  grupo em primeiro plano. O do modo texto é `/dev/tty1`; os das janelas, `/dev/tty2`
  a `/dev/tty11`. Ctrl+C vale só para o terminal em foco.
- Mudar o tamanho da janela envia `SIGWINCH`; fechá-la, `SIGHUP`. Quem ignora o
  `SIGHUP` continua sem terminal. Sair do desktop fecha todas.
- Há 16 ptys (`/dev/pts/0` a `/dev/pts/15`), para quem abre `/dev/ptmx`, como o SSH.
- São no máximo 192 tarefas somadas, contando as threads; o Firefox usa umas 140.

Limites atuais: o programa iniciado direto pelo shell do maiOS (`run`, `vi`) não
para com Ctrl+Z, porque esse shell não tem `fg`; use o bash para isso. A leitura de um
pty não bloqueia. Não há `ITIMER_VIRTUAL` nem `ITIMER_PROF`. No modo texto só há um
terminal, e o shell espera o programa acabar.

## Organização do código

Os módulos C agrupados em `src/` seguem o subsistema responsável por eles.

- `src/net/` reúne o driver E1000, a pilha de rede, HTTPS e o shell SSH.
- `src/fs/` reúne o ext4 e o driver de bloco VirtIO.
- `src/linux/` reúne a camada de compatibilidade Linux, o carregador ELF e os adaptadores de arquivos, PTY e sockets.
- `src/packages/` reúne o gerenciador de pacotes e a integração com os repositórios do Arch.
- `src/ui/` reúne o console (`console.c`, `ansi.c`), o teclado, a tela de login, a autenticação local e o desktop (`desktop.c` e `gui_*.c`; `gui_tiling.c` divide a tela entre as janelas e `gui_config.c` lê a configuração).
- `src/shell/` reúne o terminal: linha de comando (`shell.c`), Tab (`autocomplete.c`), execução de programas (`run.c`) e um `cmd_*.c` por família de comandos. Para criar um comando, escreva a função e acrescente uma linha à tabela no fim do `cmd_*.c`.

- `src/kernel/` reúne o ponto de entrada do kernel, o escalonador, a memória, o LAPIC/timer (`apic.c`), a leitura da MADT (`acpi.c`), a partida dos APs (`smp.c`), o lock global (`klock.c`), os dados por CPU (`percpu.c`), o TLB shootdown (`tlb.c`), o controle de energia e a libc freestanding.
- `src/arch/x86_64/` reúne o código de boot, o trampolim dos APs (`ap_trampoline.s`), os linker scripts e o `grub.cfg`.
- `include/` reúne os cabeçalhos públicos (`net.h`, `ext4.h`, `virtio_blk.h`, `scheduler.h`)
  usados também pelos ports em `third_party/`.
- `images/` guarda as imagens de disco ext4 (não versionadas).

Todas as saídas de compilação ficam em `build/`: objetos em `build/maios/<módulo>/`,
os kernels `build/kernel-cpython.elf` e `build/kernel-pvh.elf` e a ISO `build/maios-grub.iso`.

## Requisitos

- GCC com suporte a compilação `-m64`
- GNU `ld`, `make` e `qemu-system-x86_64`
- `mke2fs` (pacote e2fsprogs), para criar `images/ext4-2g.img`
- `python3`, para os scripts de build (stdlib do Python, Firefox, Dropbear)
- `python3.11`, exigido pelo `configure` do port do CPython

## Testes

```sh
make test       # testes em C e Python que rodam no hospedeiro
make boot-test  # gera a ISO, sobe no QEMU com um disco vazio e confere a serial
make guest-test # várias sessões no desktop, sinais, jobs, scripts, arquivos, FIFO, inotify, /proc, rede e pacman, dentro do maiOS no QEMU
```

O GitHub Actions (`.github/workflows/ci.yml`) roda os três a cada push na
`main` e em cada pull request.

## Compilar e executar

```sh
make
make run
```

O QEMU tenta usar KVM para acelerar a CPU e volta à emulação TCG se KVM não
estiver disponível. Para forçar a emulação, execute `make run QEMU_ACCEL=tcg`.
O acesso a `/dev/kvm` e a virtualização habilitada no host são necessários
para usar KVM.

O terminal aparece na tela do emulador. Para sair do QEMU, use `Ctrl+C` no
terminal ou `Ctrl+Alt+G` para liberar o mouse e depois feche a janela.

No primeiro boot com um disco ext4 sem conta local, escolha um usuário e
confirme uma senha de pelo menos 12 caracteres. O MaiOS grava o usuário, o salt
aleatório e o verificador PBKDF2-HMAC-SHA256 em `/.maios-login`. Contas já
gravadas continuam válidas. Use `logout` no console ou no terminal gráfico
para voltar ao login. O Dropbear continua autenticando por chave SSH.

No login gráfico, use Tab ou o mouse para selecionar os controles. O botão
Configurações alterna o formato do relógio entre 12 e 24 horas. O indicador de
rede lê o estado do link da E1000 e o de áudio sinaliza a ausência de driver.
O botão Desligar aparece em máquinas QEMU com ACPI PIIX4 disponível.

Use `date` ou `time` no terminal para consultar a data e a hora local de São
Paulo (UTC−3), exibidas como `DD/MM/AAAA HH:MM:SS`. O relógio interno da VM
continua em UTC; a exibição usa um deslocamento fixo, sem ajuste automático de
horário de verão.

Se sua instalação do QEMU não aceitar um ELF Multiboot diretamente com
`-kernel`, será necessário empacotar o mesmo `build/kernel-cpython.elf` em uma imagem de
boot Multiboot (por exemplo, com GRUB).

Para iniciar pelo GRUB em uma ISO, instale as ferramentas do host. No Arch
(incluindo Omarchy):

```sh
sudo pacman -S grub xorriso mtools
```

No Debian/Ubuntu:

```sh
sudo apt install grub-pc-bin grub-common xorriso mtools
```

Depois execute:

```sh
make run-grub
```

O maiOS abre o desktop gráfico automaticamente após o login, quando o GRUB
fornece um framebuffer compatível. Ele oferece um menu iniciar, cursor
controlado pelo mouse e janelas de terminal, arquivos e informações do sistema.
O terminal da janela aceita os comandos do maiOS. Pressione Esc no desktop, com
as janelas fechadas, para voltar ao console. Digite `win` para reabrir o desktop.
O alvo `run-pvh` apresenta o login no console de texto.
No terminal gráfico, pressione Tab para completar comandos e caminhos; quando
houver várias opções, elas são listadas no terminal.

As janelas ficam lado a lado, no estilo do Hyprland: cada janela nova divide ao
meio o espaço da que estava em foco. `MOD` é a tecla Super ou a Alt esquerda; use
Alt se o sistema hospedeiro ficar com os atalhos de Super.

| Atalho | Ação |
|---|---|
| MOD+Enter, MOD+E, MOD+B | terminal novo, Arquivos, Firefox |
| MOD+Espaço | menu de aplicativos |
| MOD+Q ou MOD+W | fecha a janela |
| MOD+setas, MOD+Tab | muda o foco (que também segue o mouse) |
| MOD+Shift+setas | troca a janela de lugar com a vizinha |
| MOD+`-` / MOD+`=` (com Shift: altura) | diminui ou aumenta a janela |
| MOD+J | troca a divisão entre lado a lado e uma sobre a outra |
| MOD+V ou MOD+T | solta a janela ou a devolve à divisão |
| MOD+F, MOD+N | tela cheia, minimiza (sem janela, restaura) |
| MOD+1 a MOD+0, MOD+`,` e MOD+`.` | áreas de trabalho 1 a 10, anterior e seguinte |
| MOD+Shift+1 a 0 | leva a janela para a área de trabalho |
| MOD+C, MOD+Shift+R | abre a configuração, recarrega |
| MOD+Shift+M | sai do desktop |
| MOD+botão esquerdo, MOD+botão direito | move, redimensiona com o mouse |

A configuração fica em `/etc/maios/desktop.conf`, com sintaxe parecida com a do
Hyprland: espaçamento, bordas, cores, barra de título, dock e atalhos
(`bind = MOD SHIFT, G, exec, git status`). MOD+C a abre no editor, já com os valores
iniciais se o arquivo não existe, e salvar aplica na hora. Uma linha inválida é
pulada e indicada no alto da tela. Se o arquivo tiver algum `bind`, só valem os
atalhos dele. `layout = floating` volta às janelas soltas. Enquanto um programa Linux
roda num terminal ou no Firefox, os atalhos não funcionam: o desktop espera ele
terminar.

Em **Arquivos**, use as setas e Enter para navegar e abrir um arquivo de texto,
ou F4 para criar um arquivo na pasta atual. No editor, Ctrl+S salva e Esc volta;
se houver alterações não salvas, pressione Esc novamente para descartá-las.
O editor aceita arquivos de até 8192 bytes e sua tela usa caracteres ASCII.
No terminal gráfico, `edit ARQUIVO` abre o arquivo indicado ou prepara um novo;
caminhos relativos partem do diretório atual do terminal. Em qualquer janela, F2
maximiza ou restaura e F3 minimiza ou restaura; também é possível
usar os botões da janela e da barra de tarefas.

O terminal, o editor e o navegador HTTP compartilham uma área de transferência.
Arraste o mouse com o botão esquerdo para selecionar:

| Onde | Copiar | Colar | Mais |
|---|---|---|---|
| Terminal | Ctrl+Shift+C | Ctrl+Shift+V | |
| Editor | Ctrl+C | Ctrl+V | Ctrl+X recorta, Ctrl+A seleciona tudo, Shift+setas selecionam |
| Navegador HTTP | Ctrl+C | Ctrl+V (no endereço) | Ctrl+A seleciona a página, Ctrl+L ou um clique seleciona o endereço |

Ctrl+Insert e Shift+Insert copiam e colam nas três. No terminal os atalhos valem
também com um programa Linux aberto, como o bash ou o Vim, que recebem o texto em
UTF-8 e, se pedirem, marcado como colado (`ESC[?2004h`): o bash só executa as linhas
depois do Enter. Na linha de comando do maiOS, as quebras de linha viram espaços. A
área de transferência guarda até 32 KiB, é apagada no logout e ainda não alcança o
Firefox nem o NetSurf.

Em **Iniciar → Navegador HTTP**, digite um endereço como
`http://10.0.2.2:8000/` e pressione Enter. Clique no botão `/` ao lado do
endereço para inserir uma barra. Use as setas para rolar e Esc para fechar.
A janela exibe texto simples e o texto extraído de HTML, com limite de 16 KiB
por resposta. Páginas que exigem HTTPS, JavaScript ou imagens
precisam de outro navegador.

O menu **Iniciar → NetSurf** aparece quando o pacote `netsurf-maios` está
instalado. Esta versão usa o frontend framebuffer de 640 × 400 e foi compilada com
JavaScript desativado.

O NetSurf e o Firefox abrem em janelas, ao lado dos terminais. O quadro deles tem
tamanho fixo (640 × 400 e 960 × 680) e é ampliado ou reduzido para caber na janela.
F10 fecha o navegador em foco, e F11 o maximiza.

Para gerar o pacote novamente num host Linux x86-64, baixe o arquivo
`netsurf-all-3.11.tar.gz` da distribuição do NetSurf e execute
`python3 tools/netsurf/build.py netsurf-all-3.11.tar.gz`. A compilação usa
`gperf`, `bison`, `flex`, `pkg-config` e as bibliotecas de desenvolvimento
de curl, OpenSSL, JPEG, PNG, Expat e zlib do host. O resultado em `build/`
pode ser instalado no maiOS com `pacman -U ARQUIVO.pkg.tar.zst`.

O alvo `grub-iso` gera `build/maios-grub.iso`; `run-grub` inicia essa ISO no QEMU e
anexa a imagem ext4 do maiOS.
# maiOs



![maiOS - Login Screen](https://blogger.googleusercontent.com/img/b/R29vZ2xl/AVvXsEgPx2Pi06t9SEhpPXhcH3g4Lg-0TRsGXGSu4WQZy8wnLmcFFy_jmmGCyHwl-xw24uDWmH49nbq3nBZROKHowW-v4hakZlJD-TO1hLpM-e94InGDbZxJUQLiM-KyuZBF3y8X2DD6OlUylQy2D1RwAu1DScD3jKOzwe6QrHQRlfSqq8EmrJkcVXOeHPcfXMgb/s1672/a_clean_ubuntu_style_login_screen_for_maios_a_pur.png)

![maiOs Screenshot](https://blogger.googleusercontent.com/img/b/R29vZ2xl/AVvXsEgTsg2vuQcrlStiIY5_Tqh2T8DM3M4yojyXUZ44qFUIirYsi551iLQWFJinNlyAYR3P5njbA8WGyhs3Xw_RDNdcftYUzHhyphenhyphenzW-N_J30U1BqJMSYhvNC9ocf5ToM6LJq0fKhBUusqVGWPwNMvV9nqDgZLMxxkbjkN3s_L6Dw60YAhjD9U0_7qSQFm4Rwo4yd/s1920/screenshot-2026-12-09_18-04-06.png)

## Licença

Copyright (C) 2026 Maiquel Knechtel

O maiOS é software livre, distribuído sob a GNU General Public License versão 3
(veja [`LICENSE`](LICENSE)), sem nenhuma garantia. Os componentes de terceiros
mantêm as próprias licenças: veja
[`THIRD_PARTY_LICENSES.md`](THIRD_PARTY_LICENSES.md).
