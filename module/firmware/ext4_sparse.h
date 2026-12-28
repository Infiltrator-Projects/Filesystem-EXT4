/* SPDX-License-Identifier: GPL-3.0-or-later
 * Offline updates on clean mke2fs media with checksummed 64-byte
 * descriptors. Restrict mutation to a verified first-group namespace.
 * Account for file extents, journal and backup metadata in all groups.
 * Never import a pending JBD2 transaction into this offline editor. */
typedef struct {
    uint8_t sb[1024],desc[FMT_BLOCK],ibits[FMT_BLOCK],dir[FMT_BLOCK];
    uint8_t bits[64u*FMT_BLOCK],used[64u*FMT_BLOCK],original[64u*FMT_BLOCK];
    uint32_t root_block,table,imap,orphan,span;
    uint8_t inodes[];
} SparseEdit;

static uint8_t *sp_inode(SparseEdit *x,uint32_t number)
{return x->inodes+(number-1u)*FMT_INODE_BYTES;}

static uint32_t sp_seed(const Volume *v,uint32_t id,const uint8_t *ino)
{return crc_number(crc_number(v->seed,id),u32(ino+100));}

static void sp_inode_sum(const Volume *v,SparseEdit *x,uint32_t id)
{
    uint8_t *ino=sp_inode(x,id);
    fmt16(ino+124,0);fmt16(ino+130,0);
    uint32_t sum=crc32c(sp_seed(v,id,ino),ino,FMT_INODE_BYTES);
    fmt16(ino+124,sum);fmt16(ino+130,sum>>16);
}

static int sp_extent_owners(const Volume *v,SparseEdit *x,uint32_t id)
{
    Inode object;
    int rc=read_inode(v,id,&object);if(rc)return rc;
    const uint8_t *raw=sp_inode(x,id);
    if(id==7u && (v->compat&16u)){
        /* The resize inode's double-indirect root is separate from
         * the reserved descriptor blocks marked by allocation_metadata. */
        uint32_t address=u32(raw+92);
        if(!address || address>=x->span || (object.flags&EXTENTS_FLAG))
            return IFS_FS_UNSUPPORTED;
        for(unsigned i=0;i<15u;++i)
            if(i!=13u && u32(raw+40u+i*4u))return IFS_FS_CORRUPT;
        return ext_mark(x->used,address,1u);
    }
    const uint8_t *eh=object.map;
    if(object.flags!=EXTENTS_FLAG || u16(eh)!=EXTENT_MAGIC || u16(eh+6) ||
       u16(eh+4)!=4u || u16(eh+2)>4u || (u16(raw+128)<4u && id!=8u && id!=x->orphan) ||
       u32(raw+104) || u16(raw+118) || u16(raw+116) ||
       (object.type!=FILE_REGULAR && object.type!=FILE_DIRECTORY))
        return IFS_FS_UNSUPPORTED;
    uint32_t used=0;
    for(unsigned i=0;i<u16(eh+2);++i){
        const uint8_t *entry=eh+12u+12u*i;
        uint32_t first=u32(entry+8),length=u16(entry+4);
        if(u16(entry+6) || !length || length>32768u || u32(entry)!=used ||
           !first || first>=v->blocks || length>v->blocks-first)
            return IFS_FS_UNSUPPORTED;
        rc=ext_mark(x->used,first,length);if(rc)return rc;
        used+=length;
    }
    if(object.bytes>(uint64_t)used*FMT_BLOCK ||
       (used && object.bytes<=(uint64_t)(used-1u)*FMT_BLOCK) ||
       u32(raw+28)!=8u*used)return IFS_FS_UNSUPPORTED;
    if(id==ROOT){
        if(object.type!=FILE_DIRECTORY || object.bytes!=FMT_BLOCK || used!=1u)
            return IFS_FS_UNSUPPORTED;
        x->root_block=u32(eh+20);
        rc=ext_read(v,x->root_block,x->dir,FMT_BLOCK);if(rc)return rc;
        uint32_t end=0;
        rc=directory_end(v,&object,x->dir,0,&end);if(rc)return rc;
        if(end!=FMT_BLOCK-12u)return IFS_FS_CORRUPT;
    }else if(id==8u){
        if(!used || object.type!=FILE_REGULAR)return IFS_FS_CORRUPT;
        uint8_t block[FMT_BLOCK];
        rc=ext_read(v,u32(eh+20),block,FMT_BLOCK);if(rc)return rc;
        const uint8_t magic[]={0xc0,0x3b,0x39,0x98,0,0,0,4};
        if(memcmp(block,magic,8u) || u32(block+28) || u32(block+32) ||
           memcmp(block+48,x->sb+104,16u))return IFS_FS_UNSUPPORTED;
    }
    return IFS_FS_OK;
}

