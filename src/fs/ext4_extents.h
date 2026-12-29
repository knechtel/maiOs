/* Árvore de extents do ext4. É parte de ext4.c, que o inclui no meio: usa o
 * cache, o alocador e a transação de lá, sempre com o fs lock.
 *
 * Um extent mapeia até 32768 blocos seguidos com 12 bytes. A raiz fica nos 60
 * bytes do mapa do inode (4 entradas) e os outros nós ocupam um bloco cada. Nas
 * folhas as entradas são extents; acima, índices (primeiro bloco lógico e o nó
 * que cobre dali em diante). Extents "não escritos", que o fallocate do Linux
 * cria, têm blocos reservados mas são lidos como zeros. */
#define EXTENT_MAGIC 0xf30au
#define EXTENT_ENTRY 12u /* também o tamanho do cabeçalho */
#define EXTENT_DEPTH 5u
#define EXTENT_LENGTH 32768u
#define EXTENT_ROOT_MAX 4u
#define EXTENT_NODE_MAX ((block_size-EXTENT_ENTRY)/EXTENT_ENTRY)

typedef struct { uint32_t logical,length,start; uint8_t unwritten; } extent_t;

/* O caminho da raiz à folha que cobre um bloco lógico (com o fs lock). */
static struct {
    uint32_t block; /* 0: a raiz, no inode */
    uint32_t at;    /* última entrada que começa até o bloco procurado */
    uint8_t data[BLOCK_MAX];
} extent_path[EXTENT_DEPTH+1];
/* Semente dos checksums dos nós do inode em uso (ext4_csum.h). */
static uint32_t extent_seed;
static void extent_use(uint32_t ino,const uint8_t *raw){if(metadata_csum)extent_seed=inode_seed(ino,raw);}

static uint8_t *node_entry(uint8_t *node,uint32_t i){return node+EXTENT_ENTRY*(i+1);}
static uint32_t node_count(const uint8_t *node){return rd16(node+2);}
static uint32_t node_max(const uint8_t *node){return rd16(node+4);}

static void node_header(uint8_t *node,uint32_t entries,uint32_t max,uint32_t depth){
    wr16(node,EXTENT_MAGIC);wr16(node+2,(uint16_t)entries);wr16(node+4,(uint16_t)max);
    wr16(node+6,(uint16_t)depth);wr32(node+8,0);
}
static extent_t extent_get(uint8_t *node,uint32_t i){
    const uint8_t *entry=node_entry(node,i);uint32_t length=rd16(entry+4);
    extent_t extent={rd32(entry),length,rd32(entry+8),0};
    if(length>EXTENT_LENGTH){extent.length=length-EXTENT_LENGTH;extent.unwritten=1;}
    return extent;
}
static void extent_put(uint8_t *node,uint32_t i,extent_t extent){
    uint8_t *entry=node_entry(node,i);
    wr32(entry,extent.logical);
    wr16(entry+4,(uint16_t)(extent.length+(extent.unwritten?EXTENT_LENGTH:0)));
    wr16(entry+6,0);wr32(entry+8,extent.start);
}
static void index_put(uint8_t *node,uint32_t i,uint32_t logical,uint32_t child){
    uint8_t *entry=node_entry(node,i);
    wr32(entry,logical);wr32(entry+4,child);wr32(entry+8,0);
}
static void node_open_gap(uint8_t *node,uint32_t at){
    uint32_t count=node_count(node);
    for(uint32_t i=count;i>at;i--)copy(node_entry(node,i),node_entry(node,i-1),EXTENT_ENTRY);
    wr16(node+2,(uint16_t)(count+1));
}
static void node_remove(uint8_t *node,uint32_t at){
    uint32_t count=node_count(node)-1;
    for(uint32_t i=at;i<count;i++)copy(node_entry(node,i),node_entry(node,i+1),EXTENT_ENTRY);
    zero(node_entry(node,count),EXTENT_ENTRY);
    wr16(node+2,(uint16_t)count);
}
static int node_valid(uint8_t *node,uint32_t max,uint32_t depth){
    if(rd16(node)!=EXTENT_MAGIC||rd16(node+6)!=depth||!node_max(node)||node_max(node)>max||
       node_count(node)>node_max(node))return 0;
    if(depth)return node_count(node)!=0;
    for(uint32_t i=0;i<node_count(node);i++){
        extent_t extent=extent_get(node,i);
        if(!extent.length||rd16(node_entry(node,i)+6)||extent.start<=super_block()||
           extent.start>=blocks_count||extent.length>blocks_count-extent.start)return 0;
    }
    return 1;
}
/* O checksum de um nó fica logo depois da última entrada possível. */
static uint32_t node_tail(const uint8_t *node){return EXTENT_ENTRY*(node_max(node)+1);}
static int node_read(uint32_t block,uint8_t *node,uint32_t depth){
    return block>super_block()&&block_read(block,node)&&node_valid(node,EXTENT_NODE_MAX,depth)&&
           (!metadata_csum||rd32(node+node_tail(node))==crc32c(extent_seed,node,node_tail(node)));
}
static int node_write(uint32_t block,uint8_t *node){
    if(metadata_csum)wr32(node+node_tail(node),crc32c(extent_seed,node,node_tail(node)));
    return block_write(block,node);
}

