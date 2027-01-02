#include "ext4.h"
#include "ext4_inode.h"
#include "journal.h"
#include "crc32c.h"
#include "scheduler.h"
#include "virtio_blk.h"
#include "fslock.h"

/* O disco pode ter blocos de 1, 2 ou 4 KiB (block_size, lido na montagem). As
 * funções públicas falam sempre em unidades de 1 KiB (ext4.h). */
#define BLOCK_MAX 4096u
#define UNIT_SIZE 1024u
#define SUPER_SIZE 1024u
#define MAX_GROUPS 1024u /* 8 GiB com blocos de 1 KiB, 128 GiB com os de 4 KiB */
#define DESC_MAX 64u
#define MAX_FILE_UNITS 4194304u /* 4 GiB */
#define MAX_PATH_DEPTH 48u /* railties tem arquivos 18 níveis abaixo da raiz */
#define ROOT_INODE 2u
/* Mapeamento direto por hash do número do bloco (cache_slot). Com
 * `bloco % entradas`, os bitmaps e tabelas de inode de todos os grupos (a
 * cada 8192 blocos) caíam na mesma entrada: alocar lendo o bitmap de um
 * grupo expulsava o bitmap sujo do anterior e forçava uma gravação a cada
 * ~4 blocos escritos. */
#define BLOCK_CACHE_MAX 4096u
#define BLOCK_CACHE_BYTES (8u * 1024u * 1024u)
#define JOURNAL_INODE 8u
#define COMPAT_HAS_JOURNAL 0x04u
#define INCOMPAT_RECOVER 0x04u
#define INCOMPAT_EXTENTS 0x40u
#define INCOMPAT_64BIT 0x80u
#define INCOMPAT_FLEX_BG 0x200u
#define INCOMPAT_CSUM_SEED 0x2000u
#define COMPAT_DIR_INDEX 0x20u
#define COMPAT_ORPHAN_FILE 0x1000u
#define RO_ORPHAN_PRESENT 0x10000u
#define INODE_INDEXED 0x1000u /* em i_flags: diretório com índice de hashes */
#define INODE_EXTENTS 0x80000u /* em i_flags: o mapa é uma árvore de extents */
/* Uma transação espera esse silêncio, ou no máximo esse tempo, pelo commit. */
#define COMMIT_QUIET_MS 1000u
#define COMMIT_LIMIT_MS 5000u
/* Espaço livre abaixo do qual vale confirmar para reaproveitar os liberados. */
#define LOW_SPACE_BLOCKS 4096u

static uint8_t mounted;
static uint8_t super[SUPER_SIZE];
static uint8_t group_descs[MAX_GROUPS][DESC_MAX];
static uint32_t block_size=1024,desc_size=32;
static uint32_t blocks_count, inodes_count, blocks_per_group, inodes_per_group;
static uint32_t inode_size, first_data_block, group_count;
static uint32_t active_inode;
static uint8_t active_inode_data[128];
static uint32_t read_inode;
static uint8_t read_inode_data[128];
typedef struct {
    uint32_t stack[MAX_PATH_DEPTH + 1];
    char names[MAX_PATH_DEPTH][EXT4_NAME_MAX + 1];
    uint32_t depth, inode;
} ext4_directory_t;
extern int maios_background_ssh_context(void);
static ext4_directory_t default_directory, background_directory, ssh_directory, job_directory;
static unsigned int background_directory_task, job_directory_task;

static ext4_directory_t *current_directory(void)
{
    if (maios_background_ssh_context()) return &ssh_directory;
    if (job_directory_task && task_current_id() == job_directory_task) return &job_directory;
    return background_directory_task && task_current_id() == background_directory_task
        ? &background_directory : &default_directory;
}

void ext4_capture_background_directory(void)
{
    background_directory = *current_directory();
}

void ext4_use_background_directory(void)
{
    background_directory_task = task_current_id();
}

void ext4_release_background_directory(void)
{
    background_directory_task = 0;
}

/* A job (pacman in the desktop) runs in its own task with its own directory,
 * so its chdir calls do not move the terminals' directory and vice versa. */
void ext4_capture_job_directory(void)
{
    job_directory = *current_directory();
}

void ext4_use_job_directory(void)
{
    job_directory_task = task_current_id();
}

void ext4_release_job_directory(void)
{
    job_directory_task = 0;
}

#define cwd_stack (current_directory()->stack)
#define cwd_names (current_directory()->names)
#define cwd_depth (current_directory()->depth)
#define cwd_inode (current_directory()->inode)
static int mount_error;
extern int64_t maios_realtime_offset(void);
uint32_t ext4_time(void)
{
    int64_t now = maios_realtime_offset() + (int64_t)(scheduler_time_ns() / 1000000000u);
    return now > 0 && now <= (int64_t)UINT32_MAX ? (uint32_t)now : 1u;
}
/* Cache de blocos com escrita adiada: block_write() só marca o bloco sujo, e
 * cache_flush() grava os sujos em ordem de bloco, juntando sequências
 * contíguas num pedido só, quando a operação de arquivos termina (fs lock
 * solto por completo, ver fslock.h) ou quando falta lugar no cache.
 * Alocar um bloco escrevia bitmap, descritor de grupo, superbloco, o bloco
 * zerado, inode e por fim os dados, cada um num pedido ao disco; agora cada
 * bloco vai uma vez por operação. */
typedef struct {
    uint32_t block;
    uint8_t valid;
    uint8_t dirty;
} block_cache_entry_t;
static block_cache_entry_t block_cache[BLOCK_CACHE_MAX];
static uint8_t block_cache_data[BLOCK_CACHE_BYTES];
/* Potência de 2: 4096 entradas, ou 2048 com blocos de 4 KiB. */
static uint32_t cache_entries=BLOCK_CACHE_MAX,cache_shift=20;
static uint8_t *cache_data(const block_cache_entry_t *entry)
{
    return block_cache_data+(size_t)(entry-block_cache)*block_size;
}
static block_cache_entry_t *cache_slot(uint32_t b)
{
    return &block_cache[(uint32_t)(b * 2654435761u) >> cache_shift];
}
static unsigned int dirty_count;
/* Gravações do cache ou FLUSHes que falharam desde o boot. Muitas acontecem sem
 * ninguém para receber o erro (ao soltar o fs lock); ext4_sync() compara este
 * contador com o que cada interessado já viu. */
static uint32_t write_errors;
/* Estatísticas (about): blocos passados a block_write, gravações do cache,
 * gravações forçadas por falta de lugar e pedidos de escrita ao disco. */
static uint64_t stat_block_writes, stat_flushes, stat_room_flushes, stat_write_requests;

/* Com journal, o cache só tem sujos blocos de dados; os de metadados ficam na
 * transação aberta (journal.c) até o commit, que sempre cai entre duas
 * operações completas. Sem journal, tudo passa pelo cache, como descrito acima. */
static uint8_t journaled;
static uint8_t use_extents; /* arquivos novos; os antigos dizem no i_flags */
static uint8_t super_home[SUPER_SIZE]; /* superbloco como está no disco */
/* Liberados na transação aberta: até o commit, os metadados no disco ainda
 * apontam para eles, e gravar outros dados ali estragaria o arquivo antigo. */
static uint8_t pending_free[MAX_GROUPS][BLOCK_MAX];
static uint8_t pending_groups[MAX_GROUPS];
static uint32_t pending_count;
/* Antes deste grupo não há um trecho de 8 blocos livres (allocate_run_start). */
static uint32_t run_group;
static uint32_t change_count; /* muda a cada escrita: ver ext4_journal_service() */
static uint32_t replayed_transactions;
static uint64_t stat_commits, stat_commit_blocks;

void ext4_cache_stats(uint64_t *block_writes, uint64_t *flushes, uint64_t *room_flushes,
                      uint64_t *write_requests)
{
    *block_writes = stat_block_writes;
    *flushes = stat_flushes;
    *room_flushes = stat_room_flushes;
    *write_requests = stat_write_requests;
}

static uint16_t rd16(const uint8_t *p) { return p[0] | (uint16_t)p[1]<<8; }
static uint32_t rd32(const uint8_t *p) { return rd16(p) | (uint32_t)rd16(p+2)<<16; }
static void wr16(uint8_t *p,uint16_t v) { p[0]=v; p[1]=v>>8; }
static void wr32(uint8_t *p,uint32_t v) { wr16(p,v); wr16(p+2,v>>16); }
static void zero(uint8_t *p,size_t n) { for(size_t i=0;i<n;i++) p[i]=0; }
static void copy(uint8_t *d,const uint8_t *s,size_t n) { for(size_t i=0;i<n;i++) d[i]=s[i]; }
static int same(const char *a,const char *b) { while(*a&&*a==*b){a++;b++;}return *a==*b; }

/* O virtio-blk conta em setores de 512 bytes e pedidos de até 32 KiB. */
static uint32_t disk_sector_of(uint32_t block){return block*(block_size/512);}
static uint32_t blocks_per_request(void){return VIRTIO_BLK_MAX_READ_BLOCKS*1024/block_size;}
static int disk_read(uint32_t block,uint32_t count,uint8_t *data){
    return virtio_blk_read_blocks(disk_sector_of(block),count*(block_size/1024),data);
}
static int disk_write(uint32_t block,uint32_t count,const uint8_t *data){
    return virtio_blk_write_blocks(disk_sector_of(block),count*(block_size/1024),data);
}

static int cache_flush(void){
    if(!dirty_count)return 1;
    stat_flushes++;
    static uint16_t order[BLOCK_CACHE_MAX]; /* protegido pelo fs lock */
    unsigned int n=0;
    for(unsigned int i=0;i<cache_entries;i++)
        if(block_cache[i].valid&&block_cache[i].dirty){
            unsigned int j=n++;
            while(j&&block_cache[order[j-1]].block>block_cache[i].block){order[j]=order[j-1];j--;}
            order[j]=(uint16_t)i;
        }
    static uint8_t run[VIRTIO_BLK_MAX_READ_BLOCKS*1024];
    int ok=1;
    for(unsigned int i=0;i<n;){
        uint32_t first=block_cache[order[i]].block,count=0;
        while(i+count<n&&count<blocks_per_request()&&
              block_cache[order[i+count]].block==first+count){
            copy(run+count*block_size,cache_data(&block_cache[order[i+count]]),block_size);count++;
        }
        stat_write_requests++;
        int written=disk_write(first,count,run);
        for(uint32_t k=0;k<count;k++){
            block_cache_entry_t *entry=&block_cache[order[i+k]];
            entry->dirty=0;
            /* Uma escrita que falhou pode ter mudado o disco ou não: o bloco
               sai do cache e a próxima leitura busca o que ficou lá. */
            if(!written)entry->valid=0;
        }
        if(!written)ok=0;
        i+=count;
    }
    dirty_count=0;
    if(!ok)write_errors++;
    return ok;
}
/* Vai reaproveitar a entrada para outro bloco: se ela tem dados ainda não
 * gravados, grava todos os sujos de uma vez (sequências juntas). */
static int cache_make_room(block_cache_entry_t *entry,uint32_t b){
    if(entry->valid&&entry->dirty&&entry->block!=b){stat_room_flushes++;return cache_flush();}
    return 1;
}
/* Conteúdo do bloco no próprio cache ou na transação: vale até a próxima
 * chamada que leia ou grave blocos. */
