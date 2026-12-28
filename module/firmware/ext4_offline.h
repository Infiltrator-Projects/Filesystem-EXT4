/* SPDX-License-Identifier: GPL-3.0-or-later
 * Bounded offline editor for clean, flat EXT4 volumes with standard
 * four-entry inode extent roots. No mounted kernel filesystem and no
 * private markers. Validate every allocated block against its owner.
 */
typedef struct {
    uint32_t inode,first,blocks,gap;
} ExtMove;

typedef struct {
    uint8_t sb[1024],groups[FMT_BLOCK],dir[FMT_BLOCK],imap[FMT_BLOCK];
    uint8_t inodes[FMT_IPG][FMT_INODE_BYTES];
    uint32_t count;
    ExtMove files[FMT_IPG];
    uint8_t maps[];
} ExtEdit;

struct ExtPlan {
    uintptr_t token;
    ExtEdit *edit;
    int executed;
};

static uintptr_t ext_serial;

static int ext_read(const Volume *v,uint32_t block,void *data,uint32_t size)
{
    return ifs_fs_host_read_bytes_v2(v->host,(uint64_t)block*FMT_BLOCK,data,size);
}
static int ext_bit(const uint8_t *bits,uint32_t n)
{
    return (bits[n/8u]>>(n%8u))&1u;
}
static int ext_mark(uint8_t *bits,uint32_t start,uint32_t n)
{
    for(uint32_t i=0;i<n;++i){
        if(ext_bit(bits,start+i))return IFS_FS_CORRUPT;
        fmt_bit(bits,start+i);
    }
    return IFS_FS_OK;
}
static void ext_clear(uint8_t *bits,uint32_t first,uint32_t n)
{
    for(uint32_t i=first;i<first+n;++i)bits[i/8u]&=(uint8_t)~(1u<<(i%8u));
}
static int ext_run(const Volume *v,const uint8_t *bits,uint32_t n,uint32_t *at)
{
    uint32_t span=0;
    for(uint32_t i=0;i<v->blocks;++i){
        if(!(i%FMT_BPG) && v->host->cancelled &&
           v->host->cancelled(v->host->context))return IFS_FS_BUSY;
        if(ext_bit(bits,i))span=0;
        else if(++span==n){*at=i+1u-n;return IFS_FS_OK;}
    }
    return IFS_FS_NO_SPACE;
}
static void ext_drop(Volume *v,void *ptr)
{
    if(ptr)v->host->release(v->host->context,ptr);
}
static void ext_release(Volume *v)
{
    if(!v->plan)return;
    ext_drop(v,v->plan->edit);ext_drop(v,v->plan);v->plan=NULL;
}
static uint32_t ext_occupied(const uint8_t *bits,uint32_t bytes)
{
    uint32_t count=0;
    for(uint32_t i=0;i<bytes;++i) {
        uint8_t b=bits[i];
        while(b){b&=(uint8_t)(b-1u);++count;}
    }
    return count;
}

static int ext_regular(Volume *v,ExtEdit *x,uint32_t number)
{
    uint8_t *ino=x->inodes[number-1u];
    if((u16(ino)&FILE_TYPE)!=FILE_REGULAR || u16(ino+26)!=1u ||
       u32(ino+20) || u32(ino+32)!=EXTENTS_FLAG || u32(ino+104) || u32(ino+108) ||
       u32(ino+116) || u16(ino+40)!=EXTENT_MAGIC || u16(ino+44)!=4u ||
       u16(ino+46) || u16(ino+42)>4u)return IFS_FS_UNSUPPORTED;
    uint32_t logical=0,first=0;
    for(uint32_t i=0;i<u16(ino+42);++i){
        const uint8_t *r=ino+52+12*i;
        uint32_t base=u32(r+8),len=u16(r+4);
        if(!len || len>32768u || u16(r+6) || u32(r)!=logical)
            return IFS_FS_UNSUPPORTED;
        if(base>=v->blocks || len>v->blocks-base ||
           ext_mark(x->maps,base,len))return IFS_FS_CORRUPT;
        if(!i)first=base;
        logical+=len;
    }
    if(logical!=(u32(ino+4)+(uint64_t)FMT_BLOCK-1u)/FMT_BLOCK ||
       u32(ino+28)!=logical*8u)return IFS_FS_CORRUPT;
    x->files[x->count++]=(ExtMove){number,first,logical,0u};
    return IFS_FS_OK;
}