static void extent_init(uint8_t *raw){
    wr32(raw+32,rd32(raw+32)|INODE_EXTENTS);
    zero(raw+40,60);node_header(raw+40,0,EXTENT_ROOT_MAX,0);
}
/* Inode novo com um bloco só. */
static void extent_set_first(uint8_t *raw,uint32_t block){
    extent_put(raw+40,0,(extent_t){0,1,block,0});wr16(raw+42,1);
}

/* Carrega extent_path; *depth é o nível da folha. */
static int extent_find(const uint8_t *raw,uint32_t logical,uint32_t *depth){
    uint32_t levels=rd16(raw+46);
    if(levels>EXTENT_DEPTH)return 0;
    zero(extent_path[0].data,block_size);
    copy(extent_path[0].data,raw+40,60);extent_path[0].block=0;
    if(!node_valid(extent_path[0].data,EXTENT_ROOT_MAX,levels))return 0;
    for(uint32_t level=0;;level++){
        uint8_t *node=extent_path[level].data;
        uint32_t low=0,high=node_count(node); /* primeira entrada depois do bloco */
        while(low<high){
            uint32_t middle=(low+high)/2;
            if(rd32(node_entry(node,middle))<=logical)low=middle+1;else high=middle;
        }
        extent_path[level].at=low?low-1:0;
        if(level==levels){*depth=levels;return 1;}
        uint32_t child=rd32(node_entry(node,extent_path[level].at)+4);
        extent_path[level+1].block=child;
        if(!node_read(child,extent_path[level+1].data,levels-level-1))return 0;
    }
}
static int extent_save(uint8_t *raw,uint32_t level){
    if(level)return node_write(extent_path[level].block,extent_path[level].data);
    copy(raw+40,extent_path[0].data,60);return 1; /* quem chamou grava o inode */
}
/* O extent que contém o bloco: 1, 0 (buraco) ou -1. */
static int extent_lookup(const uint8_t *raw,uint32_t logical,extent_t *extent,uint32_t *depth){
    if(!extent_find(raw,logical,depth))return -1;
    uint8_t *leaf=extent_path[*depth].data;
    if(!node_count(leaf))return 0;
    *extent=extent_get(leaf,extent_path[*depth].at);
    return logical>=extent->logical&&logical-extent->logical<extent->length;
}

/* Abre lugar numa folha cheia: divide o nó cheio mais alto ou, se a raiz também
 * está cheia, a desce para um bloco. Precisa de um caminho recém-carregado. */