static const uint8_t *block_view(uint32_t b){
    if(b>=blocks_count)return 0;
    if(journaled){
        const uint8_t *open=journal_find(b);
        if(open)return open;
    }
    block_cache_entry_t *entry=cache_slot(b);
    if(entry->valid&&entry->block==b)return cache_data(entry);
    if(!cache_make_room(entry,b))return 0;
    entry->valid=0;
    if(!disk_read(b,1,cache_data(entry)))return 0;
    entry->block=b;entry->valid=1;entry->dirty=0;
    return cache_data(entry);
}
static int block_read(uint32_t b,uint8_t *p){
    const uint8_t *data=block_view(b);
    if(data)copy(p,data,block_size);
    return data!=0;
}
/* Conteúdo de arquivo: vai direto ao lugar, antes do commit que o referencia. */
static int data_write(uint32_t b,const uint8_t *p){
    if(b>=blocks_count||(journaled&&journal_aborted()))return 0;
    change_count++;
    block_cache_entry_t *entry=cache_slot(b);
    if(!cache_make_room(entry,b))return 0;
    stat_block_writes++;
    copy(cache_data(entry),p,block_size);
    entry->block=b;entry->valid=1;
    if(!entry->dirty){entry->dirty=1;dirty_count++;}
    if(dirty_count>=cache_entries/2)return cache_flush();
    return 1;
}
static void cache_forget(uint32_t b){
    block_cache_entry_t *entry=cache_slot(b);
    if(!entry->valid||entry->block!=b)return;
    if(entry->dirty)dirty_count--;
    entry->valid=entry->dirty=0;
}
static int block_write(uint32_t b,const uint8_t *p){
    if(!journaled)return data_write(b,p);
    if(b>=blocks_count)return 0;
    change_count++;
    cache_forget(b);
    return journal_write(b,p);
}

#include "ext4_csum.h"

static int journal_set_recovery(int needed){
    uint32_t flags=rd32(super_home+96);
    wr32(super_home+96,needed?flags|INCOMPAT_RECOVER:flags&~INCOMPAT_RECOVER);
    super_stamp(super_home);
    return virtio_blk_write_block(2,super_home);
}
static void journal_written(uint32_t b,const uint8_t *data){
    if(b==super_block())copy(super_home,data+super_offset(),SUPER_SIZE);
    block_cache_entry_t *entry=cache_slot(b);
    if(entry->valid&&entry->dirty)return;
    copy(cache_data(entry),data,block_size);entry->block=b;entry->valid=1;entry->dirty=0;
}
static const journal_host_t journal_host={journal_set_recovery,journal_written};

/* Confirma a transação aberta (e, antes, grava os dados dela). Só entre duas
 * operações: o que estiver pela metade seria confirmado pela metade. */
static int journal_checkpoint(void){
    int ok=cache_flush(); /* uma falha nos dados não impede o commit, como no Linux */
    uint32_t count=journal_count();
    if(!count&&!journal_aborted())return ok;
    if(!journal_commit()){write_errors++;return 0;}
    stat_commits++;stat_commit_blocks+=count;
    for(uint32_t g=0;pending_count&&g<group_count;g++)
        if(pending_groups[g]){zero(pending_free[g],BLOCK_MAX);pending_groups[g]=0;if(g<run_group)run_group=g;}
    pending_count=0;
    return ok;
}
/* No início de cada operação que escreve: garante lugar para ela inteira. A
 * maior apaga um arquivo espalhado por todos os grupos (ver ext4_mount_impl). */
static void journal_reserve(void){
    if(!journaled||journal_aborted())return;
    if(journal_count()>journal_capacity()/2||
       (pending_count&&rd32(super+12)<pending_count+LOW_SPACE_BLOCKS))(void)journal_checkpoint();
}
/* Chamada ao soltar o fs lock. Com journal, o commit espera o prazo. */
static int release_flush(void){
    if(!journaled)return cache_flush();
    journal_reserve();
    return 1;
}
/* Fim da gravação de um arquivo: o erro ainda tem quem o receba. */
static int finish_flush(void){return journaled?!journal_aborted():cache_flush();}
/* A posição do inode na tabela do grupo. */
static uint32_t inode_position(uint32_t ino,uint32_t *offset){
    uint32_t at=(ino-1)%inodes_per_group*inode_size;
    *offset=at%block_size;
    return rd32(group_desc((ino-1)/inodes_per_group)+8)+at/block_size;
}
static void (*inode_changed)(uint32_t inode);
void ext4_set_inode_changed(void (*changed)(uint32_t inode)){inode_changed=changed;}
/* Lê e grava só os 128 bytes clássicos; inode_write() mantém o resto. */
static int inode_read(uint32_t ino,uint8_t *out){
    uint32_t offset;
    if(!ino||ino>inodes_count)return 0;
    const uint8_t *table=block_view(inode_position(ino,&offset));
    if(!table||!inode_sum_ok(ino,table+offset))return 0;
    copy(out,table+offset,128);return 1;
}
static int inode_write(uint32_t ino,const uint8_t *in){
    static uint8_t table[BLOCK_MAX];uint32_t offset;
    if(!ino||ino>inodes_count)return 0;
    if(inode_changed)inode_changed(ino);
    uint32_t block=inode_position(ino,&offset);
    for(uint8_t attempt=0;attempt<3;attempt++){
        if(!block_read(block,table))continue;
        copy(table+offset,in,128);
        inode_sum_store(ino,table+offset);
        if(block_write(block,table))return 1;
    }
    return 0;
}
/* Um inode novo começa zerado: a parte extra pode ter sobras do anterior (como
 * atributos), ou lixo se a tabela nunca foi inicializada. */
static int inode_clear(uint32_t ino){
    static uint8_t table[BLOCK_MAX];uint32_t offset,block=inode_position(ino,&offset);
    if(!block_read(block,table))return 0;
    zero(table+offset,inode_size);
    if(inode_size>=160){
        wr16(table+offset+128,32);              /* i_extra_isize */
        wr32(table+offset+144,ext4_time());     /* i_crtime */
    }
    inode_sum_store(ino,table+offset);
    return block_write(block,table);
}
static int allocate_inode(uint32_t *ino,int dir){
    static uint8_t map[BLOCK_MAX];
    for(uint32_t g=0;g<group_count;g++) {
        uint8_t *desc=group_desc(g);
        uint32_t limit=group_inode_limit(g),bit;
        if(!rd16(desc+14)||!limit)continue;
        if(!inode_bitmap_read(g,map))return 0;
        int found=0;
        for(bit=0;bit<limit;bit++)if(!(map[bit>>3]&(1u<<(bit&7)))){map[bit>>3]|=1u<<(bit&7);found=1;break;}
        if(!found)continue;
        if(!inode_bitmap_write(g,map))return 0;
        /* Como no Linux, um grupo com inodes tem o bitmap de blocos no disco. */
        if((group_flags(g)&GROUP_BLOCK_UNINIT)&&(!block_bitmap_read(g,map)||!block_bitmap_write(g,map)))return 0;
        /* Inodes nunca usados no fim da tabela, que o e2fsck nem lê. */
        if(group_csum&&rd16(desc+28)>inodes_per_group-bit-1)wr16(desc+28,(uint16_t)(inodes_per_group-bit-1));
        *ino=g*inodes_per_group+bit+1;
        wr16(desc+14,rd16(desc+14)-1);
        if(dir)wr16(desc+16,rd16(desc+16)+1);
        uint32_t free_inodes=rd32(super+16);if(free_inodes)wr32(super+16,free_inodes-1);
        return group_desc_write(g)&&super_save()&&inode_clear(*ino);
    }
    return 0;
}
/* Marca como usado o bloco livre `bit` do grupo, cujo bitmap é `map`. */
static int take_block(uint32_t g,uint32_t bit,uint8_t *map,uint32_t *block){
    uint8_t *desc=group_desc(g);
    map[bit>>3]|=1u<<(bit&7);
    if(!block_bitmap_write(g,map))return 0;
    *block=group_first(g)+bit;
    wr16(desc+12,rd16(desc+12)-1);
    uint32_t free_blocks=rd32(super+12);if(free_blocks)wr32(super+12,free_blocks-1);
    return group_desc_write(g)&&super_save();
}
static uint8_t block_map[BLOCK_MAX]; /* das funções que alocam e liberam blocos */
static int allocate_block(uint32_t *block){
    uint8_t *map=block_map;
    for(uint32_t g=0;g<group_count;g++) {
        uint8_t *desc=group_desc(g);
        uint32_t limit=group_block_limit(g),bit;
        if(!rd16(desc+12)||!limit)continue;
        if(!block_bitmap_read(g,map))return 0;
        const uint8_t *pending=pending_free[g];
        for(bit=0;bit<limit;bit++)
            if(!((map[bit>>3]|pending[bit>>3])&(1u<<(bit&7))))return take_block(g,bit,map,block);
    }
    return 0;
}
/* Bloco para continuar um extent: `goal`, se estiver livre; senão o começo de
 * um trecho livre, para o próximo poder ser contíguo; senão qualquer um. */
static int allocate_block_near(uint32_t goal,uint32_t *block){
    uint8_t *map=block_map;
    if(goal>=first_data_block&&goal<blocks_count){
        uint32_t g=(goal-first_data_block)/blocks_per_group,bit=(goal-first_data_block)%blocks_per_group;
        if(!block_bitmap_read(g,map))return 0;
        if(!((map[bit>>3]|pending_free[g][bit>>3])&(1u<<(bit&7))))return take_block(g,bit,map,block);
    }
    for(;run_group<group_count;run_group++){
        uint8_t *desc=group_desc(run_group);
        if(rd16(desc+12)<8)continue;
        if(!block_bitmap_read(run_group,map))return 0;
        for(uint32_t byte=0;byte<group_block_limit(run_group)/8;byte++)
            if(!map[byte]&&!pending_free[run_group][byte])return take_block(run_group,byte*8,map,block);
    }
    return allocate_block(block);
}

static const uint8_t zero_block[BLOCK_MAX];
static int allocate_zero_block(uint32_t *block) {
    if(!allocate_block(block))return 0;
    return block_write(*block,zero_block);
}
/* Libera blocos seguidos, com uma escrita por grupo. */
static int free_run(uint32_t block,uint32_t count){
    if(block<first_data_block||block>=blocks_count||count>blocks_count-block)return 0;
    while(count){
        uint32_t group=(block-first_data_block)/blocks_per_group,bit=(block-first_data_block)%blocks_per_group;
        uint32_t limit=group_block_limit(group),n=0;
        uint8_t *desc=group_desc(group),*map=block_map;
        if(!block_bitmap_read(group,map))return 0;
        for(;n<count&&bit+n<limit;n++){
            uint32_t at=bit+n;uint8_t mask=(uint8_t)(1u<<(at&7));
            if(!(map[at>>3]&mask))return 0;
            map[at>>3]&=(uint8_t)~mask;
        }
        if(!n||!block_bitmap_write(group,map))return 0;
        if(journaled){
            for(uint32_t at=bit;at<bit+n;at++)pending_free[group][at>>3]|=(uint8_t)(1u<<(at&7));
            for(uint32_t i=0;i<n;i++){journal_forget(block+i);cache_forget(block+i);}
            pending_groups[group]=1;pending_count+=n;
        }else if(group<run_group)run_group=group;
        wr16(desc+12,rd16(desc+12)+n);wr32(super+12,rd32(super+12)+n);
        if(!group_desc_write(group)||!super_save())return 0;
        block+=n;count-=n;
    }
    return 1;
}
static int free_block(uint32_t block){return free_run(block,1);}

/* Folha do mapa de blocos: conteúdo de arquivo, a não ser que quem pediu o
 * regrave com block_write() (diretórios e links). */
static int allocate_data_block(uint32_t *block) {
    if(!allocate_block(block))return 0;
    return data_write(*block,zero_block);
}

/* i_blocks conta setores de 512 bytes. */
static void count_block(uint8_t *raw){wr32(raw+28,rd32(raw+28)+block_size/512);}

#include "ext4_extents.h"