static int ext_scan(Volume *v,ExtEdit *x,const ExtEdit *redo,int replay)
{
    uint8_t block[FMT_BLOCK];
    int rc=ifs_fs_host_read_bytes_v2(v->host,1024u,x->sb,sizeof(x->sb));
    if(rc)return rc;
    if(u16(x->sb+56)!=0xef53u || u32(x->sb+92)!=4u ||
       u32(x->sb+96)!=(replay?0x46u:0x42u) || u32(x->sb+100)!=2u ||
       u32(x->sb+24)!=2u || u32(x->sb+28)!=2u ||
       u32(x->sb+32)!=FMT_BPG || u32(x->sb+40)!=FMT_IPG ||
       u16(x->sb+88)!=FMT_INODE_BYTES || u16(x->sb+206) ||
       u16(x->sb+58)!=1u || u32(x->sb+224)!=8u || u32(x->sb+232) ||
       u32(x->sb+4)!=v->blocks || u32(x->sb)!=v->groups*FMT_IPG ||
       u32(x->sb+84)!=11u || u16(x->sb+90))return IFS_FS_UNSUPPORTED;
    if((rc=ext_read(v,1,x->groups,FMT_BLOCK)) ||
       (rc=ext_read(v,4,x->inodes,sizeof(x->inodes))) ||
       (rc=ext_read(v,FMT_META,x->dir,FMT_BLOCK)) ||
       (rc=ext_read(v,FMT_JSTART,block,FMT_BLOCK)))return rc;
    if(redo){
        /* Only placement fields of live regular files and per-group
         * free counts may differ. Unknown or unrelated transactions fail
         * before the first write, including valid foreign journal tags. */
        for(unsigned g=0;g<128;g++){
            const uint8_t *src=redo->groups+g*32u;
            uint8_t *dst=x->groups+g*32u;
            if(g<v->groups)memcpy(dst+12,src+12,2);
            if(memcmp(dst,src,32))return IFS_FS_CORRUPT;
        }
        for(unsigned i=0;i<FMT_IPG;++i){
            const uint8_t *src=redo->inodes[i];
            uint8_t *dst=x->inodes[i];
            if(!memcmp(dst,src,FMT_INODE_BYTES))continue;
            if(i<10 || (u16(dst)&FILE_TYPE)!=FILE_REGULAR ||
               u16(src+42)!=1u || memcmp(dst,src,42) ||
               memcmp(dst+44,src+44,8) ||
               memcmp(dst+100,src+100,FMT_INODE_BYTES-100u))return IFS_FS_CORRUPT;
            memcpy(dst,src,FMT_INODE_BYTES);
        }
    }
    const uint8_t *journal=x->inodes[7],*root=x->inodes[1];
    if(u32(block)!=0x98393bc0u || u32(block+4)!=0x04000000u ||
       u32(block+12)!=0x00100000u || u32(block+16)!=0x00040000u ||
       u32(block+20)!=0x01000000u || u32(block+28)!=(redo?0x01000000u:0u) || u32(block+32) ||
       u32(block+36) || u32(block+40) || u32(block+44) || memcmp(block+48,x->sb+104,16) ||
       u32(journal+4)!=FMT_JOURNAL*FMT_BLOCK || u32(journal+32) ||
       u32(journal+88)!=FMT_JIND || u32(journal+92) || u32(journal+96) ||
       u32(journal+104))return IFS_FS_UNSUPPORTED;
    for(unsigned i=0;i<12u;++i)
        if(u32(journal+40+4*i)!=FMT_JSTART+i)return IFS_FS_CORRUPT;
    if((rc=ext_read(v,FMT_JIND,block,FMT_BLOCK)))return rc;
    for(unsigned i=0;i<FMT_JOURNAL-12u;++i)
        if(u32(block+4*i)!=FMT_JSTART+12u+i)return IFS_FS_CORRUPT;
    if((u16(root)&FILE_TYPE)!=FILE_DIRECTORY || u16(root+26)!=2u ||
       u32(root+4)!=FMT_BLOCK || u32(root+28)!=8u || u32(root+32)!=EXTENTS_FLAG ||
       u32(root+104) || u32(root+108) || u16(root+40)!=EXTENT_MAGIC ||
       u16(root+42)!=1u || u16(root+46) || u32(root+52) ||
       u32(root+56)!=1u || u32(root+60)!=FMT_META)return IFS_FS_UNSUPPORTED;
    if(x->dir[7]!=2u || x->dir[19]!=2u || u32(x->dir)!=2u || u16(x->dir+4)!=12u || x->dir[6]!=1u ||
       x->dir[8]!='.' || u32(x->dir+12)!=2u || x->dir[18]!=2u ||
       memcmp(x->dir+20,"..",2))return IFS_FS_CORRUPT;
    memset(x->imap+FMT_IPG/8u,255,FMT_BLOCK-FMT_IPG/8u);
    ext_mark(x->imap,0,10);
    for(uint32_t g=0;g<v->groups;++g) {
        const uint32_t base=g*FMT_BPG,remain=(uint32_t)v->blocks-base;
        if(remain<=FMT_META)return IFS_FS_UNSUPPORTED;
        ext_mark(x->maps,base,g?FMT_META:FMT_JSTART+FMT_JOURNAL);
        if(remain<FMT_BPG)ext_mark(x->maps,base+remain,FMT_BPG-remain);
    }
    for(uint32_t pos=12;pos<FMT_BLOCK;){
        if(pos>FMT_BLOCK-8u)return IFS_FS_CORRUPT;
        const uint8_t *ent=x->dir+pos;
        uint32_t len=u16(ent+4),id=u32(ent);
        if(len<8u || len%4u || len>FMT_BLOCK-pos || ent[6]>len-8u)return IFS_FS_CORRUPT;
        if(pos>12u) {
            if(id<11u || id>FMT_IPG || ent[7]!=1u || !ent[6] ||
               memchr(ent+8,'/',ent[6]) || memchr(ent+8,0,ent[6]))
                return IFS_FS_UNSUPPORTED;
            /* Duplicate names, including either dot entry, are ambiguous. */
            for(uint32_t prev=0;prev<pos;prev+=u16(x->dir+prev+4u))
                if(x->dir[prev+6u]==ent[6] && !memcmp(x->dir+prev+8u,ent+8u,ent[6]))
                    return IFS_FS_CORRUPT;
            if(ext_bit(x->imap,id-1u))return IFS_FS_CORRUPT;
            fmt_bit(x->imap,id-1u);
            if((rc=ext_regular(v,x,id)))return rc;
        }
        pos+=len;
    }
    uint32_t free_blocks=0;
    for(uint32_t g=0;g<v->groups;++g) {
        const uint32_t base=g*FMT_BPG;
        uint8_t *d=x->groups+32u*g;
        if(u32(d)!=base+2u || u32(d+4)!=base+3u || u32(d+8)!=base+4u ||
           u16(d+18))return IFS_FS_UNSUPPORTED;
        if(redo)memcpy(block,redo->maps+g*FMT_BLOCK,FMT_BLOCK);
        else if((rc=ext_read(v,base+2u,block,FMT_BLOCK)))return rc;
        if(memcmp(block,x->maps+g*FMT_BLOCK,FMT_BLOCK))return IFS_FS_CORRUPT;
        uint32_t free=FMT_BPG-ext_occupied(block,FMT_BLOCK);
        if(u16(d+12)!=free)return IFS_FS_CORRUPT;
        free_blocks+=free;
        if((rc=ext_read(v,base+3u,block,FMT_BLOCK)))return rc;
        if(!g) {
            if(memcmp(block,x->imap,FMT_BLOCK) || u16(d+14)!=FMT_IPG-10u-x->count)
                return IFS_FS_CORRUPT;
        } else if(ext_occupied(block,FMT_IPG/8u) || u16(d+14)!=FMT_IPG)
            return IFS_FS_UNSUPPORTED;
    }
    return free_blocks==u32(x->sb+12) &&
        u32(x->sb+16)==v->groups*FMT_IPG-10u-x->count?IFS_FS_OK:IFS_FS_CORRUPT;
}