static int extent_make_room(uint8_t *raw,uint32_t depth){
    static uint8_t fresh[BLOCK_MAX];
    uint32_t level=depth,block;
    while(level&&node_count(extent_path[level-1].data)==node_max(extent_path[level-1].data))level--;
    uint8_t *node=extent_path[level].data;
    if(!level&&depth==EXTENT_DEPTH)return 0;
    if(!allocate_block(&block))return 0;
    zero(fresh,sizeof(fresh));
    uint32_t count=node_count(node),kept=level?count/2:0,moved=count-kept;
    node_header(fresh,moved,EXTENT_NODE_MAX,depth-level);
    copy(node_entry(fresh,0),node_entry(node,kept),moved*EXTENT_ENTRY);
    uint32_t first=rd32(node_entry(fresh,0));
    int ok=node_write(block,fresh);
    if(!level){
        zero(node,60);node_header(node,1,EXTENT_ROOT_MAX,depth+1);
        index_put(node,0,first,block);
        ok=ok&&extent_save(raw,0);
    }else{
        zero(node_entry(node,kept),moved*EXTENT_ENTRY);wr16(node+2,(uint16_t)kept);
        uint8_t *parent=extent_path[level-1].data;uint32_t at=extent_path[level-1].at+1;
        node_open_gap(parent,at);index_put(parent,at,first,block);
        ok=ok&&extent_save(raw,level)&&extent_save(raw,level-1);
    }
    count_block(raw);
    return ok;
}
/* Um extent novo, que não se sobrepõe a nenhum outro. */
static int extent_insert(uint8_t *raw,extent_t extent){
    uint32_t depth;
    for(;;){
        if(!extent_find(raw,extent.logical,&depth))return 0;
        if(node_count(extent_path[depth].data)<node_max(extent_path[depth].data))break;
        if(!extent_make_room(raw,depth))return 0;
    }
    uint8_t *leaf=extent_path[depth].data;uint32_t at=extent_path[depth].at;
    if(node_count(leaf)&&rd32(node_entry(leaf,at))<extent.logical)at++;
    node_open_gap(leaf,at);extent_put(leaf,at,extent);
    if(!extent_save(raw,depth))return 0;
    /* Só na ponta esquerda da árvore um bloco vem antes do que os índices dizem. */
    for(uint32_t level=depth;level--;){
        uint8_t *entry=node_entry(extent_path[level].data,extent_path[level].at);
        if(rd32(entry)<=extent.logical)break;
        wr32(entry,extent.logical);
        if(!extent_save(raw,level))return 0;
    }
    return 1;
}

/* O primeiro write num bloco de um extent não escrito separa esse bloco. */
static int extent_convert(uint8_t *raw,uint32_t depth,extent_t old,uint32_t logical){
    uint8_t *leaf=extent_path[depth].data;uint32_t at=extent_path[depth].at;
    uint32_t before=logical-old.logical,after=old.length-before-1;
    extent_t written={logical,1,old.start+before,0};
    extent_t rest={logical+1,after,old.start+before+1,1};
    if(before){
        old.length=before;extent_put(leaf,at,old);
        return extent_save(raw,depth)&&extent_insert(raw,written)&&(!after||extent_insert(raw,rest));
    }
    if(at){
        /* Gravação em ordem: o anterior cresce e este encolhe. */
        extent_t previous=extent_get(leaf,at-1);
        if(!previous.unwritten&&previous.length<EXTENT_LENGTH&&
           previous.logical+previous.length==logical&&previous.start+previous.length==written.start){
            previous.length++;extent_put(leaf,at-1,previous);
            if(after)extent_put(leaf,at,rest);else node_remove(leaf,at);
            return extent_save(raw,depth);
        }
    }
    extent_put(leaf,at,written);
    return extent_save(raw,depth)&&(!after||extent_insert(raw,rest));
}