/* O bloco físico do bloco lógico: 1, 2 (buraco, só sem create) ou 0 (erro). */
static int inode_map_block(uint32_t ino,uint8_t *raw,uint32_t logical,int create,uint32_t *result) {
    if(rd32(raw+32)&INODE_EXTENTS)return extent_map_block(ino,raw,logical,create,result);
    static uint8_t table[BLOCK_MAX];
    /* 12 ponteiros diretos e árvores de 1, 2 e 3 níveis. `span` é quantos blocos
       cada ponteiro da tabela atual cobre. */
    uint32_t per=block_size/4,slot=logical,level=0,span=1;
    if(logical>=12){
        logical-=12;level=1;
        while(logical>=span*per){
            logical-=span*per;span*=per;
            if(++level>3)return 0;
        }
        slot=11+level;
    }
    *result=0;
    uint32_t ptr=rd32(raw+40+slot*4);
    if(!ptr){
        if(!create)return 2;
        if(!(level?allocate_zero_block(&ptr):allocate_data_block(&ptr)))return 0;
        wr32(raw+40+slot*4,ptr);count_block(raw);
        if(!inode_write(ino,raw))return 0;
    }
    while(level--){
        uint32_t entry=logical/span*4,child;
        if(!block_read(ptr,table))return 0;
        child=rd32(table+entry);
        if(!child){
            if(!create)return 2;
            if(!(level?allocate_zero_block(&child):allocate_data_block(&child)))return 0;
            wr32(table+entry,child);
            if(!block_write(ptr,table))return 0;
            count_block(raw);
            if(!inode_write(ino,raw))return 0;
        }
        ptr=child;logical%=span;span/=per;
    }
    *result=ptr;return 1;
}

/* Abre o journal do inode 8 e, se o disco não foi desmontado, o recupera.
 * 1, 0 (inválido) ou -1 (só o e2fsck resolve). */
static int journal_start(void){
    uint8_t raw[128];uint32_t *map=journal_map();
    /* Externo ou noutro inode: o mke2fs e o tune2fs não fazem isso sozinhos. */
    if(rd32(super+224)!=JOURNAL_INODE)return -1;
    if(!inode_read(JOURNAL_INODE,raw)||(rd16(raw)&0xF000)!=0x8000)return 0;
    uint32_t length=rd32(raw+4)/block_size;
    if(length>JOURNAL_MAX_BLOCKS)return -1;
    for(uint32_t i=0;i<length;i++)
        if(inode_map_block(JOURNAL_INODE,raw,i,0,&map[i])!=1||map[i]>=blocks_count)return 0;
    int opened=journal_open(length,blocks_count,block_size,&journal_host,&replayed_transactions);
    if(opened!=1)return opened;
    /* Cada operação precisa caber na metade livre da transação: um bitmap e um
     * descritor por grupo, inodes, diretórios e blocos indiretos. */
    if(journal_capacity()/2<group_count+group_count/descs_per_block()+64)return -1;
    if(!virtio_blk_read_block(2,super))return 0;
    if(rd32(super+96)&INCOMPAT_RECOVER){
        wr32(super+96,rd32(super+96)&~INCOMPAT_RECOVER);
        super_stamp(super);
        if(!virtio_blk_write_block(2,super)||!virtio_blk_flush())return 0;
    }
    copy(super_home,super,SUPER_SIZE);
    wr32(super+96,rd32(super+96)|INCOMPAT_RECOVER); /* vai nos commits */
    journaled=1;
    return 1;
}

static int ext4_mount_impl(void){
    if(mounted&&journaled)(void)(journal_checkpoint()&&journal_quiesce());
    mounted=0; mount_error=0;
    (void)cache_flush();
    journaled=0;journal_reset();replayed_transactions=0;pending_count=0;
    for(uint32_t g=0;g<MAX_GROUPS;g++)
        if(pending_groups[g]){zero(pending_free[g],BLOCK_MAX);pending_groups[g]=0;}
    for(size_t i=0;i<BLOCK_CACHE_MAX;++i){block_cache[i].valid=0;block_cache[i].dirty=0;}
    dirty_count=0;
    fs_lock_set_flush(release_flush);
    if(!virtio_blk_init()){mount_error=1;return 0;}
    if(!virtio_blk_read_block(2,super)){mount_error=2;return 0;}
    if(rd16(super+56)!=0xef53||rd32(super+24)>2||rd16(super+88)<128){mount_error=4;return 0;}
    uint32_t compat=rd32(super+92), incompat=rd32(super+96), ro=rd32(super+100);
    if((compat&~(0x59u|COMPAT_HAS_JOURNAL|COMPAT_DIR_INDEX|COMPAT_ORPHAN_FILE))||
       (incompat&~(0x02u|INCOMPAT_RECOVER|INCOMPAT_EXTENTS|INCOMPAT_64BIT|INCOMPAT_FLEX_BG|INCOMPAT_CSUM_SEED))||
       (ro&~(0x4bu|RO_GDT_CSUM|RO_DIR_NLINK|RO_METADATA_CSUM|RO_ORPHAN_PRESENT))||
       ((incompat&INCOMPAT_RECOVER)&&!(compat&COMPAT_HAS_JOURNAL))){mount_error=6;return 0;}
    /* O Linux caiu com arquivos abertos já apagados: só o e2fsck os libera. */
    if(ro&RO_ORPHAN_PRESENT){mount_error=12;return 0;}
    block_size=1024u<<rd32(super+24);
    cache_entries=BLOCK_CACHE_MAX;cache_shift=20;
    while(cache_entries*block_size>BLOCK_CACHE_BYTES){cache_entries/=2;cache_shift++;}
    metadata_csum=(ro&RO_METADATA_CSUM)!=0;group_csum=metadata_csum||(ro&RO_GDT_CSUM);
    if(metadata_csum&&(super[373]!=1||rd32(super+SUPER_CSUM)!=crc32c(~0u,super,SUPER_CSUM))){mount_error=13;return 0;}
    csum_seed=incompat&INCOMPAT_CSUM_SEED?rd32(super+624):crc32c(~0u,super+104,16);
    desc_size=incompat&INCOMPAT_64BIT?rd16(super+254):32;
    blocks_count=rd32(super+4);inodes_count=rd32(super);first_data_block=rd32(super+20);blocks_per_group=rd32(super+32);inodes_per_group=rd32(super+40);inode_size=rd16(super+88);
    if(!blocks_count||((incompat&INCOMPAT_64BIT)&&rd32(super+336))||first_data_block!=(block_size==1024)||
       blocks_count<=first_data_block||
       !blocks_per_group||blocks_per_group>block_size*8||blocks_per_group%8||
       !inodes_per_group||inodes_per_group>block_size*8||inodes_per_group%8||
       inode_size>block_size||(inode_size&(inode_size-1))||(desc_size!=32&&desc_size!=64)){mount_error=5;return 0;}
    use_extents=(incompat&INCOMPAT_EXTENTS)!=0;run_group=0;
    group_count=(blocks_count-first_data_block+blocks_per_group-1)/blocks_per_group;
    if(!group_count||group_count>MAX_GROUPS||group_count*inodes_per_group<inodes_count){mount_error=7;return 0;}
    if(!group_descs_read()){mount_error=8;return 0;}
    if(compat&COMPAT_HAS_JOURNAL){
        int opened=journal_start();
        if(opened!=1){mount_error=opened<0?11:10;return 0;}
        /* A recuperação pode ter mudado qualquer bloco. */
        for(size_t i=0;i<BLOCK_CACHE_MAX;++i)block_cache[i].valid=0;
        if(!group_descs_read()){mount_error=8;return 0;}
    }
    for(uint32_t g=0;g<group_count;g++){
        uint8_t *desc=group_desc(g);
        /* Com flex_bg, os metadados de um grupo podem ficar em outro. */
        uint32_t first=incompat&INCOMPAT_FLEX_BG?first_data_block:group_first(g);
        uint32_t end=incompat&INCOMPAT_FLEX_BG?blocks_count:first+group_block_limit(g);
        uint32_t bitmap=rd32(desc),inodes=rd32(desc+4),table=rd32(desc+8);
        if(bitmap<first||bitmap>=end||inodes<first||inodes>=end||
           table<first||table>=end||table_blocks()>end-table||
           (desc_size==64&&(rd32(desc+32)||rd32(desc+36)||rd32(desc+40)))){
            mount_error=9;return 0;
        }
    }
    cwd_depth=0;cwd_inode=ROOT_INODE;cwd_stack[0]=ROOT_INODE;
    ssh_directory.depth=0;ssh_directory.inode=ssh_directory.stack[0]=ROOT_INODE;
    mounted=1;return 1;
}

/* Modo do inode, com a permissão de execução deduzida nos arquivos antigos. */
static uint16_t inode_mode(uint32_t ino,uint8_t *raw){
    uint16_t mode=rd16(raw);uint32_t block;const uint8_t *data;
    if((mode&0xF000)!=0x8000||rd32(raw+12)||(mode&0111)||rd32(raw+4)<4)return mode;
    if(inode_map_block(ino,raw,0,0,&block)!=1||!(data=block_view(block)))return mode;
    if((data[0]=='#'&&data[1]=='!')||(data[0]==0x7f&&data[1]=='E'&&data[2]=='L'&&data[3]=='F'))mode|=0111;
    return mode;
}
/* Conteúdo (ou entradas) alterado: mtime e ctime. */
static void inode_touch(uint32_t ino,uint8_t *raw,uint32_t time){
    if(!rd32(raw+12))wr16(raw,inode_mode(ino,raw));
    wr32(raw+12,time);wr32(raw+16,time);
}
/* Inode recém-criado: as três datas. */
static void inode_stamp(uint8_t *raw){
    uint32_t now=ext4_time();wr32(raw+8,now);wr32(raw+12,now);wr32(raw+16,now);
}

/* Nó do índice de hashes: o primeiro bloco ou um que parece vazio de ponta a
 * ponta. A cauda não serve para distinguir: o Linux deixa a antiga na raiz. */
static int dir_is_node(const uint8_t *raw,uint32_t index,const uint8_t *data){
    return (rd32(raw+32)&INODE_INDEXED)&&(!index||(!rd32(data)&&rd16(data+4)==block_size));
}
/* Bloco `index` do diretório e onde acabam as entradas dele. */
static const uint8_t *dir_view(uint32_t dir_ino,uint8_t *raw,uint32_t index,uint32_t *physical,uint32_t *limit){
    const uint8_t *data;
    if(inode_map_block(dir_ino,raw,index,0,physical)!=1||!(data=block_view(*physical)))return 0;
    *limit=block_size;
    if(!metadata_csum||dir_is_node(raw,index,data))return data;
    *limit=dir_space();
    return dir_has_tail(data)&&rd32(data+block_size-4)==dir_sum(dir_ino,raw,data)?data:0;
}
static int dir_write(uint32_t dir_ino,const uint8_t *raw,uint32_t physical,uint8_t *data){
    if(metadata_csum&&dir_has_tail(data))wr32(data+block_size-4,dir_sum(dir_ino,raw,data));
    return block_write(physical,data);
}
static uint32_t dir_blocks(const uint8_t *raw){return (rd32(raw+4)+block_size-1)/block_size;}
static uint8_t dir_data[BLOCK_MAX]; /* o bloco que dir_add() e as outras alteram */
/* O driver acrescenta entradas onde couberem, o que invalidaria o índice de
 * hashes: antes, o diretório volta a ser linear. Os nós do índice ganham a cauda
 * dos outros blocos. O e2fsck -D refaz o índice. */
static int dir_unindex(uint32_t dir_ino,uint8_t *raw){
    if(!(rd32(raw+32)&INODE_INDEXED))return 1;
    for(uint32_t b=0;metadata_csum&&b<dir_blocks(raw);b++){
        uint32_t physical,limit;
        const uint8_t *data=dir_view(dir_ino,raw,b,&physical,&limit);
        if(!data)return 0;
        if(limit!=block_size)continue;
        /* A raiz tem "." e ".."; os outros nós, uma entrada vazia do bloco todo. */
        uint32_t last=b?0:12,used=b?8:24;
        copy(dir_data,data,block_size);
        if(rd16(dir_data+last+4)!=block_size-last||(b&&rd32(dir_data)))return 0;
        zero(dir_data+used,block_size-used);
        wr16(dir_data+last+4,(uint16_t)(dir_space()-last));dir_tail(dir_data);
        if(!dir_write(dir_ino,raw,physical,dir_data))return 0;
    }
    wr32(raw+32,rd32(raw+32)&~INODE_INDEXED);
    return inode_write(dir_ino,raw);
}
/* Links de um diretório: o ".." de cada filho. Com dir_nlink, 1 é "muitos". */
static void dir_count_links(uint8_t *raw,int change){
    uint32_t links=rd16(raw+26);
    if(links<2)return;
    links+=(uint32_t)change;
    if(links>=65000&&(rd32(super+100)&RO_DIR_NLINK))links=1;
    wr16(raw+26,(uint16_t)links);
}