static int ext_load_mode(Volume *v,ExtEdit **out,const ExtEdit *redo,int replay)
{
    *out=NULL;
    if(!v)return IFS_FS_INVALID;
    if(v->fault)return IFS_FS_IO_ERROR;
    if(v->info.block_bytes!=FMT_BLOCK || v->first || v->blocks<4096 ||
       v->blocks_per_group!=FMT_BPG || v->inodes_per_group!=FMT_IPG ||
       v->inode_bytes!=FMT_INODE_BYTES || v->desc_bytes!=32u || v->reserved_gdt ||
       !v->groups || v->groups>128u || v->compat!=4u ||
       v->incompat!=(replay?0x46u:0x42u) || v->ro_compat!=2u)return IFS_FS_UNSUPPORTED;
    const size_t n=sizeof(ExtEdit)+v->groups*FMT_BLOCK;
    ExtEdit *x=v->host->allocate(v->host->context,n);
    if(!x)return IFS_FS_NO_MEMORY;
    memset(x,0,n);
    int rc=ext_scan(v,x,redo,replay);
    if(rc)ext_drop(v,x);else *out=x;
    return rc;
}

static int ext_load(Volume *v,ExtEdit **out)
{
    return ext_load_mode(v,out,NULL,0);
}
static int ext_writable(const Volume *v)
{
    if(!v)return IFS_FS_INVALID;
    if(v->fault)return IFS_FS_IO_ERROR;
    return v->host->capabilities&IFS_FS_HOST_READ_ONLY?IFS_FS_ACCESS:IFS_FS_OK;
}
static int ext_store(Volume *v,uint32_t block,const void *data,uint32_t n)
{
    return fmt_write(v->host,(uint64_t)block*FMT_BLOCK,data,n);
}
static int ext_sync(Volume *v)
{
    return v->host->flush(v->host->context)?IFS_FS_IO_ERROR:IFS_FS_OK;
}
/* Offline e2fsck semantics, not journal replay. Publish only after writing
 * and rereading replacement data. Keep the primary superblock unclean
 * through metadata updates, and stop on any failed durability barrier. */