static int sp_scan(Volume *v,SparseEdit *x)
{
    uint8_t *sb=x->sb,*d=x->desc;
    int rc=ifs_fs_host_read_bytes_v2(v->host,1024,sb,1024);if(rc)return rc;
    if(u32(sb+1020)!=crc32c(UINT32_MAX,sb,1020) || u16(sb+56)!=0xef53u ||
       u16(sb+58)!=1u || u32(sb+84)!=11u || u32(sb+224)!=8u || u32(sb+228) || u32(sb+232) ||
       u32(sb+4)!=v->blocks || u32(sb+92)!=v->compat || u32(sb+96)!=v->incompat ||
       u32(sb+100)!=v->ro_compat || u32(sb+0x158))return IFS_FS_CORRUPT;
    x->orphan=(v->compat&0x1000u)?u32(sb+0x280):0u;
    if((v->compat&0x1000u) && (x->orphan<11u || x->orphan>v->inodes_per_group))
        return IFS_FS_UNSUPPORTED;
    if((rc=ext_read(v,1,d,FMT_BLOCK)))return rc;
    uint32_t free_blocks=0,free_inodes=0;
    for(uint32_t group=0;group<v->groups;++group){
        uint8_t *g=d+group*64u;
        uint16_t sum=u16(g+30);fmt16(g+30,0);
        if((uint16_t)crc32c(crc_number(v->seed,group),g,64u)!=sum ||
           u32(g+32) || u32(g+36) || u32(g+40) || u32(g+44) ||
           u16(g+48) || u16(g+50) || u16(g+12)>FMT_BPG ||
           u16(g+14)>v->inodes_per_group)return IFS_FS_CORRUPT;
        fmt16(g+30,sum);
        if(group && u16(g+14)!=v->inodes_per_group)return IFS_FS_UNSUPPORTED;
        free_blocks+=u16(g+12);free_inodes+=u16(g+14);
    }
    if(free_blocks!=u32(sb+12) || free_inodes!=u32(sb+16) ||
       (u16(d+18)&3u))return IFS_FS_CORRUPT;
    x->table=u32(d+8);x->imap=u32(d+4);
    x->span=(uint32_t)v->blocks;
    const uint32_t group_bytes=v->inodes_per_group/8u;
    /* Reserve primary and sparse backup copies before accounting for
     * FLEX_BG maps and inode tables. Every physical range is unique. */
    for(uint32_t group=0;group<v->groups;++group){
        uint32_t base=group*FMT_BPG;
        if(ifs_ext4_group_has_super_ex((v->ro_compat&1u)!=0u,0u,
                                      v->backup_groups[0],v->backup_groups[1],group)){
            uint32_t len=2u+v->reserved_gdt;
            if(len>x->span-base||ext_mark(x->used,base,len))return IFS_FS_CORRUPT;
        }
    }
    for(uint32_t group=0;group<v->groups;++group){
        const uint8_t *g=d+group*64u;
        for(unsigned field=0;field<3u;++field){
            uint32_t start=u32(g+field*4u),n=field==2u?v->inodes_per_group/16u:1u;
            if(!start || start>=x->span || n>x->span-start || ext_mark(x->used,start,n))
                return IFS_FS_CORRUPT;
        }
    }
    if((rc=ext_mark(x->used,x->span,(uint32_t)v->groups*FMT_BPG-x->span)))return rc;
    if((rc=ext_read(v,x->imap,x->ibits,FMT_BLOCK)))return rc;
    if(crc32c(v->seed,x->ibits,group_bytes)!=(u16(d+26)|((uint32_t)u16(d+58)<<16)) ||
       ext_occupied(x->ibits,group_bytes)+u16(d+14)!=v->inodes_per_group)
        return IFS_FS_CORRUPT;
    for(uint32_t group=0;group<v->groups;++group){
        const uint8_t *g=d+group*64u;
        uint8_t *map=x->bits+group*FMT_BLOCK;
        if(u16(g+18)&2u){
            /* BLOCK_UNINIT has only fixed metadata. Never allocate here. */
            memcpy(map,x->used+group*FMT_BLOCK,FMT_BLOCK);
        }else{
            if((rc=ext_read(v,u32(g),map,FMT_BLOCK)))return rc;
            if(crc32c(v->seed,map,FMT_BLOCK)!=(u16(g+24)|((uint32_t)u16(g+56)<<16)))
                return IFS_FS_CORRUPT;
        }
        if(ext_occupied(map,FMT_BLOCK)+u16(g+12)!=FMT_BPG)return IFS_FS_CORRUPT;
    }
    rc=ext_read(v,x->table,x->inodes,v->inodes_per_group*FMT_INODE_BYTES);
    if(rc)return rc;
    for(uint32_t id=1;id<=v->inodes_per_group;++id){
        if(!ext_bit(x->ibits,id-1u)){
            if(id<=10u || id==x->orphan)return IFS_FS_CORRUPT;
            continue;
        }
        if(id<=10u && id!=ROOT && id!=8u && !(id==7u&&(v->compat&16u))){
            if(u32(sp_inode(x,id)+28))return IFS_FS_UNSUPPORTED;
            continue;
        }
        rc=sp_extent_owners(v,x,id);if(rc)return rc;
    }
    if(memcmp(x->bits,x->used,v->groups*FMT_BLOCK))return IFS_FS_CORRUPT;
    memcpy(x->original,x->bits,v->groups*FMT_BLOCK);
    unsigned dots=0;
    for(uint32_t at=0;at<FMT_BLOCK-12u;){
        const uint8_t *e=x->dir+at;
        if(FMT_BLOCK-12u-at<8u)return IFS_FS_CORRUPT;
        uint32_t len=u16(e+4),id=u32(e),name=e[6];
        if(len<8u || (len&3u) || len>FMT_BLOCK-12u-at || name>len-8u)
            return IFS_FS_CORRUPT;
        if(id){
            if(id>v->inodes_per_group || !ext_bit(x->ibits,id-1) || !name ||
               id==x->orphan || (id<11u && id!=ROOT))return IFS_FS_CORRUPT;
            if(id==ROOT){
                if(!at && name==1u && e[8]=='.')dots|=1u;
                else if(at==12u && name==2u && e[8]=='.' && e[9]=='.')dots|=2u;
                else return IFS_FS_CORRUPT;
            }
            for(uint32_t j=0;j<name;++j)if(!e[8+j] || e[8+j]=='/')return IFS_FS_CORRUPT;
        }
        at+=len;
    }
    return dots==3u?IFS_FS_OK:IFS_FS_CORRUPT;
}