static int dir_lookup(uint32_t dir_ino,const char *name,uint32_t *ino,uint8_t *type){
    uint8_t raw[128];
    if(!inode_read(dir_ino,raw))return -1;
    for(uint32_t b=0;b<dir_blocks(raw);b++){
        uint32_t physical,limit;const uint8_t *data=dir_view(dir_ino,raw,b,&physical,&limit);
        if(!data)return -1;
        for(uint32_t off=0;off+8<=limit;){
            uint32_t n=rd32(data+off);uint16_t rec=rd16(data+off+4);uint8_t len=data[off+6];
            if(rec<8||off+rec>limit||len>rec-8)return -1;
            size_t k=0;while(name[k]&&k<len&&name[k]==(char)data[off+8+k])k++;
            if(name[k]==0&&k==len&&n){*ino=n;*type=data[off+7];return 1;}
            off+=rec;
        }
    }
    return 0;
}
static int dir_find(uint32_t dir_ino,const char *name,uint32_t *ino,uint8_t *type){
    return dir_lookup(dir_ino,name,ino,type)==1;
}
static int entry_find(const char *name,uint32_t *ino,uint8_t *type){return dir_find(cwd_inode,name,ino,type);}
static int dir_add(uint32_t dir_ino,const char *name,uint32_t ino,uint8_t type){
    uint8_t raw[128],*data=dir_data;size_t len=0;
    while(name[len])len++;
    if(!len||len>255||!inode_read(dir_ino,raw)||!dir_unindex(dir_ino,raw))return 0;
    uint32_t blocks=dir_blocks(raw);
    for(uint32_t b=0;b<blocks;b++){
        uint32_t physical,limit;const uint8_t *view=dir_view(dir_ino,raw,b,&physical,&limit);
        if(!view)return 0;
        copy(data,view,block_size);
        for(uint32_t off=0;off+8<=limit;){
            uint16_t rec=rd16(data+off+4);uint8_t old=data[off+6];
            if(rec<8||off+rec>limit||old>rec-8)return 0;
            /* Uma entrada apagada (inode 0) é reaproveitada inteira. */
            uint16_t need=rd32(data+off)?(uint16_t)((8+old+3)&~3):0;
            uint16_t entry_need=(uint16_t)((8+len+3)&~3);
            if(rec>=need+entry_need){
                if(need)wr16(data+off+4,need);
                uint32_t at=off+need;wr32(data+at,ino);wr16(data+at+4,rec-need);
                data[at+6]=len;data[at+7]=type;copy(data+at+8,(const uint8_t*)name,len);
                if(!dir_write(dir_ino,raw,physical,data))return 0;
                inode_touch(dir_ino,raw,ext4_time());return inode_write(dir_ino,raw);
            }
            off+=rec;
        }
    }
    uint32_t physical;
    if(inode_map_block(dir_ino,raw,blocks,1,&physical)!=1)return 0;
    zero(data,block_size);dir_tail(data);wr32(data,ino);wr16(data+4,(uint16_t)dir_space());data[6]=len;data[7]=type;copy(data+8,(const uint8_t*)name,len);
    if(!dir_write(dir_ino,raw,physical,data))return 0;
    wr32(raw+4,(blocks+1)*block_size);inode_touch(dir_ino,raw,ext4_time());return inode_write(dir_ino,raw);
}

static int dir_remove(uint32_t dir_ino,const char *name,uint32_t expected_ino){
    uint8_t raw[128],*data=dir_data;
    if(!inode_read(dir_ino,raw)||!rd32(raw+4))return 0;
    uint32_t blocks=dir_blocks(raw);
    for(uint32_t b=0;b<blocks;b++){
        uint32_t physical,limit;const uint8_t *view=dir_view(dir_ino,raw,b,&physical,&limit);
        if(!view)return 0;
        copy(data,view,block_size);
        for(uint32_t off=0;off+8<=limit;){
            uint32_t ino=rd32(data+off);uint16_t rec=rd16(data+off+4);uint8_t len=data[off+6];
            if(rec<8||off+rec>limit||len>rec-8)return 0;
            size_t n=0;while(name[n]&&n<len&&name[n]==(char)data[off+8+n])n++;
            if(ino==expected_ino&&name[n]==0&&n==len){
                wr32(data+off,0);
                if(!dir_write(dir_ino,raw,physical,data))return 0;
                inode_touch(dir_ino,raw,ext4_time());return inode_write(dir_ino,raw);
            }
            off+=rec;
        }
    }
    return 0;
}

static int directory_is_empty(uint32_t ino,const uint8_t *raw){
    for(uint32_t b=0;b<dir_blocks(raw);b++){
        uint32_t physical,limit;const uint8_t *data=dir_view(ino,(uint8_t *)raw,b,&physical,&limit);
        if(!data)return 0;
        for(uint32_t off=0;off+8<=limit;){
            uint32_t child=rd32(data+off);uint16_t rec=rd16(data+off+4);uint8_t len=data[off+6];
            if(rec<8||off+rec>limit||len>rec-8)return 0;
            if(child&&len&&!(len==1&&data[off+8]=='.')&&
               !(len==2&&data[off+8]=='.'&&data[off+9]=='.'))return 0;
            off+=rec;
        }
    }
    return 1;
}

static uint8_t tree_nodes[4][BLOCK_MAX]; /* um por nível: as duas funções recursam */
static int free_block_tree(uint32_t block,uint8_t level){
    if(!block)return 1;
    if(!level)return free_block(block);
    uint8_t *pointers=tree_nodes[level];
    if(block>=blocks_count||!block_read(block,pointers))return 0;
    for(uint32_t i=0;i<block_size/4;i++){
        uint32_t child=rd32(pointers+i*4);
        if(child&&!free_block_tree(child,(uint8_t)(level-1)))return 0;
    }
    return free_block(block);
}

/* Libera, na subárvore `*block`, os blocos lógicos a partir de `keep`. */
static int truncate_tree(uint32_t *block,uint8_t level,uint32_t keep){
    if(!*block)return 1;
    if(!keep){if(!free_block_tree(*block,level))return 0;*block=0;return 1;}
    if(!level)return 1;
    uint32_t span=1;for(uint8_t i=1;i<level;i++)span*=block_size/4;
    uint8_t *pointers=tree_nodes[level];int changed=0;
    if(!block_read(*block,pointers))return 0;
    for(uint32_t i=keep/span;i<block_size/4;i++){
        uint32_t child=rd32(pointers+i*4),before=child;
        if(!truncate_tree(&child,(uint8_t)(level-1),i==keep/span?keep%span:0))return 0;
        if(child!=before){wr32(pointers+i*4,child);changed=1;}
    }
    return !changed||block_write(*block,pointers);
}
/* Blocos depois do fim do arquivo são um erro para o e2fsck. */
static int truncate_blocks(uint32_t ino,uint8_t *raw,uint32_t keep){
    uint32_t free_before=rd32(super+12),first=0,count=1;int ok=1;
    if(rd32(raw+32)&INODE_EXTENTS)ok=extent_truncate(ino,raw,keep);
    else for(uint32_t slot=0;slot<15&&ok;slot++){
        uint8_t level=slot<12?0:(uint8_t)(slot-11);
        if(level)count*=block_size/4;
        if(keep<first+count){
            uint32_t pointer=rd32(raw+40+slot*4);
            ok=truncate_tree(&pointer,level,keep>first?keep-first:0);
            if(ok)wr32(raw+40+slot*4,pointer);
        }
        first+=count;
    }
    uint32_t freed=(rd32(super+12)-free_before)*(block_size/512),sectors=rd32(raw+28);
    wr32(raw+28,sectors>freed?sectors-freed:0);
    return ok;
}
/* Mais blocos do que `blocks` contíguos ocupariam (com os indiretos e o de
 * atributos): sobra de quando encolher um arquivo não os liberava. */
static int has_excess_blocks(const uint8_t *raw,uint32_t blocks){
    if(rd32(raw+32)&INODE_EXTENTS)return 0;
    uint32_t per=block_size/4,most=blocks+1;
    if(blocks>12)most++;
    if(blocks>12+per)most+=1+(blocks-12-1)/per;
    if(blocks>12+per+per*per)most+=2+(blocks-12-per)/(per*per);
    return rd32(raw+28)/(block_size/512)>most;
}

static int free_inode(uint32_t ino,int directory){
    uint32_t group=(ino-1)/inodes_per_group,index=(ino-1)%inodes_per_group;
    if(group>=group_count||index>=group_inode_limit(group))return 0;
    uint8_t *desc=group_desc(group),*map=block_map;
    if(!inode_bitmap_read(group,map)||!(map[index>>3]&(1u<<(index&7))))return 0;
    map[index>>3]&=(uint8_t)~(1u<<(index&7));
    if(!inode_bitmap_write(group,map))return 0;
    wr16(desc+14,rd16(desc+14)+1);
    if(directory&&rd16(desc+16))wr16(desc+16,rd16(desc+16)-1);
    wr32(super+16,rd32(super+16)+1);
    return group_desc_write(group)&&super_save();
}

/* Bloco de atributos estendidos (do Linux), que vários inodes podem dividir. */
static int release_attributes(uint32_t block){
    static uint8_t data[BLOCK_MAX];
    if(!block)return 1;
    if(!block_read(block,data)||rd32(data)!=0xea020000u)return 0;
    uint32_t users=rd32(data+4);
    if(users<2)return free_block(block);
    wr32(data+4,users-1);
    if(metadata_csum){
        wr32(data+16,0);
        wr32(data+16,crc32c(crc_number(crc_number(csum_seed,block),0),data,block_size));
    }
    return block_write(block,data);
}
/* Destino guardado no próprio inode, no lugar do mapa de blocos. */
static int is_fast_symlink(const uint8_t *raw){
    uint32_t attributes=rd32(raw+104)?block_size/512:0;
    return (rd16(raw)&0xF000)==0xA000&&!(rd32(raw+32)&INODE_EXTENTS)&&
           rd32(raw+28)==attributes&&rd32(raw+4)<=60;
}

static int remove_entry(const char *name,int want_directory){
    uint32_t ino,parent_ino=cwd_inode;uint8_t type,raw[128];
    if(!mounted||!name||!name[0]||same(name,".")||same(name,"..")||
       active_inode||!entry_find(name,&ino,&type)||!inode_read(ino,raw))return 0;
    uint16_t mode=rd16(raw);
    int is_directory=(mode&0xF000)==0x4000;
    uint16_t file_type=mode&0xF000;
    if(is_directory!=want_directory||
       (!is_directory&&file_type!=0x8000&&file_type!=0xA000&&file_type!=0x1000))return 0;
    if(read_inode==ino)return 0;
    if(is_directory&&!directory_is_empty(ino,raw))return 0;
    if(!dir_remove(parent_ino,name,ino))return 0;
    if(!is_directory&&rd16(raw+26)>1){
        wr16(raw+26,rd16(raw+26)-1);
        if(!rd32(raw+12))wr16(raw,inode_mode(ino,raw));
        wr32(raw+12,ext4_time());
        return inode_write(ino,raw);
    }

    int fast_symlink=is_fast_symlink(raw);
    if(!release_attributes(rd32(raw+104)))return 0;
    wr32(raw+104,0);
    if(rd32(raw+32)&INODE_EXTENTS){
        if(!extent_truncate(ino,raw,0))return 0;
    }else if(!fast_symlink){
        for(uint8_t i=0;i<12;i++){
            uint32_t block=rd32(raw+40+i*4);
            if(block&&!free_block(block))return 0;
        }
        if(!free_block_tree(rd32(raw+88),1)||
           !free_block_tree(rd32(raw+92),2)||
           !free_block_tree(rd32(raw+96),3))return 0;
    }
    if(is_directory){
        uint8_t parent[128];
        if(!inode_read(parent_ino,parent))return 0;
        if(rd16(parent+26)>2)dir_count_links(parent,-1);
        if(!inode_write(parent_ino,parent))return 0;
    }
    /* A deleted inode has no links and a deletion time; otherwise e2fsck
     * takes it for a live file that lost its directory entry. The driver has
     * no clock, so the time is fixed; a value below the inode count would be
     * read as an orphan list link. */
    wr16(raw+26,0);wr32(raw+20,1700000000u);
    if(!inode_write(ino,raw))return 0;
    return free_inode(ino,is_directory);
}