static int ext_publish(Volume *v,ExtEdit *x)
{
    int rc=ext_sync(v);
    if(rc)return rc;
    v->fault=1;
    fmt16(x->sb+58,0u);
    if((rc=fmt_write(v->host,1024u,x->sb,sizeof(x->sb))) || (rc=ext_sync(v)))return rc;
    uint8_t combined[FMT_BLOCK];
    for(uint32_t g=0;g<v->groups;++g) {
        if((rc=ext_read(v,g*FMT_BPG+2u,combined,FMT_BLOCK)))return rc;
        const uint8_t *map=x->maps+g*FMT_BLOCK;
        if(memcmp(combined,map,FMT_BLOCK)){
            for(unsigned i=0;i<FMT_BLOCK;++i)combined[i]|=map[i];
            if((rc=ext_store(v,g*FMT_BPG+2u,combined,FMT_BLOCK)))return rc;
        }
    }
    if((rc=ext_store(v,3u,x->imap,FMT_BLOCK)) || (rc=ext_sync(v)) ||
       (rc=ext_store(v,4u,x->inodes,sizeof(x->inodes))) || (rc=ext_sync(v)) ||
       (rc=ext_store(v,FMT_META,x->dir,FMT_BLOCK)) || (rc=ext_sync(v)))return rc;
    uint32_t free_blocks=0;
    for(uint32_t g=0;g<v->groups;++g) {
        uint8_t *map=x->maps+g*FMT_BLOCK;
        uint32_t free=FMT_BPG-ext_occupied(map,FMT_BLOCK);
        free_blocks+=free;
        fmt16(x->groups+32u*g+12u,free);
        if((rc=ext_store(v,g*FMT_BPG+2u,map,FMT_BLOCK)))return rc;
    }
    fmt16(x->groups+14,FMT_IPG-10u-x->count);
    fmt32(x->sb+12,free_blocks);
    fmt32(x->sb+16,(uint32_t)v->groups*FMT_IPG-10u-x->count);
    if((rc=ext_store(v,1,x->groups,FMT_BLOCK)) || (rc=ext_sync(v)))return rc;
    fmt16(x->sb+58,1u);
    if((rc=fmt_write(v->host,1024u,x->sb,sizeof(x->sb))) || (rc=ext_sync(v)))return rc;
    v->fault=0;
    v->info.free_bytes=(uint64_t)free_blocks*FMT_BLOCK;
    return IFS_FS_OK;
}
static int ext_create_impl(Volume *v,const char *path,uint32_t kind)
{
    int rc=ext_writable(v);
    if(rc)return rc;
    if(v->plan)return IFS_FS_BUSY;
    if(kind!=IFS_FS_ENTRY_FILE)return IFS_FS_UNSUPPORTED;
    if(!path || *path!='/' || !path[1] || strchr(path+1,'/') ||
       !strcmp(path,"/.") || !strcmp(path,"/.."))return IFS_FS_INVALID;
    const size_t n=strlen(path+1);
    if(n>255u)return IFS_FS_INVALID;
    ExtEdit *x=NULL;
    if((rc=ext_load(v,&x)))return rc;
    uint32_t at=12;
    for(;;){
        const uint8_t *entry=x->dir+at;
        uint32_t len=u16(entry+4);
        if(n==entry[6] && !memcmp(entry+8,path+1,n)){rc=IFS_FS_EXISTS;goto done;}
        if(at+len==FMT_BLOCK)break;
        at+=len;
    }
    uint32_t used=(11u+x->dir[at+6u])&~3u;
    uint32_t id=11u;
    while(id<=FMT_IPG && ext_bit(x->imap,id-1u))++id;
    if(id>FMT_IPG || FMT_BLOCK-at<used+((11u+n)&~3u)){
        rc=IFS_FS_NO_SPACE;goto done;
    }
    fmt16(x->dir+at+4u,used);at+=used;
    uint8_t *ent=x->dir+at;
    memset(ent,0,FMT_BLOCK-at);
    fmt32(ent,id);fmt16(ent+4,FMT_BLOCK-at);ent[6]=(uint8_t)n;ent[7]=1u;
    memcpy(ent+8,path+1,n);
    uint8_t *ino=x->inodes[id-1u];
    memset(ino,0,FMT_INODE_BYTES);
    fmt16(ino,0100644u);fmt16(ino+26,1u);
    fmt32(ino+32,EXTENTS_FLAG);fmt16(ino+40,EXTENT_MAGIC);fmt16(ino+44,4u);
    if(v->host->realtime_ns) {
        uint32_t now=(uint32_t)(v->host->realtime_ns(v->host->context)/1000000000u);
        fmt32(ino+8,now);fmt32(ino+12,now);fmt32(ino+16,now);
        fmt32(x->inodes[1]+12,now);fmt32(x->inodes[1]+16,now);
    }
    fmt_bit(x->imap,id-1u);++x->count;
    rc=ext_publish(v,x);
done:
    ext_drop(v,x);return rc;
}
static void ext_repoint(ExtEdit *x,uint8_t *ino,uint32_t base,uint32_t len)
{
    for(uint32_t i=0;i<u16(ino+42);++i) {
        uint8_t *r=ino+52+12*i;
        ext_clear(x->maps,u32(r+8),u16(r+4));
    }
    memset(ino+52,0,48u);
    fmt16(ino+42,1u);fmt16(ino+56,len);fmt32(ino+60,base);
}

