/* Checksums e grupos não inicializados do ext4. É parte de ext4.c, que o inclui
 * depois do cache: tudo aqui roda com o fs lock.
 *
 * Com metadata_csum, cada metadado leva um CRC-32C semeado com o UUID do disco;
 * os de um inode (ele mesmo, nós de extents e blocos de diretório) também com o
 * número e a geração dele, o que denuncia um bloco gravado no lugar errado. O
 * que não confere na leitura é um erro: regravá-lo daria um checksum válido a
 * um conteúdo estragado. O gdt_csum, mais antigo, só cobre os descritores.
 *
 * Os dois permitem ao mke2fs deixar para depois os bitmaps e as tabelas de
 * inodes: as marcas do descritor dizem que o bloco no disco é lixo. */
#define RO_SPARSE_SUPER 0x01u
#define RO_GDT_CSUM 0x10u
#define RO_DIR_NLINK 0x20u
#define RO_METADATA_CSUM 0x400u
#define GROUP_INODE_UNINIT 1u
#define GROUP_BLOCK_UNINIT 2u
#define SUPER_CSUM 1020u
#define DIR_TAIL 12u /* entrada falsa no fim de cada bloco de diretório */

static uint8_t metadata_csum; /* CRC-32C em todos os metadados */
static uint8_t group_csum;    /* descritores com checksum e marcas UNINIT */
static uint32_t csum_seed;

static uint32_t crc_number(uint32_t crc,uint32_t value){
    uint8_t bytes[4];wr32(bytes,value);return crc32c(crc,bytes,4);
}

/* ---- Superbloco -------------------------------------------------------- */

static uint32_t super_block(void){return first_data_block;} /* o bloco 1 ou, acima de 1 KiB, o 0 */
static uint32_t super_offset(void){return first_data_block?0:SUPER_SIZE;}
static void super_stamp(uint8_t *data){
    if(metadata_csum)wr32(data+SUPER_CSUM,crc32c(~0u,data,SUPER_CSUM));
}
static int super_save(void){
    static uint8_t block[BLOCK_MAX];
    super_stamp(super);
    if(!block_read(super_block(),block))return 0;
    copy(block+super_offset(),super,SUPER_SIZE);
    return block_write(super_block(),block);
}

/* ---- Descritores de grupo ---------------------------------------------- */

static uint8_t *group_desc(uint32_t group){return group_descs[group];}
static uint32_t descs_per_block(void){return block_size/desc_size;}
static uint32_t table_blocks(void){return (inodes_per_group*inode_size+block_size-1)/block_size;}