static int ext4_unlink_impl(const char *name){return remove_entry(name,0);}
static int ext4_rmdir_impl(const char *name){return remove_entry(name,1);}

static int delete_directory_contents(void){
    ext4_entry_t entries[1]; /* só a primeira entrada é usada; a função é recursiva */
    for(;;){
        int count=ext4_list(entries,sizeof(entries)/sizeof(entries[0]));
        if(count<0)return 0;
        if(count==0)return 1;
        const char *name=entries[0].name;
        if(entries[0].directory){
            if(!ext4_chdir(name))return 0;
            int deleted=delete_directory_contents();
            if(!ext4_chdir("..")||!deleted||!ext4_rmdir(name))return 0;
        }else if(!ext4_unlink(name))return 0;
    }
}

static int ext4_delete_impl(const char *name){
    uint32_t ino;uint8_t type;
    if(!mounted||!name||!name[0]||same(name,".")||same(name,"..")||active_inode||
       !entry_find(name,&ino,&type)||!ext4_chdir(name))return 0;
    int deleted=delete_directory_contents();
    if(!ext4_chdir("..")||!deleted)return 0;
    return ext4_rmdir(name);
}

static int ext4_rename_impl(const char *old_name,const char *new_name){
    uint32_t ino,destination;uint8_t source_type,destination_type,raw[128];
    if(!mounted||!old_name||!new_name||!old_name[0]||!new_name[0]||
       same(old_name,".")||same(old_name,"..")||same(new_name,".")||same(new_name,"..")||
       active_inode||!entry_find(old_name,&ino,&source_type)||
       !inode_read(ino,raw)||
       (((rd16(raw)&0xF000)!=0x8000)&&((rd16(raw)&0xF000)!=0xA000)&&((rd16(raw)&0xF000)!=0x1000))||
       read_inode==ino)return 0;
    if(same(old_name,new_name))return 1;
    if(entry_find(new_name,&destination,&destination_type)){
        if(destination==ino)return 1;
        if(destination_type==2||!remove_entry(new_name,0))return 0;
    }
    if(!dir_add(cwd_inode,new_name,ino,source_type))return 0;
    if(dir_remove(cwd_inode,old_name,ino))return 1;
    dir_remove(cwd_inode,new_name,ino);
    return 0;
}