/* Use at most two 64 KiB transfer windows. Handles arbitrary offsets and
 * final partial blocks without treating padding as user data. */
static int ext_copy(Volume *v,uint32_t id,uint32_t first,uint32_t blocks,
                    uint32_t source_start,uint64_t offset,const void *data,uint32_t bytes)
{
    Inode old;
    int rc=read_inode(v,id,&old);
    if(rc)return rc;
    const uint32_t batch=16u*FMT_BLOCK;
    uint8_t *buf=v->host->allocate(v->host->context,2u*batch);
    if(!buf)return IFS_FS_NO_MEMORY;
    for(uint32_t i=0;i<blocks;i+=16u) {
        const uint32_t n=(blocks-i<16u?blocks-i:16u)*FMT_BLOCK;
        const uint64_t start=(uint64_t)(source_start+i)*FMT_BLOCK;
        memset(buf,0,n);
        if(start<old.bytes) {
            const uint32_t keep=(uint32_t)(old.bytes-start<n?old.bytes-start:n);
            if((rc=read_data(v,&old,start,buf,keep)))break;
        }
        if(bytes && offset<start+n && offset+bytes>start) {
            const uint64_t lo=offset>start?offset:start;
            const uint64_t hi=offset+bytes<start+n?offset+bytes:start+n;
            memcpy(buf+(lo-start),(const uint8_t *)data+(lo-offset),(size_t)(hi-lo));
        }
        if((rc=ext_store(v,first+i,buf,n)) || (rc=ext_read(v,first+i,buf+batch,n)))break;
        if(memcmp(buf,buf+batch,n)){rc=IFS_FS_IO_ERROR;break;}
    }
    ext_drop(v,buf);return rc;
}
static int ext_write_impl(Volume *v,const char *path,uint64_t offset,
                          const void *data,uint32_t bytes)
{
    int rc=ext_writable(v);
    if(rc)return rc;
    if(v->plan)return IFS_FS_BUSY;
    if(!path || (!data && bytes) || offset>UINT32_MAX-bytes)return IFS_FS_INVALID;
    ExtEdit *x=NULL;
    if((rc=ext_load(v,&x)))return rc;
    Inode old;Dirent entry;
    rc=resolve(v,path,&old,&entry);
    if(rc || !bytes)goto done;
    if(old.type!=FILE_REGULAR || entry.number<11u || entry.number>FMT_IPG ||
       offset>old.bytes){rc=IFS_FS_UNSUPPORTED;goto done;}
    uint8_t *ino=x->inodes[entry.number-1u];
    uint32_t end=(uint32_t)(offset+bytes>old.bytes?offset+bytes:old.bytes);
    uint32_t total=(end-1u)/FMT_BLOCK+1u,records=u16(ino+42);
    if(total>32768u){rc=IFS_FS_NO_SPACE;goto done;}
    uint32_t skip=offset==old.bytes && !(offset%FMT_BLOCK) && records<4u?
        (uint32_t)(offset/FMT_BLOCK):0u;
    uint32_t need=total-skip,base=0u;
    if((rc=ext_run(v,x->maps,need,&base)) || (rc=ext_mark(x->maps,base,need)) ||
       (rc=ext_copy(v,entry.number,base,need,skip,offset,data,bytes)))goto done;
    if(skip) {
        uint8_t *last=ino+52+12*(records-1u);
        if(u32(last+8)+u16(last+4)==base)fmt16(last+4,u16(last+4)+need);
        else {
            fmt16(ino+42,records+1u);
            uint8_t *next=last+12;
            fmt32(next,skip);fmt16(next+4,need);fmt16(next+6,0);fmt32(next+8,base);
        }
    } else ext_repoint(x,ino,base,total);
    fmt32(ino+4,end);fmt32(ino+28,total*8u);
    if(v->host->realtime_ns) {
        uint32_t now=(uint32_t)(v->host->realtime_ns(v->host->context)/1000000000u);
        fmt32(ino+12,now);fmt32(ino+16,now);
    }
    rc=ext_publish(v,x);
done:
    ext_drop(v,x);return rc;
}

