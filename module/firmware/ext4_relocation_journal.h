/* SPDX-License-Identifier: GPL-3.0-or-later
 * One bounded JBD2 transaction for relocation on the offline formatter's
 * own EXT4 geometry. Relocation preserves file sizes, inode ownership,
 * directory entries, and the global free count. Never accept arbitrary
 * journal destinations. Only the group table, first inode table and
 * allocation maps from this exact profile may be redone.
 */
static uint32_t ej_be(const uint8_t *p)
{
    return (uint32_t)p[0]<<24 | (uint32_t)p[1]<<16 | (uint32_t)p[2]<<8 | p[3];
}
static uint32_t ej_count(const Volume *v)
{
    return 1u+FMT_ITABLE+(uint32_t)v->groups;
}
static uint32_t ej_target(uint32_t i)
{
    if(!i)return 1;
    return i<=FMT_ITABLE?3u+i:2u+(i-1u-FMT_ITABLE)*FMT_BPG;
}
static uint8_t *ej_payload(ExtEdit *x,uint32_t i)
{
    if(!i)return x->groups;
    if(i<=FMT_ITABLE)return (uint8_t *)x->inodes+(i-1u)*FMT_BLOCK;
    return x->maps+(i-1u-FMT_ITABLE)*FMT_BLOCK;
}
static void ej_header(uint8_t *b,uint32_t kind,uint32_t sequence)
{
    memset(b,0,FMT_BLOCK);
    fmtbe32(b,0xc03b3998u);fmtbe32(b+4,kind);fmtbe32(b+8,sequence);
}
static void ej_descriptor(Volume *v,ExtEdit *x,uint8_t *b,uint32_t sequence)
{
    ej_header(b,1,sequence);
    uint32_t off=12;
    for(uint32_t i=0;i<ej_count(v);++i){
        uint32_t flags=(i?2u:0u)|(i+1u==ej_count(v)?8u:0u);
        if(ej_be(ej_payload(x,i))==0xc03b3998u)flags|=1u;
        fmtbe32(b+off,ej_target(i));fmtbe32(b+off+4,flags);off+=8;
        if(!i){memcpy(b+off,x->sb+104,16);off+=16;}
    }
}
static int ej_home(Volume *v,ExtEdit *x)
{
    for(uint32_t i=0;i<ej_count(v);++i){
        int rc=ext_store(v,ej_target(i),ej_payload(x,i),FMT_BLOCK);
        if(rc)return rc;
    }
    return ext_sync(v);
}
static int ej_finish(Volume *v,ExtEdit *x,uint8_t *js)
{
    int rc;
    if(ej_be(js+28)){
        fmtbe32(js+24,ej_be(js+24)+1u);
        fmtbe32(js+28,0);
        if((rc=ext_store(v,FMT_JSTART,js,FMT_BLOCK)) || (rc=ext_sync(v)))return rc;
    }
    fmt32(x->sb+96,0x42u);
    if((rc=fmt_write(v->host,1024,x->sb,1024)) || (rc=ext_sync(v)))return rc;
    v->fault=0;
    return IFS_FS_OK;
}
static int ej_publish(Volume *v,ExtEdit *x)
{
    uint8_t js[FMT_BLOCK],b[FMT_BLOCK];
    int rc=ext_read(v,FMT_JSTART,js,FMT_BLOCK);
    if(rc)return rc;
    if(ej_be(js+28)||ej_be(js+24)==UINT32_MAX)return IFS_FS_UNSUPPORTED;
    uint32_t seq=ej_be(js+24);
    for(uint32_t g=0;g<v->groups;++g)
        fmt16(x->groups+32u*g+12u,FMT_BPG-ext_occupied(x->maps+g*FMT_BLOCK,FMT_BLOCK));
    /* Prepare an inactive transaction. A lost write here leaves the old
     * allocation intact. No live data is reused during plan execution. */
    ej_descriptor(v,x,b,seq);
    if((rc=ext_store(v,FMT_JSTART+1u,b,FMT_BLOCK)))return rc;
    for(uint32_t i=0;i<ej_count(v);++i){
        const uint8_t *data=ej_payload(x,i);
        if(ej_be(data)==0xc03b3998u){
            memcpy(b,data,FMT_BLOCK);memset(b,0,4);data=b;
        }
        if((rc=ext_store(v,FMT_JSTART+2u+i,data,FMT_BLOCK)))return rc;
    }
    ej_header(b,2,seq);
    if((rc=ext_store(v,FMT_JSTART+2u+ej_count(v),b,FMT_BLOCK)) || (rc=ext_sync(v)))return rc;
    v->fault=1;
    fmt32(x->sb+96,0x46u);
    if((rc=fmt_write(v->host,1024,x->sb,1024)) || (rc=ext_sync(v)))return rc;
    fmtbe32(js+28,1);
    if((rc=ext_store(v,FMT_JSTART,js,FMT_BLOCK)) || (rc=ext_sync(v)) ||
       (rc=ej_home(v,x)))return rc;
    return ej_finish(v,x,js);
}