static int ext4_list_impl(ext4_entry_t *entries,size_t capacity){
    uint8_t raw[128];if(!mounted||!inode_read(cwd_inode,raw))return -1;int count=0;
    for(uint32_t b=0;b<dir_blocks(raw);b++){
        uint32_t physical,limit;const uint8_t *data=dir_view(cwd_inode,raw,b,&physical,&limit);
        if(!data)return -1;
        for(uint32_t off=0;off+8<=limit;){uint32_t ino=rd32(data+off);uint16_t rec=rd16(data+off+4);uint8_t len=data[off+6];if(rec<8||off+rec>limit||len>rec-8)return -1;
            if(ino&&len&&!(len==1&&data[off+8]=='.')&&!(len==2&&data[off+8]=='.'&&data[off+9]=='.')){if((size_t)count<capacity){size_t n=len<EXT4_NAME_MAX?len:EXT4_NAME_MAX;copy((uint8_t*)entries[count].name,data+off+8,n);entries[count].name[n]=0;entries[count].directory=data[off+7]==2;}count++;}off+=rec;}
    }
    return count;
}
static int ext4_chdir_impl(const char *path){
    if(!mounted||!path||!*path)return 0;
    if(*path=='/'){cwd_depth=0;cwd_inode=ROOT_INODE;cwd_stack[0]=ROOT_INODE;}
    while(*path){
        while(*path=='/')path++;
        if(!*path)break;
        char component[EXT4_NAME_MAX+1];size_t n=0;
        while(path[n]&&path[n]!='/'){if(n==EXT4_NAME_MAX)return 0;component[n]=path[n];n++;}
        component[n]=0;path+=n;
        if(same(component,"."))continue;
        if(same(component,"..")){if(cwd_depth){cwd_depth--;cwd_inode=cwd_stack[cwd_depth];}continue;}
        uint32_t ino;uint8_t type;
        if(cwd_depth==MAX_PATH_DEPTH||!dir_find(cwd_inode,component,&ino,&type)||type!=2)return 0;
        copy((uint8_t*)cwd_names[cwd_depth],(const uint8_t*)component,n+1);
        cwd_depth++;cwd_inode=ino;cwd_stack[cwd_depth]=ino;
    }
    return 1;
}
static int ext4_pwd_impl(char *buffer,size_t capacity){
    size_t pos=0;if(!capacity)return 0;buffer[pos++]='/';
    for(uint32_t i=0;i<cwd_depth;i++){
        for(size_t j=0;cwd_names[i][j];j++){if(pos+1>=capacity)return 0;buffer[pos++]=cwd_names[i][j];}
        if(i+1<cwd_depth){if(pos+1>=capacity)return 0;buffer[pos++]='/';}
    }
    buffer[pos]=0;return 1;
}
static int symlink_target(uint32_t ino,uint8_t *raw,char *target,size_t capacity){
    if(!inode_read(ino,raw)||(rd16(raw)&0xF000)!=0xA000)return 0;
    uint32_t size=rd32(raw+4);if(!size||size>=capacity)return 0;
    if(is_fast_symlink(raw))copy((uint8_t*)target,raw+40,size);
    else {
        const uint8_t *block;uint32_t offset=0;
        while(offset<size){uint32_t physical;if(inode_map_block(ino,raw,offset/block_size,0,&physical)!=1||!(block=block_view(physical)))return 0;
            uint32_t count=size-offset;if(count>block_size)count=block_size;
            copy((uint8_t*)target+offset,block,count);offset+=count;}
    }
    target[size]=0;return 1;
}
static int path_append(char *path,size_t capacity,const char *component){
    size_t length=0,component_length=0;while(path[length])length++;while(component[component_length])component_length++;
    size_t separator=length>1; if(length+separator+component_length>=capacity)return 0;
    if(separator)path[length++]='/';
    copy((uint8_t*)path+length,(const uint8_t*)component,component_length+1);
    return 1;
}
static int ext4_resolve_path_impl(const char *path,char *resolved,size_t capacity,int allow_missing_leaf){
    if(!mounted||!path||!*path||!capacity)return 0;
    char old_directory[512],pending[512];if(!ext4_pwd_impl(old_directory,sizeof(old_directory)))return 0;
    size_t input_length=0;while(path[input_length]&&input_length<sizeof(pending)-1)input_length++;
    if(path[input_length])return 0;
    copy((uint8_t*)pending,(const uint8_t*)path,input_length+1);
    size_t base_length=0;
    if(path[0]=='/')base_length=1;
    else {while(old_directory[base_length])base_length++;}
    if(base_length>=sizeof(pending))return 0;
    char base[512];if(path[0]=='/'){base[0]='/';base[1]=0;}else copy((uint8_t*)base,(const uint8_t*)old_directory,base_length+1);
    unsigned int links=0;int ok=0;
    while(1){
        while(*pending=='/')for(size_t i=0;pending[i];i++)pending[i]=pending[i+1];
        if(!*pending){ok=1;break;}
        char component[EXT4_NAME_MAX+1],remainder[512];size_t n=0;
        while(pending[n]&&pending[n]!='/'){if(n>=EXT4_NAME_MAX)goto done;component[n]=pending[n];n++;}
        component[n]=0;size_t rest=0;while(pending[n]=='/')n++;
        while(pending[n+rest]){if(rest>=sizeof(remainder)-1)goto done;remainder[rest]=pending[n+rest];rest++;}
        remainder[rest]=0;
        for(size_t i=0;i<sizeof(pending);i++)pending[i]=0;
        if(same(component,".")){copy((uint8_t*)pending,(const uint8_t*)remainder,rest+1);continue;}
        if(same(component,"..")){
            size_t length=0;while(base[length])length++;
            if(length>1){while(length>1&&base[length-1]!='/')length--;if(length>1)length--;base[length]=0;}
            copy((uint8_t*)pending,(const uint8_t*)remainder,rest+1);continue;
        }
        if(!ext4_chdir_impl(base))goto done;
        uint32_t ino;uint8_t type,raw[128];
        if(!dir_find(cwd_inode,component,&ino,&type)){
            if(allow_missing_leaf&&!rest&&path_append(base,sizeof(base),component)){ok=1;break;}
            goto done;
        }
        if(!inode_read(ino,raw))goto done;
        uint16_t mode=rd16(raw)&0xF000;
        if(mode==0xA000||type==7){
            char target[512],combined[512];if(++links>16||!symlink_target(ino,raw,target,sizeof(target)))goto done;
            size_t t=0,r=0;while(target[t])t++;while(remainder[r])r++;
            if(t+r+(r?1:0)>=sizeof(combined))goto done;
            copy((uint8_t*)combined,(const uint8_t*)target,t);
            if(r){combined[t++]='/';copy((uint8_t*)combined+t,(const uint8_t*)remainder,r+1);}else combined[t]=0;
            if(target[0]=='/'){base[0]='/';base[1]=0;}
            copy((uint8_t*)pending,(const uint8_t*)combined,t+r+(r?2:1));
            continue;
        }
        if(rest&&mode!=0x4000&&type!=2)goto done;
        if(!path_append(base,sizeof(base),component))goto done;
        copy((uint8_t*)pending,(const uint8_t*)remainder,rest+1);
    }
done:
    if(ok){size_t length=0;while(base[length])length++;if(length>=capacity)ok=0;else copy((uint8_t*)resolved,(const uint8_t*)base,length+1);}
    ext4_chdir_impl(old_directory);
    return ok;
}
static int canonical_parent_leaf(const char *path,int allow_missing,
                                 char *parent,size_t parent_capacity,
                                 char *leaf,size_t leaf_capacity){
    char canonical[512];
    if(!ext4_resolve_path_impl(path,canonical,sizeof(canonical),allow_missing))return 0;
    size_t length=0,slash=(size_t)-1;while(canonical[length]){if(canonical[length]=='/')slash=length;length++;}
    size_t start=slash==(size_t)-1?0:slash+1,leaf_length=length-start;
    if(!leaf_length||leaf_length>=leaf_capacity)return 0;
    for(size_t i=0;i<=leaf_length;i++)leaf[i]=canonical[start+i];
    if(slash==(size_t)-1){if(parent_capacity<2)return 0;parent[0]='/';parent[1]=0;}
    else {size_t n=slash?slash:1;if(n>=parent_capacity)return 0;for(size_t i=0;i<n;i++)parent[i]=canonical[i];parent[n]=0;}
    return 1;
}
static int ext4_link_impl(const char *existing_path,const char *new_path){
    char original[512],source_parent[512],destination_parent[512],source_leaf[EXT4_NAME_MAX+1],destination_leaf[EXT4_NAME_MAX+1];
    uint32_t ino;uint8_t type,raw[128];
    if(!ext4_pwd_impl(original,sizeof(original))||
       !canonical_parent_leaf(existing_path,0,source_parent,sizeof(source_parent),source_leaf,sizeof(source_leaf))||
       !canonical_parent_leaf(new_path,1,destination_parent,sizeof(destination_parent),destination_leaf,sizeof(destination_leaf)))return 0;
    if(!ext4_chdir_impl(source_parent)||!entry_find(source_leaf,&ino,&type)||!inode_read(ino,raw))goto failed;
    uint16_t mode=rd16(raw)&0xF000;
    if((mode!=0x8000&&mode!=0xA000)||rd16(raw+26)==0xFFFF)goto failed;
    if(!ext4_chdir_impl(destination_parent))goto failed;
    {uint32_t existing;uint8_t existing_type;if(entry_find(destination_leaf,&existing,&existing_type))goto failed;}
    if(!dir_add(cwd_inode,destination_leaf,ino,type))goto failed;
    wr16(raw+26,rd16(raw+26)+1);
    if(!rd32(raw+12))wr16(raw,inode_mode(ino,raw));
    wr32(raw+12,ext4_time());
    if(!inode_write(ino,raw)){dir_remove(cwd_inode,destination_leaf,ino);goto failed;}
    ext4_chdir_impl(original);return 1;
failed:
    ext4_chdir_impl(original);return 0;
}
int ext4_resolve_path(const char *path,char *resolved,size_t capacity,int allow_missing_leaf){
    fs_lock_enter();int ok=ext4_resolve_path_impl(path,resolved,capacity,allow_missing_leaf);fs_lock_leave();return ok;
}
static int ext4_inode_number_impl(const char *path,uint32_t *result){
    char original[512],parent[512],leaf[EXT4_NAME_MAX+1];uint32_t ino;uint8_t type;
    if(!result||!ext4_pwd_impl(original,sizeof(original)))return 0;
    char canonical[512];
    if(!ext4_resolve_path_impl(path,canonical,sizeof(canonical),0))return 0;
    if(same(canonical,"/")){*result=ROOT_INODE;return 1;}
    if(!canonical_parent_leaf(canonical,0,parent,sizeof(parent),leaf,sizeof(leaf))||
       !ext4_chdir_impl(parent)||!entry_find(leaf,&ino,&type)){
        ext4_chdir_impl(original);return 0;
    }
    ext4_chdir_impl(original);*result=ino;return 1;
}
int ext4_inode_number(const char *path,uint32_t *inode){
    fs_lock_enter();int ok=ext4_inode_number_impl(path,inode);fs_lock_leave();return ok;
}
int ext4_inode_size(uint32_t ino,uint32_t *size){
    fs_lock_enter();
    uint8_t raw[128];
    int ok=mounted&&size&&inode_read(ino,raw);
    if(ok)*size=rd32(raw+4);
    fs_lock_leave();
    return ok;
}
static int ext4_readlink_impl(const char *path,char *target,size_t capacity){
    if(!path||!*path||!target||!capacity)return 0;
    char old_directory[512],input[512],parent_input[512],parent[512],leaf[EXT4_NAME_MAX+1];
    if(!ext4_pwd_impl(old_directory,sizeof(old_directory)))return 0;
    size_t length=0;while(path[length]&&length<sizeof(input)-1)length++;if(path[length])return 0;
    copy((uint8_t*)input,(const uint8_t*)path,length+1);
    char *slash=0;for(size_t i=0;i<length;i++)if(input[i]=='/')slash=&input[i];
    char *name=slash?slash+1:input;size_t name_length=0;while(name[name_length])name_length++;
    if(!name_length||name_length>EXT4_NAME_MAX)return 0;
    copy((uint8_t*)leaf,(const uint8_t*)name,name_length+1);
    if(slash){size_t parent_length=slash==input?1:(size_t)(slash-input);if(slash==input){parent_input[0]='/';parent_input[1]=0;}else{copy((uint8_t*)parent_input,(const uint8_t*)input,parent_length);parent_input[parent_length]=0;}}
    else {size_t old_length=0;while(old_directory[old_length])old_length++;copy((uint8_t*)parent_input,(const uint8_t*)old_directory,old_length+1);}
    if(!ext4_resolve_path_impl(parent_input,parent,sizeof(parent),0)||!ext4_chdir_impl(parent))goto failed;
    uint32_t ino;uint8_t type,raw[128];
    if(!dir_find(cwd_inode,leaf,&ino,&type)||!symlink_target(ino,raw,target,capacity))goto failed;
    ext4_chdir_impl(old_directory);
    size_t target_length=0;while(target[target_length])target_length++;return (int)target_length;
failed:
    ext4_chdir_impl(old_directory);
    return 0;
}
int ext4_readlink(const char *path,char *target,size_t capacity){
    fs_lock_enter();int length=ext4_readlink_impl(path,target,capacity);fs_lock_leave();return length;
}
static int ext4_entry_type_impl(const char *name){
    uint32_t ino;uint8_t type,raw[128];
    if(!mounted||!name||!name[0]||!entry_find(name,&ino,&type)||!inode_read(ino,raw))return 0;
    uint16_t mode=rd16(raw)&0xF000;
    if(mode==0x4000)return 2;
    if(mode==0xA000)return 3;
    if(mode==0x8000)return 1;
    return 0;
}
int ext4_entry_exists(const char *name){
    uint32_t ino;uint8_t type;
    fs_lock_enter();
    int result=mounted&&name&&*name?dir_lookup(cwd_inode,name,&ino,&type):-1;
    fs_lock_leave();
    return result;
}
int ext4_entry_type(const char *name){
    fs_lock_enter();int type=ext4_entry_type_impl(name);fs_lock_leave();return type;
}
/* Os tamanhos do driver têm 32 bits: um arquivo maior, do Linux, não abre. */
static int file_too_big(const uint8_t *raw){return (rd16(raw)&0xF000)==0x8000&&rd32(raw+108);}
static int ext4_read_start_impl(const char *name,uint32_t *size){
    uint32_t ino;uint8_t type;
    if(!mounted||!entry_find(name,&ino,&type)||type==2||!inode_read(ino,read_inode_data)||file_too_big(read_inode_data))return 0;
    read_inode=ino;*size=rd32(read_inode_data+4);return 1;
}
static int ext4_read_block_impl(uint32_t index,uint8_t *data){
    uint32_t block,units=block_size/UNIT_SIZE,part=index%units*UNIT_SIZE;
    if(!read_inode)return 0;
    index/=units; /* dali em diante, em blocos do disco */
    int mapped=inode_map_block(read_inode,read_inode_data,index,0,&block);
    if(mapped==2){zero(data,UNIT_SIZE);return 1;}
    if(mapped!=1 || block>=blocks_count)return 0;

    uint32_t size=rd32(read_inode_data+4);
    block_cache_entry_t *entry=cache_slot(block);
    if(size>=1024u*1024u && (!entry->valid || entry->block!=block)){
        /* Fetch consecutive blocks of this file with one disk request. */
        uint32_t count=1;
        uint32_t file_blocks=size/block_size+(size%block_size!=0);
        if(rd32(read_inode_data+32)&INODE_EXTENTS)
            count=extent_run(read_inode,read_inode_data,index,file_blocks-index);
        else
        while(count<blocks_per_request() && index+count<file_blocks){
            uint32_t next;
            if(inode_map_block(read_inode,read_inode_data,index+count,0,&next)!=1 ||
               next!=block+count || next>=blocks_count)break;
            ++count;
        }
        /* Os sujos do trecho vão antes ao disco. Gravados só depois da leitura
         * (cache_make_room abaixo), o lote traria de volta o conteúdo antigo. */
        for(uint32_t i=0;i<count;++i){
            block_cache_entry_t *cached=cache_slot(block+i);
            if(cached->valid&&cached->dirty&&cached->block==block+i){
                if(!cache_flush())return 0;
                break;
            }
        }
        static uint8_t batch[VIRTIO_BLK_MAX_READ_BLOCKS*1024];
        if(count>1 && disk_read(block,count,batch)){
            for(uint32_t i=0;i<count;++i){
                block_cache_entry_t *cached=cache_slot(block+i);
                if(!cache_make_room(cached,block+i))return 0;
                copy(cache_data(cached),batch+i*block_size,block_size);
                cached->block=block+i;
                cached->valid=1;
            }
        }
    }
    const uint8_t *view=block_view(block);
    if(view)copy(data,view+part,UNIT_SIZE);
    return view!=0;
}
static void ext4_read_end_impl(void){read_inode=0;zero(read_inode_data,sizeof(read_inode_data));}
static int ext4_write_begin_impl(const char *name, uint16_t mode){
    uint32_t ino;uint8_t type;
    if(!mounted||active_inode)return 0;
    if(entry_find(name,&ino,&type)) {
        if(type==2||type==5||!inode_read(ino,active_inode_data)||file_too_big(active_inode_data))return 0;
        if(!rd32(active_inode_data+12))inode_touch(ino,active_inode_data,ext4_time());
    } else {
        if(!allocate_inode(&ino,0))return 0;
        zero(active_inode_data,sizeof(active_inode_data));
        wr16(active_inode_data,(uint16_t)(0x8000 | mode));wr16(active_inode_data+26,1);
        if(use_extents)extent_init(active_inode_data);
        inode_stamp(active_inode_data);
        if(!inode_write(ino,active_inode_data)||!dir_add(cwd_inode,name,ino,1))return 0;
    }
    /* O tamanho antigo continua até o fim da gravação: um commit no meio dela
     * não pode deixar blocos depois do fim do arquivo. */
    active_inode=ino;
    return 1;
}
static int ext4_write_block_impl(uint32_t index,const uint8_t *data,size_t size){
    static uint8_t buffer[BLOCK_MAX];
    uint32_t block,units=block_size/UNIT_SIZE,logical=index/units,part=index%units*UNIT_SIZE;
    if(!active_inode||index>=MAX_FILE_UNITS||size>UNIT_SIZE)return 0;
    journal_reserve();
    uint64_t end=((uint64_t)index+1)*UNIT_SIZE;
    if(end>UINT32_MAX)end=UINT32_MAX;
    if(rd32(active_inode_data+4)<end)wr32(active_inode_data+4,(uint32_t)end);
    if(inode_map_block(active_inode,active_inode_data,logical,1,&block)!=1)return 0;
    if(units>1&&!block_read(block,buffer))return 0;
    zero(buffer+part,UNIT_SIZE);copy(buffer+part,data,size);return data_write(block,buffer);
}
/* Zera o último bloco depois do fim do arquivo: se ele crescer de novo, o que
 * havia ali não pode reaparecer. */