#include "ext4_sparse.h"

static int ext_validate(Volume *v)
{
    if(v && v->checksum){
        SparseEdit *edit=NULL;
        int result=sp_load(v,&edit);
        ext_drop(v,edit);return result;
    }
    ExtEdit *x=NULL;
    int rc=ext_load(v,&x);
    if(x)ext_drop(v,x);
    return rc;
}

static int ext_check(void *h,uint32_t flags,uint64_t *errors)
{
    if(!errors || flags)return IFS_FS_INVALID;
    *errors=0;
    if(!v2_enter_operation())return IFS_FS_BUSY;
    int rc=ext_validate(mounted(h));
    if(rc==IFS_FS_CORRUPT)*errors=1u;
    return v2_leave_operation(rc);
}
static int ext_create(void *h,const char *path,uint32_t kind)
{
    if(!v2_enter_operation())return IFS_FS_BUSY;
    Volume *v=mounted(h);
    if(v && v->checksum)
        return v2_leave_operation(kind==IFS_FS_ENTRY_FILE?
            sp_change(v,path,NULL,IFS_FS_CORE_CREATE,0,NULL,0):IFS_FS_UNSUPPORTED);
    return v2_leave_operation(ext_create_impl(v,path,kind));
}
static int ext_write(void *h,const char *path,uint64_t off,const void *buf,uint32_t n)
{
    if(!v2_enter_operation())return IFS_FS_BUSY;
    Volume *v=mounted(h);
    return v2_leave_operation(v && v->checksum?
        sp_change(v,path,NULL,IFS_FS_CORE_WRITE,off,buf,n):
        ext_write_impl(v,path,off,buf,n));
}

static int ext_free_span(const Volume *v,const uint8_t *map,uint32_t first,uint32_t n)
{
    if(first>v->blocks || n>v->blocks-first)return 0;
    for(uint32_t i=0;i<n;++i)if(ext_bit(map,first+i))return 0;
    return 1;
}

static int ext_plan_impl(Volume *v,const char *path,uint32_t policy,void **out)
{
    if(!v || !path || (policy && policy!=10u))return IFS_FS_INVALID;
    if(v->plan || ext_serial==UINTPTR_MAX)return IFS_FS_BUSY;
    uint32_t selected=0;
    if(strcmp(path,"/")) {
        Inode ino;Dirent leaf;
        int rc=resolve(v,path,&ino,&leaf);
        if(rc)return rc;
        if(ino.type!=FILE_REGULAR)return IFS_FS_INVALID;
        selected=leaf.number;
    }
    ExtEdit *x=NULL;
    int rc=ext_load(v,&x);
    if(rc)return rc;
    const size_t bytes=v->groups*FMT_BLOCK;
    struct ExtPlan *p=v->host->allocate(v->host->context,sizeof(*p));
    uint8_t *reserve=v->host->allocate(v->host->context,bytes);
    if(!p || !reserve){rc=IFS_FS_NO_MEMORY;goto done;}
    memcpy(reserve,x->maps,bytes);
    /* Retain existing gaps before picking any new destinations. A second
     * pass on an already qualified layout must leave the volume untouched. */
    for(uint32_t i=0;i<x->count;++i) {
        ExtMove *f=x->files+i;
        const uint8_t *ino=x->inodes[f->inode-1u];
        if(!f->blocks || (selected && selected!=f->inode)){f->first=0;continue;}
        if(f->blocks>32768u){rc=IFS_FS_UNSUPPORTED;goto done;}
        f->gap=policy?(f->blocks+9u)/10u:0u;
        if(u16(ino+42)==1u && ext_free_span(v,reserve,f->first+f->blocks,f->gap)){
            ext_mark(reserve,f->first+f->blocks,f->gap);
            f->first=0;
        }
    }
    for(uint32_t i=0;i<x->count;++i) {
        ExtMove *f=x->files+i;
        if(!f->first)continue;
        if((rc=ext_run(v,reserve,f->blocks+f->gap,&f->first)) ||
           (rc=ext_mark(reserve,f->first,f->blocks+f->gap)))goto done;
    }
    *p=(struct ExtPlan){++ext_serial,x,0};
    v->plan=p;
    *out=(void *)p->token;
done:
    ext_drop(v,reserve);
    if(rc){ext_drop(v,x);ext_drop(v,p);}
    return rc;
}