static int sp_load(Volume *v,SparseEdit **out)
{
    *out=NULL;
    if(v->fault)return IFS_FS_IO_ERROR;
    if(!v->wide || !v->checksum || !v->filetype || v->first ||
       v->info.block_bytes!=FMT_BLOCK || v->blocks_per_group!=FMT_BPG ||
       v->inode_bytes!=FMT_INODE_BYTES || v->desc_bytes!=64u ||
       v->blocks<4096u || v->blocks>64u*FMT_BPG || !v->groups || v->groups>64u ||
       v->inodes_per_group<16u || v->inodes_per_group>FMT_BPG ||
       (v->inodes_per_group%16u) || v->inodes!=v->inodes_per_group*v->groups ||
       (v->compat&~0x103cu) || !(v->compat&4u) ||
       (v->incompat&~0x2000u)!=0x2c2u || (v->ro_compat&~0x46bu))
        return IFS_FS_UNSUPPORTED;
    if(!(v->host->capabilities&IFS_FS_HOST_READ_ONLY) &&
       (!(v->host->capabilities&IFS_FS_HOST_EXCLUSIVE) ||
        !(v->host->capabilities&IFS_FS_HOST_DURABLE) ||
        !v->host->write_at || !v->host->flush))return IFS_FS_ACCESS;
    const size_t n=sizeof(SparseEdit)+v->inodes_per_group*FMT_INODE_BYTES;
    SparseEdit *x=v->host->allocate(v->host->context,n);
    if(!x)return IFS_FS_NO_MEMORY;
    memset(x,0,n);
    int rc=sp_scan(v,x);
    if(rc)ext_drop(v,x);else *out=x;
    return rc;
}