static uint16_t crc16(uint16_t crc,const uint8_t *data,uint32_t length){
    while(length--){
        crc^=*data++;
        for(int bit=0;bit<8;bit++)crc=(uint16_t)(crc>>1^(crc&1?0xa001:0));
    }
    return crc;
}
static uint16_t group_desc_sum(uint32_t group){
    static const uint8_t blank[2];
    const uint8_t *desc=group_desc(group);uint8_t number[4];
    wr32(number,group);
    if(metadata_csum){
        uint32_t crc=crc32c(crc32c(csum_seed,number,4),desc,30);
        return (uint16_t)crc32c(crc32c(crc,blank,2),desc+32,desc_size-32);
    }
    uint16_t crc=crc16(crc16(crc16(0xffff,super+104,16),number,4),desc,30);
    return crc16(crc,desc+32,desc_size-32);
}
static int group_desc_write(uint32_t group){
    static uint8_t table[BLOCK_MAX];
    uint32_t block=first_data_block+1+group/descs_per_block();
    if(group_csum)wr16(group_desc(group)+30,group_desc_sum(group));
    if(!block_read(block,table))return 0;
    copy(table+group%descs_per_block()*desc_size,group_desc(group),desc_size);
    return block_write(block,table);
}
static int group_descs_read(void){
    for(uint32_t g=0;g<group_count;g++){
        const uint8_t *table=block_view(first_data_block+1+g/descs_per_block());
        if(!table)return 0;
        copy(group_desc(g),table+g%descs_per_block()*desc_size,desc_size);
        if(group_csum&&rd16(group_desc(g)+30)!=group_desc_sum(g))return 0;
    }
    return 1;
}
static uint32_t group_flags(uint32_t group){return group_csum?rd16(group_desc(group)+18):0;}
static void group_flag_clear(uint32_t group,uint32_t flag){
    if(group_csum)wr16(group_desc(group)+18,(uint16_t)(rd16(group_desc(group)+18)&~flag));
}
static uint32_t group_first(uint32_t group){return first_data_block+group*blocks_per_group;}
static uint32_t group_block_limit(uint32_t group){
    uint32_t remaining=blocks_count-group_first(group);
    return remaining<blocks_per_group?remaining:blocks_per_group;
}
static uint32_t group_inode_limit(uint32_t group){
    uint32_t first=group*inodes_per_group;
    if(first>=inodes_count)return 0;
    uint32_t remaining=inodes_count-first;
    return remaining<inodes_per_group?remaining:inodes_per_group;
}
/* Tem cópia do superbloco e dos descritores? */
static int group_has_super(uint32_t group){
    if(group<2||!(rd32(super+100)&RO_SPARSE_SUPER))return 1;
    for(uint32_t base=3;base<=7;base+=2){
        uint32_t power=base;
        while(power<group)power*=base;
        if(power==group)return 1;
    }
    return 0;
}

/* ---- Bitmaps ----------------------------------------------------------- */

/* O checksum fica no descritor, com a metade alta só nos de 64 bytes. */
static int bitmap_sum(uint32_t group,const uint8_t *map,int inodes,int store){
    if(!metadata_csum)return 1;
    uint8_t *low=group_desc(group)+(inodes?26:24),*high=group_desc(group)+(inodes?58:56);
    uint32_t crc=crc32c(csum_seed,map,(inodes?inodes_per_group:blocks_per_group)/8);
    if(store){wr16(low,(uint16_t)crc);if(desc_size>=64)wr16(high,(uint16_t)(crc>>16));}
    return rd16(low)==(uint16_t)crc&&(desc_size<64||rd16(high)==crc>>16);
}
/* Bits de `first` a `end`-1. */
static void bits_set(uint8_t *map,uint32_t first,uint32_t end){
    for(;first<end;first++)map[first>>3]|=(uint8_t)(1u<<(first&7));
}
/* Marca o pedaço dos blocos [block, block+count) que cai no grupo. */
static void bitmap_mark(uint32_t group,uint8_t *map,uint32_t block,uint32_t count){
    uint32_t first=group_first(group),limit=group_block_limit(group);
    if(block+count<=first||block>=first+limit)return;
    uint32_t from=block>first?block-first:0,end=block+count-first;
    bits_set(map,from,end<limit?end:limit);
}
/* O bitmap que o mke2fs não gravou: só há metadados no grupo, e com flex_bg eles
 * podem ser de outros grupos. A contagem do descritor confere o resultado. */