static int ext_plan(void *h,const char *path,uint32_t policy,void **out)
{
    if(!out)return IFS_FS_INVALID;
    *out=NULL;
    if(!v2_enter_operation())return IFS_FS_BUSY;
    return v2_leave_operation(ext_plan_impl(mounted(h),path,policy,out));
}
static int ext_match(const Volume *v,void *plan)
{
    return v && v->plan && v->plan->token==(uintptr_t)plan;
}
#include "ext4_relocation_journal.h"

static int ext_execute_impl(Volume *v,void *plan,uint64_t *moved)
{
    if(!ext_match(v,plan) || v->plan->executed)return IFS_FS_INVALID;
    int rc=ext_writable(v);
    if(rc)return rc;
    ExtEdit *x=v->plan->edit,*fresh=NULL;
    if((rc=ext_load(v,&fresh)))return rc;
    int stale=memcmp(fresh,x,offsetof(ExtEdit,files)) ||
              memcmp(fresh->maps,x->maps,v->groups*FMT_BLOCK);
    ext_drop(v,fresh);
    if(stale)return IFS_FS_BUSY;
    uint64_t total=0;
    v->plan->executed=-1;
    for(uint32_t i=0;i<x->count;++i){
        ExtMove f=x->files[i];
        if(!f.first)continue;
        if((rc=ext_copy(v,f.inode,f.first,f.blocks,0,0,NULL,0)) ||
           (rc=ext_mark(x->maps,f.first,f.blocks)))return rc;
        uint8_t *ino=x->inodes[f.inode-1u];
        total+=u32(ino+4);
        ext_repoint(x,ino,f.first,f.blocks);
    }
    if(total && (rc=ej_publish(v,x)))return rc;
    *moved=total;
    v->plan->executed=1;
    return IFS_FS_OK;
}
static int ext_execute(void *h,void *plan,uint64_t *moved)
{
    if(!moved)return IFS_FS_INVALID;
    *moved=0;
    if(!v2_enter_operation())return IFS_FS_BUSY;
    return v2_leave_operation(ext_execute_impl(mounted(h),plan,moved));
}

static int ext_verify(void *h,void *plan)
{
    if(!v2_enter_operation())return IFS_FS_BUSY;
    Volume *v=mounted(h);
    if(!ext_match(v,plan) || v->plan->executed!=1)
        return v2_leave_operation(IFS_FS_INVALID);
    ExtEdit *x=NULL,*want=v->plan->edit;
    int rc=ext_load(v,&x);
    if(!rc) {
        if(memcmp(want->inodes,x->inodes,sizeof(x->inodes)) ||
           memcmp(want->dir,x->dir,sizeof(x->dir)) ||
           memcmp(want->maps,x->maps,v->groups*FMT_BLOCK))rc=IFS_FS_CORRUPT;
        for(uint32_t i=0;!rc && i<want->count;++i){
            ExtMove f=want->files[i];
            if(!f.gap && !f.first)continue;
            const uint8_t *ino=x->inodes[f.inode-1u];
            if(u16(ino+42)!=1u || (f.first && u32(ino+60)!=f.first) ||
               !ext_free_span(v,x->maps,u32(ino+60)+f.blocks,f.gap))rc=IFS_FS_CORRUPT;
        }
        ext_drop(v,x);
    }
    return v2_leave_operation(rc);
}
static void ext_release_plan(void *h,void *plan)
{
    if(!v2_enter_operation())return;
    Volume *v=mounted(h);
    if(ext_match(v,plan))ext_release(v);
    (void)v2_leave_operation(IFS_FS_OK);
}