static int sp_super(Volume *v,SparseEdit *x,unsigned clean)
{
    fmt16(x->sb+58,clean);
    fmt32(x->sb+1020,crc32c(UINT32_MAX,x->sb,1020));
    int rc=fmt_write(v->host,1024,x->sb,sizeof(x->sb));
    return rc?rc:ext_sync(v);
}

static int sp_publish(Volume *v,SparseEdit *x,uint32_t id)
{
    uint8_t *d=x->desc;
    const uint32_t bytes=v->inodes_per_group/8u;
    const uint32_t nodes=v->inodes_per_group-ext_occupied(x->ibits,bytes);
    const uint32_t free_nodes=u32(x->sb+16)-u16(d+14)+nodes;
    const uint32_t isum=crc32c(v->seed,x->ibits,bytes);
    fmt16(d+14,nodes);fmt16(d+26,isum);fmt16(d+58,isum>>16);
    uint32_t blocks=0;
    uint8_t changed[64]={0};
    for(uint32_t group=0;group<v->groups;++group){
        uint8_t *g=d+group*64u;
        uint8_t *map=x->bits+group*FMT_BLOCK,*original=x->original+group*FMT_BLOCK;
        if(memcmp(original,map,FMT_BLOCK)){
            if(u16(g+18)&2u)return IFS_FS_CORRUPT;
            changed[group]=1;
            fmt16(g+12,FMT_BPG-ext_occupied(map,FMT_BLOCK));
            const uint32_t bsum=crc32c(v->seed,map,FMT_BLOCK);
            fmt16(g+24,bsum);fmt16(g+56,bsum>>16);
            for(uint32_t i=0;i<FMT_BLOCK;++i)original[i]|=map[i];
        }
        blocks+=u16(g+12);
        if(!group||changed[group]){
            fmt16(g+30,0);fmt16(g+30,crc32c(crc_number(v->seed,group),g,64u));
        }
    }
    if(ext_bit(x->ibits,id-1u))sp_inode_sum(v,x,id);
    sp_inode_sum(v,x,ROOT);
    fmt32(x->dir+FMT_BLOCK-4u,crc32c(sp_seed(v,ROOT,sp_inode(x,ROOT)),
                                    x->dir,FMT_BLOCK-12u));
    int rc=ext_sync(v);
    if(rc)return rc;
    v->fault=1;
    if((rc=sp_super(v,x,0u)))return rc;
    /* Keep old and new blocks allocated until the new inode and
     * namespace are durable. Never expose a partial update as clean. */
    for(uint32_t group=0;group<v->groups;++group)
        if(changed[group] && (rc=ext_store(v,u32(d+64u*group),
            x->original+group*FMT_BLOCK,FMT_BLOCK)))return rc;
    const uint32_t index=(id-1u)/16u;
    if((rc=ext_sync(v)) ||
       (rc=ext_store(v,x->table,x->inodes,FMT_BLOCK)) ||
       (index && (rc=ext_store(v,x->table+index,x->inodes+index*FMT_BLOCK,FMT_BLOCK))) ||
       (rc=ext_sync(v)) ||
       (rc=ext_store(v,x->root_block,x->dir,FMT_BLOCK)) ||
       (rc=ext_sync(v)))return rc;
    for(uint32_t group=0;group<v->groups;++group)
        if(changed[group] && (rc=ext_store(v,u32(d+64u*group),
            x->bits+group*FMT_BLOCK,FMT_BLOCK)))return rc;
    if((rc=ext_store(v,x->imap,x->ibits,FMT_BLOCK)) ||
       (rc=ext_store(v,1,x->desc,FMT_BLOCK)) || (rc=ext_sync(v)))return rc;
    fmt32(x->sb+12,blocks);fmt32(x->sb+16,free_nodes);
    if((rc=sp_super(v,x,1u)))return rc;
    v->fault=0;
    v->info.free_bytes=(uint64_t)blocks*FMT_BLOCK;
    return IFS_FS_OK;
}