/* Native superblock recovery bit is set. Validate a complete candidate in
 * memory against the original namespace and allocation census first.
 * An interrupted CREATE/WRITE using the dirty-state bit is never accepted. */
static int ej_replay(Volume *v)
{
    if(v->incompat!=0x46u || v->info.block_bytes!=FMT_BLOCK ||
       !v->groups || v->groups>128u || v->blocks<4096u ||
       v->host->capabilities&IFS_FS_HOST_READ_ONLY)return IFS_FS_UNSUPPORTED;
    uint8_t js[FMT_BLOCK],desc[FMT_BLOCK],b[FMT_BLOCK];
    int rc=ext_read(v,FMT_JSTART,js,FMT_BLOCK);
    if(rc)return rc;
    const uint32_t start=ej_be(js+28),seq=ej_be(js+24);
    if(start>1u || !seq || (start&&seq==UINT32_MAX))return IFS_FS_UNSUPPORTED;
    ExtEdit *log=NULL,*checked=NULL;
    if(start){
        log=v->host->allocate(v->host->context,sizeof(*log)+v->groups*FMT_BLOCK);
        if(!log)return IFS_FS_NO_MEMORY;
        if((rc=ifs_fs_host_read_bytes_v2(v->host,1024u,log->sb,1024)) ||
           (rc=ext_read(v,FMT_JSTART+1,desc,FMT_BLOCK)))goto out;
        for(uint32_t i=0;i<ej_count(v);++i){
            uint8_t *p=ej_payload(log,i);
            if((rc=ext_read(v,FMT_JSTART+2+i,p,FMT_BLOCK)))goto out;
            if(ej_be(desc+16+8*i+(i?16:0))&1u){
                if(ej_be(p)){rc=IFS_FS_CORRUPT;goto out;}
                fmtbe32(p,0xc03b3998u);
            }
        }
        ej_descriptor(v,log,b,seq);
        if(memcmp(desc,b,FMT_BLOCK)){rc=IFS_FS_CORRUPT;goto out;}
        if((rc=ext_read(v,FMT_JSTART+2u+ej_count(v),desc,FMT_BLOCK)))goto out;
        ej_header(b,2,seq);
        if(memcmp(desc,b,FMT_BLOCK)){rc=IFS_FS_CORRUPT;goto out;}
    }
    if((rc=ext_load_mode(v,&checked,log,1)))goto out;
    if(log && (rc=ej_home(v,checked)))goto out;
    if(!(rc=ej_finish(v,checked,js))){
        v->incompat=0x42u;
        v->replayed=start;
    }
out:
    if(checked)ext_drop(v,checked);
    if(log)ext_drop(v,log);
    return rc;
}
static int ext_recover(void *handle,uint32_t flags,uint64_t *repaired)
{
    if(!repaired)return IFS_FS_INVALID;
    *repaired=0;
    if(flags)return IFS_FS_INVALID;
    if(!v2_enter_operation())return IFS_FS_BUSY;
    Volume *v=mounted(handle);
    int rc=ext_writable(v);
    if(!rc && v->plan)rc=IFS_FS_BUSY;
    if(!rc)rc=ext_validate(v);
    if(!rc){*repaired=v->replayed;v->replayed=0;}
    return v2_leave_operation(rc);
}