/* Mesmo contrato de inode_map_block(): 1, 2 (buraco, só sem create) ou 0. */
static int extent_map_block(uint32_t ino,uint8_t *raw,uint32_t logical,int create,uint32_t *result){
    extent_t extent={0,0,0,0};uint32_t depth,block;
    extent_use(ino,raw);
    int found=extent_lookup(raw,logical,&extent,&depth);
    *result=0;
    if(found<0)return 0;
    if(found&&!extent.unwritten){*result=extent.start+(logical-extent.logical);return 1;}
    if(!create)return 2;
    if(found){
        block=extent.start+(logical-extent.logical);
        if(!data_write(block,zero_block)||!extent_convert(raw,depth,extent,logical))return 0;
        *result=block;return inode_write(ino,raw);
    }
    uint8_t *leaf=extent_path[depth].data;uint32_t at=extent_path[depth].at;
    int previous=node_count(leaf)&&extent.logical<logical;
    uint32_t goal=previous?extent.start+(logical-extent.logical):0;
    if(!allocate_block_near(goal,&block)||!data_write(block,zero_block))return 0;
    int ok;
    if(previous&&!extent.unwritten&&extent.length<EXTENT_LENGTH&&
       extent.logical+extent.length==logical&&extent.start+extent.length==block){
        extent.length++;extent_put(leaf,at,extent);ok=extent_save(raw,depth);
    }else ok=extent_insert(raw,(extent_t){logical,1,block,0});
    if(!ok){
        /* Sem lugar para um nó: a árvore continua válida e o bloco volta. */
        (void)free_run(block,1);(void)inode_write(ino,raw);return 0;
    }
    count_block(raw);
    *result=block;return inode_write(ino,raw);
}
/* Quantos blocos a partir de `logical`, até `limit`, estão seguidos no disco. */
static uint32_t extent_run(uint32_t ino,const uint8_t *raw,uint32_t logical,uint32_t limit){
    extent_t extent;uint32_t depth;
    if(limit>blocks_per_request())limit=blocks_per_request();
    extent_use(ino,raw);
    if(extent_lookup(raw,logical,&extent,&depth)!=1||extent.unwritten)return 1;
    uint32_t left=extent.length-(logical-extent.logical);
    return left<limit?left:limit;
}

/* Libera o que `node` mapeia a partir de `keep`; pode deixá-lo vazio. */
static int node_truncate(uint8_t *node,uint32_t depth,uint32_t keep){
    static uint8_t children[EXTENT_DEPTH][BLOCK_MAX]; /* um por nível da recursão */
    uint8_t *child=depth?children[depth-1]:0;
    for(uint32_t i=node_count(node);i--;){
        if(!depth){
            extent_t extent=extent_get(node,i);
            if(extent.logical+extent.length<=keep&&extent.logical<keep)return 1;
            uint32_t left=extent.logical<keep?keep-extent.logical:0;
            if(!free_run(extent.start+left,extent.length-left))return 0;
            if(left){extent.length=left;extent_put(node,i,extent);return 1;}
        }else{
            uint32_t block=rd32(node_entry(node,i)+4);
            if(!node_read(block,child,depth-1)||!node_truncate(child,depth-1,keep))return 0;
            if(node_count(child))return node_write(block,child);
            if(!free_run(block,1))return 0;
        }
        node_remove(node,i);
    }
    return 1;
}
/* Quem chama corrige i_blocks e grava o inode. */
static int extent_truncate(uint32_t ino,uint8_t *raw,uint32_t keep){
    uint8_t *root=raw+40;uint32_t depth=rd16(root+6);
    extent_use(ino,raw);
    if(depth>EXTENT_DEPTH||!node_valid(root,EXTENT_ROOT_MAX,depth)||!node_truncate(root,depth,keep))return 0;
    if(!node_count(root)){zero(root,60);node_header(root,0,EXTENT_ROOT_MAX,0);}
    return 1;
}