static int clear_tail(uint32_t ino,uint8_t *raw,uint32_t size){
    static uint8_t data[BLOCK_MAX];
    uint32_t block,used=size%block_size,at=used;
    if(!used)return 1;
    int mapped=inode_map_block(ino,raw,size/block_size,0,&block);
    if(mapped!=1)return mapped==2;
    if(!block_read(block,data))return 0;
    while(at<block_size&&!data[at])at++;
    if(at==block_size)return 1;
    zero(data+used,block_size-used);
    return data_write(block,data);
}
static int ext4_write_finish_at(uint32_t size,uint32_t time){
    if(!active_inode)return 0;
    journal_reserve();
    uint32_t blocks=size/block_size+(size%block_size!=0);
    int ok=1;
    if(rd32(active_inode_data+4)>size)ok=clear_tail(active_inode,active_inode_data,size);
    if(rd32(active_inode_data+4)>size||has_excess_blocks(active_inode_data,blocks))
        ok&=truncate_blocks(active_inode,active_inode_data,blocks);
    wr32(active_inode_data+4,size);
    wr32(active_inode_data+12,time);wr32(active_inode_data+16,time);
    ok&=inode_write(active_inode,active_inode_data);
    active_inode=0;zero(active_inode_data,sizeof(active_inode_data));return ok;
}
static int ext4_write_finish_impl(uint32_t size){return ext4_write_finish_at(size,ext4_time());}
static int ext4_write_impl(const char *name,const uint8_t *data,size_t size,uint16_t mode){
    if(size>UINT32_MAX-UNIT_SIZE||!ext4_write_begin_impl(name,mode))return 0;
    uint32_t blocks=(size+UNIT_SIZE-1)/UNIT_SIZE;
    for(uint32_t i=0;i<blocks;i++){
        size_t n=size-(size_t)i*UNIT_SIZE;if(n>UNIT_SIZE)n=UNIT_SIZE;
        if(!ext4_write_block_impl(i,data+(size_t)i*UNIT_SIZE,n)){ext4_write_finish_impl(i*UNIT_SIZE);return 0;}
    }
    return ext4_write_finish_impl((uint32_t)size);
}
static int ext4_mkdir_impl(const char *name){
    if(!mounted)return 0;
    uint32_t exists,ino,blk;uint8_t type,raw[128],*dir=dir_data;
    if(entry_find(name,&exists,&type))return 0;
    if(!allocate_inode(&ino,1)||!allocate_block(&blk))return 0;
    zero(raw,128);wr16(raw,0x41ed);wr16(raw+26,2);wr32(raw+4,block_size);count_block(raw);inode_stamp(raw);
    if(use_extents){extent_init(raw);extent_set_first(raw,blk);}else wr32(raw+40,blk);
    zero(dir,block_size);dir_tail(dir);wr32(dir,ino);wr16(dir+4,12);dir[6]=1;dir[7]=2;dir[8]='.';wr32(dir+12,cwd_inode);wr16(dir+16,(uint16_t)(dir_space()-12));dir[18]=2;dir[19]=2;dir[20]='.';dir[21]='.';
    if(!dir_write(ino,raw,blk,dir)||!inode_write(ino,raw)||!dir_add(cwd_inode,name,ino,2))return 0;
    uint8_t parent[128];if(inode_read(cwd_inode,parent)){dir_count_links(parent,1);inode_write(cwd_inode,parent);}return 1;
}
static int ext4_symlink_impl(const char *target,const char *name){
    if(!mounted||!target||!target[0]||!name||!name[0]||active_inode)return 0;
    size_t length=0;while(target[length]&&length<1024)length++;
    if(target[length]||length>1023)return 0;
    static uint8_t data[BLOCK_MAX];
    uint32_t exists,ino;uint8_t type,raw[128];
    if(entry_find(name,&exists,&type)||!allocate_inode(&ino,0))return 0;
    zero(raw,sizeof(raw));wr16(raw,0xA1FF);wr16(raw+26,1);inode_stamp(raw);wr32(raw+4,(uint32_t)length);
    /* Com 60 bytes não sobra o zero final: o Linux e o e2fsck exigem um bloco. */
    if(length<60)copy(raw+40,(const uint8_t*)target,length);
    else {
        if(use_extents)extent_init(raw);
        for(uint32_t offset=0,logical=0;offset<length;logical++){
            uint32_t block;size_t count=length-offset;if(count>block_size)count=block_size;
            if(inode_map_block(ino,raw,logical,1,&block)!=1)return 0;
            zero(data,block_size);copy(data,(const uint8_t*)target+offset,count);
            if(!block_write(block,data))return 0;
            offset+=(uint32_t)count;
        }
    }
    if(!inode_write(ino,raw)||!dir_add(cwd_inode,name,ino,7))return 0;
    return 1;
}

void ext4_space(uint64_t *blocks, uint64_t *free_blocks, uint64_t *inodes, uint64_t *free_inodes)
{
    *blocks = (uint64_t)blocks_count * (block_size / UNIT_SIZE); *inodes = inodes_count;
    *free_blocks = blocks_count ? (uint64_t)rd32(super + 12) * (block_size / UNIT_SIZE) : 0;
    *free_inodes = inodes_count ? rd32(super + 16) : 0;
}
int ext4_mount(void){fs_lock_enter();int ok=ext4_mount_impl();fs_lock_leave();return ok;}
int ext4_mount_last_error(void){return mount_error;}
int ext4_unlink(const char *name){fs_lock_enter();journal_reserve();int ok=ext4_unlink_impl(name);fs_lock_leave();return ok;}
int ext4_rmdir(const char *name){fs_lock_enter();journal_reserve();int ok=ext4_rmdir_impl(name);fs_lock_leave();return ok;}
int ext4_delete(const char *name){fs_lock_enter();int ok=ext4_delete_impl(name);fs_lock_leave();return ok;}
int ext4_rename(const char *old_name,const char *new_name){fs_lock_enter();journal_reserve();int ok=ext4_rename_impl(old_name,new_name);fs_lock_leave();return ok;}
int ext4_list(ext4_entry_t *entries,size_t capacity){fs_lock_enter();int count=ext4_list_impl(entries,capacity);fs_lock_leave();return count;}
int ext4_chdir(const char *path){fs_lock_enter();char resolved[512];int ok=ext4_resolve_path_impl(path,resolved,sizeof(resolved),0)&&ext4_chdir_impl(resolved);fs_lock_leave();return ok;}
int ext4_pwd(char *buffer,size_t capacity){fs_lock_enter();int ok=ext4_pwd_impl(buffer,capacity);fs_lock_leave();return ok;}

int ext4_read_start(const char *name,uint32_t *size){
    fs_lock_enter();
    char canonical[512],old_directory[512],basename[EXT4_NAME_MAX+1];
    if(!ext4_pwd_impl(old_directory,sizeof(old_directory))||
       !ext4_resolve_path_impl(name,canonical,sizeof(canonical),0)){
        fs_lock_leave();return 0;
    }
    char *slash=0;for(size_t i=0;canonical[i];i++)if(canonical[i]=='/')slash=&canonical[i];
    char *leaf=slash?slash+1:canonical;
    size_t length=0;while(leaf[length])length++;
    if(!length||length>EXT4_NAME_MAX){fs_lock_leave();return 0;}
    for(size_t i=0;i<=length;i++)basename[i]=leaf[i];
    if(slash){if(slash==canonical)slash[1]=0;else *slash=0;if(!ext4_chdir_impl(canonical)){ext4_chdir_impl(old_directory);fs_lock_leave();return 0;}}
    int ok=ext4_read_start_impl(basename,size);
    ext4_chdir_impl(old_directory);
    if(!ok){fs_lock_leave();return 0;}
    return 1;
}
int ext4_read_block(uint32_t index,uint8_t *data){return ext4_read_block_impl(index,data);}
/* Lets a task waiting for the fs lock run in the middle of a long read or
 * write stream. The streams live in globals, so they are set aside while the
 * other task works (it cannot leave one open: it would hold the lock). */
void ext4_yield(void){
    if(!fs_lock_waiters()||fs_lock_owner()!=task_current_id())return;
    uint32_t saved_read=read_inode,saved_active=active_inode;
    uint8_t read_data[sizeof(read_inode_data)],active_data[sizeof(active_inode_data)];
    copy(read_data,read_inode_data,sizeof(read_data));
    copy(active_data,active_inode_data,sizeof(active_data));
    read_inode=active_inode=0;
    fs_lock_pass();
    read_inode=saved_read;active_inode=saved_active;
    copy(read_inode_data,read_data,sizeof(read_data));
    copy(active_inode_data,active_data,sizeof(active_data));
}
/* Só quem abriu a leitura (e por isso segura o fs lock) a encerra: chamadas
 * depois de um ext4_read_start() que falhou não podem zerar a leitura de outra
 * tarefa. O mesmo vale para ext4_write_finish(). */
static int fs_lock_mine(void){return fs_lock_owner()==task_current_id();}
void ext4_read_end(void){if(read_inode&&fs_lock_mine()){ext4_read_end_impl();fs_lock_leave();}}

int ext4_write_begin(const char *name){
    fs_lock_enter();
    journal_reserve();
    if(!ext4_write_begin_impl(name,0644)){fs_lock_leave();return 0;}
    return 1;
}
int ext4_write_block(uint32_t index,const uint8_t *data,size_t size){return ext4_write_block_impl(index,data,size);}
int ext4_write_finish(uint32_t size){
    if(!active_inode||!fs_lock_mine())return 0;
    int ok=ext4_write_finish_impl(size)&&finish_flush();fs_lock_leave();return ok;
}
uint32_t ext4_write_errors(void){return __atomic_load_n(&write_errors,__ATOMIC_RELAXED);}
int ext4_sync(uint32_t *seen_errors){
    fs_lock_enter();
    uint32_t before=seen_errors?*seen_errors:write_errors;
    if(mounted){
        /* As falhas entram em write_errors. O commit já termina num FLUSH. */
        uint64_t commits=stat_commits;
        (void)(journaled?journal_checkpoint():cache_flush());
        if(commits==stat_commits&&!virtio_blk_flush())write_errors++;
    }
    int ok=write_errors==before;
    if(seen_errors)*seen_errors=write_errors;
    fs_lock_leave();return ok;
}
/* Chamada de tempos em tempos por uma tarefa só dela: confirma a transação que
 * esfriou e, no silêncio seguinte, esvazia o log, para a imagem ficar como a de
 * um disco desmontado. */
void ext4_journal_service(void){
    static uint32_t seen_change;static uint64_t opened_at,changed_at;static uint8_t pending;
    if(!mounted||!journaled||journal_aborted())return;
    if(!pending&&!journal_count()&&!dirty_count&&journal_quiet())return;
    uint64_t now=scheduler_time_ns()/1000000u;
    if(!pending){pending=1;opened_at=changed_at=now;seen_change=change_count;}
    if(change_count!=seen_change){seen_change=change_count;changed_at=now;}
    if(now-changed_at<COMMIT_QUIET_MS&&now-opened_at<COMMIT_LIMIT_MS)return;
    fs_lock_enter();
    if(journal_count()||dirty_count)(void)journal_checkpoint();
    else if(!journal_quiesce())write_errors++;
    fs_lock_leave();
    pending=0;
}
int ext4_shutdown(void){
    fs_lock_enter();
    int ok=!mounted||(journaled?journal_checkpoint()&&journal_quiesce():cache_flush()&&virtio_blk_flush());
    fs_lock_leave();return ok;
}
void ext4_journal_stats(ext4_journal_stats_t *stats){
    stats->state=!journaled?0:journal_aborted()?-1:1;
    stats->replayed=replayed_transactions;
    stats->commits=stat_commits;stats->blocks=stat_commit_blocks;
}
int ext4_write(const char *name,const uint8_t *data,size_t size){
    fs_lock_enter();journal_reserve();int ok=ext4_write_impl(name,data,size,0644);fs_lock_leave();return ok;
}
int ext4_write_private(const char *name,const uint8_t *data,size_t size){
    fs_lock_enter();
    journal_reserve();
    int ok=!ext4_entry_type_impl(name)&&ext4_write_impl(name,data,size,0600);
    fs_lock_leave();return ok;
}
int ext4_mkdir(const char *name){fs_lock_enter();journal_reserve();int ok=ext4_mkdir_impl(name);fs_lock_leave();return ok;}
int ext4_symlink(const char *target,const char *name){fs_lock_enter();journal_reserve();int ok=ext4_symlink_impl(target,name);fs_lock_leave();return ok;}
int ext4_link(const char *existing_path,const char *new_path){fs_lock_enter();journal_reserve();int ok=ext4_link_impl(existing_path,new_path);fs_lock_leave();return ok;}

/* ---- Operações por inode (ext4_inode.h) ------------------------------- */