/* Repack ordinary ext4 directory records; preserve the actual inode numbers. */
static int ext_dir_edit(ExtEdit *x,uint32_t id,const char *to)
{
    uint8_t dir[FMT_BLOCK]={0};
    uint32_t at=0,last=0;
    size_t len=to?strlen(to+1):0;
    for(uint32_t pos=0;pos<FMT_BLOCK;pos+=u16(x->dir+pos+4)){
        const uint8_t *old=x->dir+pos;
        int target=u32(old)==id;
        if(target&&!to)continue;
        if(!target&&to&&len==old[6]&&!memcmp(old+8,to+1,len))return IFS_FS_EXISTS;
        uint32_t n=target?(uint32_t)len:old[6];
        uint32_t bytes=(11u+n)&~3u;
        if(bytes>FMT_BLOCK-at)return IFS_FS_NO_SPACE;
        memcpy(dir+at,old,8);fmt16(dir+at+4,bytes);dir[at+6]=(uint8_t)n;
        memcpy(dir+at+8,target?(const uint8_t *)to+1:old+8,n);
        last=at;at+=bytes;
    }
    fmt16(dir+last+4,FMT_BLOCK-last);memcpy(x->dir,dir,FMT_BLOCK);
    return IFS_FS_OK;
}
static int ext_edit(Volume *v,const char *path,const char *to,uint64_t size,unsigned op)
{
    int rc=ext_writable(v);if(rc)return rc;
    if(v->plan)return IFS_FS_BUSY;
    if(!path||*path!='/'||!path[1]||strchr(path+1,'/'))return IFS_FS_INVALID;
    if(op==IFS_FS_CORE_RENAME&&(!to||*to!='/'||!to[1]||strlen(to+1)>255u||
       strchr(to+1,'/')||!strcmp(to,"/.")||!strcmp(to,"/..")))return IFS_FS_INVALID;
    ExtEdit *x=NULL;
    if((rc=ext_load(v,&x)))return rc;
    Inode file;Dirent entry;
    if((rc=resolve(v,path,&file,&entry)))goto done;
    if(file.type!=FILE_REGULAR||entry.number<11u||entry.number>FMT_IPG){
        rc=IFS_FS_UNSUPPORTED;goto done;
    }
    uint8_t *ino=x->inodes[entry.number-1u];
    uint32_t now=v->host->realtime_ns?(uint32_t)(v->host->realtime_ns(v->host->context)/1000000000u):0;
    if(op==IFS_FS_CORE_TRUNCATE){
        if(size>32768ull*FMT_BLOCK){rc=IFS_FS_NO_SPACE;goto done;}
        if(size==file.bytes)goto done;
        uint32_t count=(uint32_t)((size+FMT_BLOCK-1u)/FMT_BLOCK);
        if(size>file.bytes){
            uint32_t base=0;
            if((rc=ext_run(v,x->maps,count,&base))||(rc=ext_mark(x->maps,base,count))||
               (rc=ext_copy(v,entry.number,base,count,0,0,NULL,0)))goto done;
            ext_repoint(x,ino,base,count);
        }else{
            uint32_t used=0,left=count;
            for(uint32_t i=0;i<u16(ino+42);i++){
                uint8_t *r=ino+52+12*i;uint32_t len=u16(r+4),keep=len<left?len:left;
                ext_clear(x->maps,u32(r+8)+keep,len-keep);
                if(keep){fmt16(r+4,keep);used++;left-=keep;}
                else memset(r,0,12);
            }
            fmt16(ino+42,used);
        }
        fmt32(ino+4,(uint32_t)size);fmt32(ino+28,count*8u);
        if(now){fmt32(ino+12,now);fmt32(ino+16,now);}
    }else{
        if((rc=ext_dir_edit(x,entry.number,to)))goto done;
        if(now){fmt32(x->inodes[1]+12,now);fmt32(x->inodes[1]+16,now);fmt32(ino+12,now);}
        if(op==IFS_FS_CORE_REMOVE){
            for(uint32_t i=0;i<u16(ino+42);i++){
                const uint8_t *r=ino+52+12*i;ext_clear(x->maps,u32(r+8),u16(r+4));
            }
            memset(ino,0,FMT_INODE_BYTES);ext_clear(x->imap,entry.number-1u,1u);x->count--;
        }
    }
    rc=ext_publish(v,x);
done:
    ext_drop(v,x);return rc;
}
static int edit_file(void *h,const char *path,const char *to,uint64_t size,unsigned op)
{
    if(!v2_enter_operation())return IFS_FS_BUSY;
    Volume *v=mounted(h);
    return v2_leave_operation(v && v->checksum?
        sp_change(v,path,to,op,size,NULL,0):ext_edit(v,path,to,size,op));
}

static int remove_regular(void *h,const char *p)
{return edit_file(h,p,NULL,0,IFS_FS_CORE_REMOVE);}
static int rename_regular(void *h,const char *p,const char *to)
{return edit_file(h,p,to,0,IFS_FS_CORE_RENAME);}
static int truncate_regular(void *h,const char *p,uint64_t bytes)
{return edit_file(h,p,NULL,bytes,IFS_FS_CORE_TRUNCATE);}