static int sp_name(const char *s)
{
    return s && *s=='/' && s[1] && !strchr(s+1,'/') && strlen(s+1)<=255u &&
           strcmp(s,"/.") && strcmp(s,"/..");
}

static int sp_dir(SparseEdit *x,uint32_t id,const char *name)
{
    const uint32_t end=FMT_BLOCK-12u;
    uint8_t dir[FMT_BLOCK]={0};
    uint32_t last=0,next=0;
    for(uint32_t pos=0;pos<end;pos+=u16(x->dir+pos+4u)){
        const uint8_t *entry=x->dir+pos;
        if(!u32(entry) || u32(entry)==id)continue;
        if(name && entry[6]==strlen(name) && !memcmp(entry+8,name,entry[6]))
            return IFS_FS_EXISTS;
        uint32_t used=(11u+entry[6])&~3u;
        if(used>end-next)return IFS_FS_CORRUPT;
        memcpy(dir+next,entry,8u+entry[6]);fmt16(dir+next+4u,used);
        last=next;next+=used;
    }
    if(name){
        uint32_t len=(uint32_t)strlen(name);
        if(((11u+len)&~3u)>end-next)return IFS_FS_NO_SPACE;
        last=next;
        fmt32(dir+last,id);dir[last+6]=(uint8_t)len;dir[last+7]=1;
        memcpy(dir+last+8,name,len);
    }
    fmt16(dir+last+4u,end-last);
    memcpy(x->dir,dir,end);
    return IFS_FS_OK;
}

static void sp_discard(SparseEdit *x,const uint8_t *inode)
{
    for(uint32_t i=0;i<u16(inode+42);++i){
        const uint8_t *record=inode+52u+12u*i;
        ext_clear(x->bits,u32(record+8),u16(record+4));
    }
}

static int sp_replace(Volume *v,SparseEdit *x,uint32_t id,uint64_t size,
                      uint64_t offset,const void *data,uint32_t len)
{
    if(size>(uint64_t)FMT_BPG*FMT_BLOCK)return IFS_FS_NO_SPACE;
    uint8_t *inode=sp_inode(x,id);
    uint32_t count=(uint32_t)((size+FMT_BLOCK-1u)/FMT_BLOCK),first=0;
    if(count){
        uint32_t run=0;
        for(uint32_t i=0;i<x->span;++i){
            if(u16(x->desc+(i/FMT_BPG)*64u+18u)&2u){
                run=0;i=(i/FMT_BPG+1u)*FMT_BPG-1u;continue;
            }
            if(ext_bit(x->bits,i))run=0;
            else if(++run==count){first=i+1u-count;break;}
        }
        if(!first)return IFS_FS_NO_SPACE;
        int rc=ext_mark(x->bits,first,count);
        if(rc)return rc;
        rc=ext_copy(v,id,first,count,0,offset,data,len);
        if(rc)return rc;
    }
    sp_discard(x,inode);
    memset(inode+52,0,48u);
    fmt16(inode+42,count?1u:0u);
    fmt16(inode+56,count);fmt32(inode+60,first);
    fmt32(inode+4,(uint32_t)size);fmt32(inode+28,count*8u);
    return IFS_FS_OK;
}

/* Only single-link regular files in the verified root can be changed.
 * Leave directory inodes, internal files and extended attributes intact. */