int ext4_lookup(uint32_t directory,const char *name,uint32_t *inode,uint16_t *mode){
    uint8_t type,raw[128];
    fs_lock_enter();
    int found=mounted?dir_lookup(directory,name,inode,&type):0;
    if(found==1){if(inode_read(*inode,raw))*mode=rd16(raw);else found=-1;}
    fs_lock_leave();return found;
}
int ext4_inode_info(uint32_t inode,ext4_info_t *info){
    uint8_t raw[128];
    fs_lock_enter();
    int ok=mounted&&inode_read(inode,raw);
    if(ok){
        info->inode=inode;info->size=file_too_big(raw)?UINT32_MAX:rd32(raw+4);info->sectors=rd32(raw+28);
        info->uid=rd16(raw+2)|(uint32_t)rd16(raw+120)<<16;
        info->gid=rd16(raw+24)|(uint32_t)rd16(raw+122)<<16;
        info->atime=rd32(raw+8);info->ctime=rd32(raw+12);info->mtime=rd32(raw+16);
        info->mode=inode_mode(inode,raw);info->links=rd16(raw+26);
    }
    fs_lock_leave();return ok;
}
int ext4_inode_set(uint32_t inode,unsigned int which,const ext4_info_t *info){
    uint8_t raw[128];
    fs_lock_enter();
    journal_reserve();
    int ok=mounted&&active_inode!=inode&&inode_read(inode,raw);
    if(ok){
        uint16_t mode=inode_mode(inode,raw);
        if(which&EXT4_SET_MODE)mode=(uint16_t)((mode&0xF000)|(info->mode&07777));
        wr16(raw,mode);
        if(which&EXT4_SET_UID){wr16(raw+2,(uint16_t)info->uid);wr16(raw+120,(uint16_t)(info->uid>>16));}
        if(which&EXT4_SET_GID){wr16(raw+24,(uint16_t)info->gid);wr16(raw+122,(uint16_t)(info->gid>>16));}
        if(which&EXT4_SET_ATIME)wr32(raw+8,info->atime);
        if(which&EXT4_SET_MTIME)wr32(raw+16,info->mtime);
        wr32(raw+12,ext4_time());
        ok=inode_write(inode,raw);
    }
    fs_lock_leave();return ok;
}
int ext4_inode_target(uint32_t inode,char *target,size_t capacity){
    uint8_t raw[128];
    fs_lock_enter();
    int length=0;
    if(mounted&&symlink_target(inode,raw,target,capacity))while(target[length])length++;
    fs_lock_leave();return length;
}
int ext4_inode_read_start(uint32_t inode,uint32_t *size){
    fs_lock_enter();
    if(!mounted||!inode_read(inode,read_inode_data)||(rd16(read_inode_data)&0xF000)!=0x8000||
       file_too_big(read_inode_data)){
        fs_lock_leave();return 0;
    }
    read_inode=inode;*size=rd32(read_inode_data+4);
    return 1; /* o fs lock sai em ext4_read_end() */
}
int ext4_inode_write_begin(uint32_t inode){
    fs_lock_enter();
    journal_reserve();
    if(!mounted||active_inode||!inode_read(inode,active_inode_data)||
       (rd16(active_inode_data)&0xF000)!=0x8000||file_too_big(active_inode_data)){fs_lock_leave();return 0;}
    if(!rd32(active_inode_data+12))inode_touch(inode,active_inode_data,ext4_time());
    active_inode=inode;
    return 1;
}
int ext4_write_finish_time(uint32_t size,uint32_t time){
    if(!active_inode||!fs_lock_mine())return 0;
    int ok=ext4_write_finish_at(size,time)&&finish_flush();fs_lock_leave();return ok;
}
int ext4_next_entry(uint32_t directory,uint32_t *position,char name[256],uint32_t *inode,uint8_t *type){
    uint8_t raw[128];int result=0;
    fs_lock_enter();
    if(!mounted||!inode_read(directory,raw)||(rd16(raw)&0xF000)!=0x4000){fs_lock_leave();return -1;}
    uint32_t size=rd32(raw+4),at=*position;
    while(at<size&&!result){
        uint32_t physical,limit,start=at%block_size;
        const uint8_t *data=dir_view(directory,raw,at/block_size,&physical,&limit);
        if(!data){result=-1;break;}
        at-=start;
        for(uint32_t off=0;off+8<=limit;){
            uint16_t rec=rd16(data+off+4);uint8_t len=data[off+6];
            if(rec<8||off+rec>limit||len>rec-8){result=-1;break;}
            if(off>=start&&rd32(data+off)&&len){
                copy((uint8_t*)name,data+off+8,len);name[len]=0;
                *inode=rd32(data+off);*type=data[off+7];
                *position=at+off+rec;result=1;break;
            }
            off+=rec;
        }
        at+=block_size;
    }
    if(!result)*position=size;
    fs_lock_leave();return result;
}

/* As operações por nome só olham o inode do diretório atual: troca-o durante a
 * chamada, com o fs lock. */
static uint32_t directory_enter(uint32_t directory){
    fs_lock_enter();uint32_t previous=cwd_inode;cwd_inode=directory;return previous;
}
static uint32_t directory_modify(uint32_t directory){
    uint32_t previous=directory_enter(directory);journal_reserve();return previous;
}
static int directory_leave(uint32_t previous,int result){
    cwd_inode=previous;fs_lock_leave();return result;
}
static int inode_is_directory(uint32_t inode){
    uint8_t raw[128];return inode_read(inode,raw)&&(rd16(raw)&0xF000)==0x4000&&rd16(raw+26);
}
/* 0 se dá para criar `name` no diretório atual. */
static int creation_error(const char *name){
    uint32_t inode;uint8_t type;
    if(!mounted)return -5;
    if(!inode_is_directory(cwd_inode))return -2;
    int found=dir_lookup(cwd_inode,name,&inode,&type);
    return found<0?-5:found?-17:0;
}
static int no_space(void){return !rd32(super+12)||!rd32(super+16)?-28:-5;}
int ext4_create_at(uint32_t directory,const char *name,uint16_t mode,uint32_t *inode){
    uint32_t previous=directory_modify(directory);
    int error=creation_error(name);uint8_t type;
    if(!error&&(!ext4_write_impl(name,(const uint8_t*)"",0,mode&07777)||!entry_find(name,inode,&type)))error=no_space();
    return directory_leave(previous,error);
}
int ext4_mkdir_at(uint32_t directory,const char *name,uint16_t mode){
    uint32_t previous=directory_modify(directory),inode;uint8_t type;
    int error=creation_error(name);
    if(!error&&!ext4_mkdir_impl(name))error=no_space();
    if(!error&&(mode&07777)!=0755&&entry_find(name,&inode,&type)){
        ext4_info_t info={.mode=mode};
        if(!ext4_inode_set(inode,EXT4_SET_MODE,&info))error=-5;
    }
    return directory_leave(previous,error);
}
/* Um FIFO é só um inode sem blocos: os dados passam pela memória. */
int ext4_fifo_at(uint32_t directory,const char *name,uint16_t mode){
    uint32_t previous=directory_modify(directory),inode;uint8_t raw[128];
    int error=creation_error(name);
    if(!error){
        zero(raw,sizeof(raw));wr16(raw,(uint16_t)(0x1000|(mode&07777)));wr16(raw+26,1);inode_stamp(raw);
        if(active_inode||!allocate_inode(&inode,0)||!inode_write(inode,raw)||!dir_add(cwd_inode,name,inode,5))error=no_space();
    }
    return directory_leave(previous,error);
}
int ext4_symlink_at(uint32_t directory,const char *name,const char *target){
    uint32_t previous=directory_modify(directory);
    int error=creation_error(name);
    if(!error&&!ext4_symlink_impl(target,name))error=no_space();
    return directory_leave(previous,error);
}
int ext4_link_at(uint32_t inode,uint32_t directory,const char *name){
    uint32_t previous=directory_modify(directory);uint8_t raw[128];
    int error=creation_error(name);
    if(!error&&!inode_read(inode,raw))error=-5;
    if(!error){
        uint16_t kind=rd16(raw)&0xF000;
        if(kind==0x4000)error=-1;
        else if(rd16(raw+26)>=65000)error=-31;
        else if(!dir_add(cwd_inode,name,inode,kind==0xA000?7:kind==0x1000?5:1))error=no_space();
    }
    if(!error){
        wr16(raw,inode_mode(inode,raw));wr16(raw+26,rd16(raw+26)+1);wr32(raw+12,ext4_time());
        if(!inode_write(inode,raw)){dir_remove(cwd_inode,name,inode);error=-5;}
    }
    return directory_leave(previous,error);
}
int ext4_remove_at(uint32_t directory,const char *name,int want_directory){
    uint32_t previous=directory_modify(directory),inode;uint8_t type,raw[128];int error=0;
    int found=mounted?dir_lookup(cwd_inode,name,&inode,&type):-1;
    if(found!=1)error=found?-5:-2;
    else if(!inode_read(inode,raw))error=-5;
    else {
        int is_directory=(rd16(raw)&0xF000)==0x4000;
        if(want_directory&&!is_directory)error=-20;
        else if(!want_directory&&is_directory)error=-21;
        else if(is_directory&&!directory_is_empty(inode,raw))error=-39;
        else if(!remove_entry(name,want_directory))error=-5;
    }
    return directory_leave(previous,error);
}
static int directory_links(uint32_t inode,int change){
    uint8_t raw[128];if(!inode_read(inode,raw))return 0;
    dir_count_links(raw,change);return inode_write(inode,raw);
}
/* Aponta o ".." de um diretório movido para o novo pai. */
static int directory_set_parent(uint32_t inode,uint32_t parent){
    uint8_t raw[128],*data=dir_data;uint32_t block,limit;const uint8_t *view;
    if(!inode_read(inode,raw)||!dir_unindex(inode,raw)||!(view=dir_view(inode,raw,0,&block,&limit)))return 0;
    copy(data,view,block_size);
    uint16_t first=rd16(data+4);
    if(first<12||first+12u>limit||data[first+6]!=2||data[first+8]!='.'||data[first+9]!='.')return 0;
    wr32(data+first,parent);return dir_write(inode,raw,block,data);
}
static int rename_at_impl(uint32_t old_directory,const char *old_name,uint32_t new_directory,const char *new_name){
    uint32_t inode,target;uint8_t type,target_type,raw[128],target_raw[128];
    if(!mounted||active_inode)return -5;
    int found=dir_lookup(old_directory,old_name,&inode,&type);
    if(found!=1)return found?-5:-2;
    if(!inode_read(inode,raw)||read_inode==inode)return -5;
    int is_directory=(rd16(raw)&0xF000)==0x4000;
    found=dir_lookup(new_directory,new_name,&target,&target_type);
    if(found<0)return -5;
    if(found){
        if(target==inode)return 0;
        if(!inode_read(target,target_raw))return -5;
        int target_directory=(rd16(target_raw)&0xF000)==0x4000;
        if(is_directory&&!target_directory)return -20;
        if(!is_directory&&target_directory)return -21;
        if(target_directory&&!directory_is_empty(target,target_raw))return -39;
        uint32_t previous=directory_enter(new_directory);
        if(!directory_leave(previous,remove_entry(new_name,target_directory)))return -5;
    }
    if(!dir_add(new_directory,new_name,inode,type))return no_space();
    if(!dir_remove(old_directory,old_name,inode)){dir_remove(new_directory,new_name,inode);return -5;}
    if(is_directory&&old_directory!=new_directory&&
       (!directory_set_parent(inode,new_directory)||!directory_links(old_directory,-1)||
        !directory_links(new_directory,1)))return -5;
    if(!inode_read(inode,raw))return -5;
    wr16(raw,inode_mode(inode,raw));wr32(raw+12,ext4_time());
    return inode_write(inode,raw)?0:-5;
}
int ext4_rename_at(uint32_t old_directory,const char *old_name,uint32_t new_directory,const char *new_name){
    fs_lock_enter();journal_reserve();int error=rename_at_impl(old_directory,old_name,new_directory,new_name);fs_lock_leave();return error;
}
int ext4_set_attributes(const char *path,uint16_t mode,uint32_t uid,uint32_t gid,uint32_t mtime){
    uint32_t inode;ext4_info_t info={.mode=mode,.uid=uid,.gid=gid,.mtime=mtime};
    return ext4_inode_number(path,&inode)&&
           ext4_inode_set(inode,EXT4_SET_MODE|EXT4_SET_UID|EXT4_SET_GID|(mtime?EXT4_SET_MTIME:0),&info);
}