static int block_bitmap_build(uint32_t group,uint8_t *map){
    uint32_t limit=group_block_limit(group),unused=0;
    zero(map,block_size);
    if(group_has_super(group))
        bitmap_mark(group,map,group_first(group),
                    1+(group_count+descs_per_block()-1)/descs_per_block()+rd16(super+206));
    for(uint32_t g=0;g<group_count;g++){
        const uint8_t *desc=group_desc(g);
        bitmap_mark(group,map,rd32(desc),1);
        bitmap_mark(group,map,rd32(desc+4),1);
        bitmap_mark(group,map,rd32(desc+8),table_blocks());
    }
    for(uint32_t bit=0;bit<limit;bit++)unused+=!(map[bit>>3]&(1u<<(bit&7)));
    bits_set(map,limit,block_size*8);
    return unused==rd16(group_desc(group)+12);
}
static int block_bitmap_read(uint32_t group,uint8_t *map){
    if(group_flags(group)&GROUP_BLOCK_UNINIT)return block_bitmap_build(group,map);
    return block_read(rd32(group_desc(group)),map)&&bitmap_sum(group,map,0,0);
}
/* As escritas de bitmap mudam o descritor: quem chama o grava depois. */
static int block_bitmap_write(uint32_t group,const uint8_t *map){
    group_flag_clear(group,GROUP_BLOCK_UNINIT);
    (void)bitmap_sum(group,map,0,1);
    return block_write(rd32(group_desc(group)),map);
}
static int inode_bitmap_read(uint32_t group,uint8_t *map){
    if(group_flags(group)&GROUP_INODE_UNINIT){
        zero(map,block_size);bits_set(map,inodes_per_group,block_size*8);
        return 1;
    }
    return block_read(rd32(group_desc(group)+4),map)&&bitmap_sum(group,map,1,0);
}
static int inode_bitmap_write(uint32_t group,const uint8_t *map){
    group_flag_clear(group,GROUP_INODE_UNINIT);
    (void)bitmap_sum(group,map,1,1);
    return block_write(rd32(group_desc(group)+4),map);
}

/* ---- Inodes ------------------------------------------------------------ */

/* Semente do que pertence ao inode: ele, os nós de extents e os diretórios. */
static uint32_t inode_seed(uint32_t ino,const uint8_t *raw){
    return crc32c(crc_number(csum_seed,ino),raw+100,4); /* i_generation */
}
/* A metade alta existe se a parte extra do inode chega até ela. */
static int inode_sum_wide(const uint8_t *inode){return inode_size>128&&rd16(inode+128)>=4;}
static uint32_t inode_sum(uint32_t ino,const uint8_t *inode){
    static const uint8_t blank[2];
    uint32_t crc=crc32c(crc32c(inode_seed(ino,inode),inode,124),blank,2);
    crc=crc32c(crc,inode+126,2);
    if(inode_size<=128)return crc;
    crc=crc32c(crc,inode+128,2);
    crc=crc32c(crc,inode_sum_wide(inode)?blank:inode+130,2);
    return crc32c(crc,inode+132,inode_size-132);
}
static int inode_sum_ok(uint32_t ino,const uint8_t *inode){
    if(!metadata_csum)return 1;
    uint32_t crc=inode_sum(ino,inode);
    return rd16(inode+124)==(uint16_t)crc&&(!inode_sum_wide(inode)||rd16(inode+130)==crc>>16);
}
static void inode_sum_store(uint32_t ino,uint8_t *inode){
    if(!metadata_csum)return;
    uint32_t crc=inode_sum(ino,inode);
    wr16(inode+124,(uint16_t)crc);
    if(inode_sum_wide(inode))wr16(inode+130,(uint16_t)(crc>>16));
}

/* ---- Blocos de diretório ----------------------------------------------- */

/* Onde acabam as entradas de um bloco novo. */
static uint32_t dir_space(void){return block_size-(metadata_csum?DIR_TAIL:0);}
static int dir_has_tail(const uint8_t *data){
    const uint8_t *tail=data+block_size-DIR_TAIL;
    return !rd32(tail)&&rd16(tail+4)==DIR_TAIL&&!tail[6]&&tail[7]==0xde;
}
static void dir_tail(uint8_t *data){
    if(!metadata_csum)return;
    uint8_t *tail=data+block_size-DIR_TAIL;
    zero(tail,DIR_TAIL);wr16(tail+4,DIR_TAIL);tail[7]=0xde;
}
static uint32_t dir_sum(uint32_t ino,const uint8_t *raw,const uint8_t *data){
    return crc32c(inode_seed(ino,raw),data,block_size-DIR_TAIL);
}