static int sp_change(Volume *v,const char *path,const char *to,unsigned op,
                     uint64_t offset,const void *data,uint32_t len)
{
    int rc=ext_writable(v);if(rc)return rc;
    if(v->plan)return IFS_FS_BUSY;
    if(!sp_name(path) || (op==IFS_FS_CORE_RENAME && !sp_name(to)) ||
       (op==IFS_FS_CORE_WRITE && ((!data && len) || offset>UINT32_MAX-len)))
        return IFS_FS_INVALID;
    SparseEdit *x=NULL;
    if((rc=sp_load(v,&x)))return rc;
    uint32_t id=0;
    for(uint32_t pos=0;pos<FMT_BLOCK-12u;pos+=u16(x->dir+pos+4)){
        const uint8_t *e=x->dir+pos;
        if(u32(e) && e[6]==strlen(path+1) && !memcmp(e+8,path+1,e[6])){
            if(id){rc=IFS_FS_CORRUPT;goto done;}
            id=u32(e);
        }
    }
    uint8_t *inode;
    uint32_t now=v->host->realtime_ns?
        (uint32_t)(v->host->realtime_ns(v->host->context)/1000000000u):0u;
    if(op==IFS_FS_CORE_CREATE){
        if(id){rc=IFS_FS_EXISTS;goto done;}
        for(id=11u;id<=v->inodes_per_group;++id)
            if(!ext_bit(x->ibits,id-1u))break;
        if(id>v->inodes_per_group){rc=IFS_FS_NO_SPACE;goto done;}
        if((rc=sp_dir(x,id,path+1)))goto done;
        fmt_bit(x->ibits,id-1u);
        if(u16(x->desc+28)>v->inodes_per_group-id)
            fmt16(x->desc+28,v->inodes_per_group-id);
        inode=sp_inode(x,id);
        memset(inode,0,FMT_INODE_BYTES);
        fmt16(inode,0100644u);fmt16(inode+26,1u);fmt32(inode+32,EXTENTS_FLAG);
        fmt16(inode+40,EXTENT_MAGIC);fmt16(inode+44,4u);
        fmt16(inode+128,32u);fmt32(inode+144,now);
        fmt32(inode+8,now);fmt32(inode+16,now);
    }else{
        if(!id){rc=IFS_FS_NOT_FOUND;goto done;}
        inode=sp_inode(x,id);
        if((u16(inode)&FILE_TYPE)!=FILE_REGULAR || id<11u || id==x->orphan ||
           u16(inode+26)!=1u || (u16(inode)&06000u)){
            rc=IFS_FS_UNSUPPORTED;goto done;
        }
        unsigned references=0;
        for(uint32_t pos=0;pos<FMT_BLOCK-12u;pos+=u16(x->dir+pos+4))
            if(u32(x->dir+pos)==id)++references;
        if(references!=1u){rc=IFS_FS_CORRUPT;goto done;}
        if(op==IFS_FS_CORE_RENAME || op==IFS_FS_CORE_REMOVE){
            if((rc=sp_dir(x,id,op==IFS_FS_CORE_RENAME?to+1:NULL)))goto done;
            if(op==IFS_FS_CORE_REMOVE){
                sp_discard(x,inode);
                memset(inode,0,FMT_INODE_BYTES);
                ext_clear(x->ibits,id-1u,1u);
            }
        }else{
            uint64_t size=offset;
            if(op==IFS_FS_CORE_WRITE){
                if(!len)goto done;
                if(offset>u32(inode+4)){rc=IFS_FS_UNSUPPORTED;goto done;}
                size=offset+len;
                if(size<u32(inode+4))size=u32(inode+4);
            }else if(op!=IFS_FS_CORE_TRUNCATE){rc=IFS_FS_UNSUPPORTED;goto done;}
            else if(size==u32(inode+4))goto done;
            if((rc=sp_replace(v,x,id,size,offset,data,len)))goto done;
            if(now)fmt32(inode+16,now);
        }
    }
    if(now){
        if(op!=IFS_FS_CORE_REMOVE)fmt32(inode+12,now);
        if(op==IFS_FS_CORE_CREATE || op==IFS_FS_CORE_REMOVE || op==IFS_FS_CORE_RENAME){
            fmt32(sp_inode(x,ROOT)+12,now);fmt32(sp_inode(x,ROOT)+16,now);
        }
    }
    rc=sp_publish(v,x,id);
done:
    ext_drop(v,x);
    return rc;
}
