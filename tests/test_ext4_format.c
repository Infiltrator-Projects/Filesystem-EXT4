/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include <infiltratr/filesystem_module_v2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/random.h>
#include <errno.h>
extern const IfsFsModuleApiV2 *infiltrator_filesystem_api_v2(void);
typedef struct {int fd;uint64_t bytes;uint32_t sector;unsigned writes,flushes,fail_flush;} Media;
static int read_at(void *ctx,uint64_t at,void *p,uint32_t n)
{
    Media *m=ctx;
    if(at%m->sector || n%m->sector || n>m->sector || at>m->bytes || n>m->bytes-at)return -1;
    return pread(m->fd,p,n,(off_t)at)==(ssize_t)n?0:-1;
}
static int write_at(void *ctx,uint64_t at,const void *p,uint32_t n)
{
    Media *m=ctx;
    if(at%m->sector || n%m->sector || n>m->sector || at>m->bytes || n>m->bytes-at)return -1;
    ++m->writes;
    return pwrite(m->fd,p,n,(off_t)at)==(ssize_t)n?0:-1;
}
static int flush(void *ctx)
{
    Media *m=ctx;
    if(++m->flushes==m->fail_flush)return -1;
    return fsync(m->fd);
}
static void *allocate(void *ctx,size_t n){(void)ctx;return malloc(n);}
static void release(void *ctx,void *p){(void)ctx;free(p);}
static int entropy(void *ctx,void *p,uint32_t n)
{(void)ctx;return getrandom(p,n,0)==(ssize_t)n?0:-1;}
static int fail_entropy(void *ctx,void *p,uint32_t n)
{(void)ctx;(void)p;(void)n;return -1;}
#define CHECK(x) do {if(!(x)){fprintf(stderr,"EXT4 format line %d: %s\n",__LINE__,#x);goto done;}}while(0)
int main(int argc,char **argv)
{
    const IfsFsModuleApiV2 *api=infiltrator_filesystem_api_v2();
    if(!ifs_fs_api_v2_valid(api,"ext4"))return 1;
    const IfsFsCoreOpsV2 *core=(const void*)ifs_fs_group_v2(api,IFS_FS_GROUP_CORE);
    const IfsFsVolumeOpsV2 *vol=(const void*)ifs_fs_group_v2(api,IFS_FS_GROUP_VOLUME);
    if(!core || !vol || !vol->format)return 1;
    char temp[]="/tmp/ifs-ext4-format.XXXXXX";
    if(argc!=1 && argc!=4)return 2;
    Media m={.bytes=64ull*1024u*1024u,.sector=512u};
    if(argc==4) {
        m.bytes=strtoull(argv[2],NULL,10)*1024u*1024u;
        m.sector=(uint32_t)strtoul(argv[3],NULL,10);
        m.fd=open(argv[1],O_CREAT|O_EXCL|O_RDWR|O_NOFOLLOW,0600);
    } else m.fd=mkstemp(temp);
    if(m.fd<0)return 2;
    if(argc==1)unlink(temp);
    int result=1;
    CHECK(ftruncate(m.fd,(off_t)m.bytes)==0);
    const IfsFsFormatProfileOpsV2 *profiles=(const void *)ifs_fs_group_v2(
        api,IFS_FS_GROUP_FORMAT_PROFILE);
    IfsFsFormatProfileV2 profile={.structure_bytes=sizeof(profile)-1u};
    CHECK(profiles && profiles->get_default);
    CHECK(profiles->get_default(NULL)==IFS_FS_INVALID);
    CHECK(profiles->get_default(&profile)==IFS_FS_INVALID);
    profile.structure_bytes=sizeof(profile);
    CHECK(profiles->get_default(&profile)==IFS_FS_OK);
    CHECK(ifs_fs_format_profile_v2_valid(&profile));
    CHECK(profile.format_variant==4u && profile.probe_variant==4u &&
          profile.exact_block_bytes==4096u && profile.minimum_bytes<=m.bytes &&
          profile.maximum_bytes>=m.bytes && profile.layout==IFS_FS_LAYOUT_MULTI_EXTENT);
    CHECK(profile.flags==(IFS_FS_FORMAT_ACCEPTS_LABEL|IFS_FS_FORMAT_REQUIRE_CHECK) && !m.writes);
    IfsFsHostRuntimeV2 h={
        .abi_version=IFS_FS_HOST_ABI_V2,.structure_bytes=sizeof(h),
        .capabilities=IFS_FS_HOST_EXCLUSIVE|IFS_FS_HOST_DURABLE,
        .volume_bytes=m.bytes,.logical_sector_bytes=m.sector,
        .physical_sector_bytes=m.sector,.maximum_transfer_bytes=m.sector,
        .context=&m,.read_at=read_at,.write_at=write_at,.flush=flush,
        .allocate=allocate,.release=release,.random_bytes=entropy
    },ro=h;
    ro.capabilities=IFS_FS_HOST_READ_ONLY;ro.write_at=NULL;ro.flush=NULL;
    CHECK(vol->format(&ro,4u,"EXT4TEST",0u)==IFS_FS_ACCESS);
    CHECK(vol->format(&h,3u,"EXT4TEST",0u)==IFS_FS_UNSUPPORTED);
    CHECK(vol->format(&h,4u,"01234567890123456",0u)==IFS_FS_INVALID);
    CHECK(!m.writes && !m.flushes);
    /* Entropy failure is a preflight rejection, not partial format. */
    h.random_bytes=NULL;
    CHECK(vol->format(&h,4u,"EXT4TEST",0u)==IFS_FS_UNSUPPORTED);
    h.random_bytes=fail_entropy;
    CHECK(vol->format(&h,4u,"EXT4TEST",0u)==IFS_FS_IO_ERROR);
    CHECK(!m.writes && !m.flushes);
    h.random_bytes=entropy;
    if(argc==1) {
        m.fail_flush=2u;
        CHECK(vol->format(&h,4u,"EXT4TEST",0u)==IFS_FS_IO_ERROR);
        uint32_t rejected=0u;
        CHECK(core->probe(&ro,&rejected)!=IFS_FS_OK);
        m.fail_flush=0u;
    }
    CHECK(vol->format(&h,4u,"EXT4TEST",0u)==IFS_FS_OK);
    /* Read the actual superblock UUID and verify its version/variant.
     * A second explicit format of the disposable image must change it. */
    uint8_t uuid[16],second_uuid[16];
    CHECK(pread(m.fd,uuid,sizeof(uuid),1024u+104u)==(ssize_t)sizeof(uuid));
    CHECK((uuid[6]&0xf0u)==0x40u && (uuid[8]&0xc0u)==0x80u);
    if(argc==1) {
        CHECK(vol->format(&h,4u,"EXT4TEST",0u)==IFS_FS_OK);
        CHECK(pread(m.fd,second_uuid,sizeof(second_uuid),1024u+104u)==(ssize_t)sizeof(second_uuid));
        CHECK(memcmp(uuid,second_uuid,sizeof(uuid))!=0);
    }
    uint32_t v=0u;void *session=NULL;
    IfsFsVolumeInfoV2 info={.structure_bytes=sizeof(info)};
    char name[256];
    IfsFsEntryV2 entry={.structure_bytes=sizeof(entry),.name=name,.name_capacity=sizeof(name)};
    CHECK(core->probe(&ro,&v)==IFS_FS_OK && v==4u);
    CHECK(core->mount(&ro,&session,&info)==IFS_FS_OK && session);
    CHECK(info.variant==4u && info.block_bytes==4096u && info.total_bytes==m.bytes);
    CHECK(info.free_bytes>0u && info.free_bytes<info.total_bytes);
    /* Compare every mapped block against the actual bitmap on the
     * independently opened disposable image; capacity one forces paging. */
    const IfsFsAllocationOpsV2 *allocation=(const void*)ifs_fs_group_v2(api,IFS_FS_GROUP_ALLOCATION);
    CHECK(allocation && allocation->map);
    uint64_t cursor=0,unknown=0,free_bytes=0;
    const unsigned before=m.writes;
    while(1){
        IfsFsAllocationRangeV2 range;
        uint32_t n=99;
        uint64_t next=0;
        int status=allocation->map(session,cursor,&range,1u,&n);
        CHECK(ifs_fs_allocation_page_v2_valid(m.bytes,cursor,status,&range,1u,n,&next,&unknown));
        if(status==IFS_FS_END)break;
        CHECK(range.state==IFS_FS_SPACE_FREE || range.state==IFS_FS_SPACE_ALLOCATED ||
              range.state==IFS_FS_SPACE_RESERVED);
        CHECK(range.physical_offset%4096u==0 && range.length%4096u==0);
        uint64_t block=cursor/4096u;
        uint64_t group=block/32768u;
        uint8_t desc[32],bitmap[4096];
        CHECK(pread(m.fd,desc,sizeof(desc),(off_t)(4096u+group*32u))==(ssize_t)sizeof(desc));
        uint32_t bitmap_block=(uint32_t)desc[0]|((uint32_t)desc[1]<<8)|
                              ((uint32_t)desc[2]<<16)|((uint32_t)desc[3]<<24);
        CHECK(pread(m.fd,bitmap,sizeof(bitmap),(off_t)((uint64_t)bitmap_block*4096u))==(ssize_t)sizeof(bitmap));
        CHECK(next/4096u<=(group+1u)*32768u);
        for(;block<next/4096u;++block){
            uint32_t bit=(uint32_t)(block%32768u);
            CHECK(((bitmap[bit/8u]&(1u<<(bit%8u)))!=0)==(range.state!=IFS_FS_SPACE_FREE));
            if(!bit || block==bitmap_block || block==bitmap_block+1u)
                CHECK(range.state==IFS_FS_SPACE_RESERVED);
        }
        if(range.state==IFS_FS_SPACE_FREE)free_bytes+=range.length;
        cursor=next;
    }
    CHECK(!unknown && cursor==m.bytes && free_bytes==info.free_bytes && m.writes==before);
    IfsFsAllocationRangeV2 invalid;
    uint32_t invalid_n=99;
    CHECK(allocation->map(session,m.bytes+1u,&invalid,1u,&invalid_n)==IFS_FS_INVALID && !invalid_n);
    /* Corrupt an allocation bit without changing the free-block counter.
     * No classified page may escape; restore the original disposable data. */
    uint8_t original,changed;
    CHECK(pread(m.fd,&original,1,8192)==1);
    changed=original^1u;
    CHECK(pwrite(m.fd,&changed,1,8192)==1);
    invalid_n=99;
    int corruption=allocation->map(session,0,&invalid,1u,&invalid_n);
    CHECK(pwrite(m.fd,&original,1,8192)==1);
    CHECK(corruption==IFS_FS_CORRUPT && !invalid_n);
    /* Preserve the free count by swapping an occupied inode-table block
     * with a genuinely free block. The old mapper accepted this corruption
     * because its scalar count still matched the group descriptor. */
    uint8_t bitmap[4096],forged[4096];
    CHECK(pread(m.fd,bitmap,sizeof(bitmap),8192)==(ssize_t)sizeof(bitmap));
    memcpy(forged,bitmap,sizeof(forged));
    CHECK(forged[0]&(1u<<4));
    forged[0]&=(uint8_t)~(1u<<4);
    uint32_t spare=0u;
    for(uint32_t bit=5u;bit<32768u && bit<m.bytes/4096u;++bit)
        if(!(bitmap[bit/8u]&(1u<<(bit%8u)))){spare=bit;break;}
    CHECK(spare);
    forged[spare/8u]|=(uint8_t)(1u<<(spare%8u));
    CHECK(pwrite(m.fd,forged,sizeof(forged),8192)==(ssize_t)sizeof(forged));
    invalid_n=99u;
    corruption=allocation->map(session,0u,&invalid,1u,&invalid_n);
    CHECK(pwrite(m.fd,bitmap,sizeof(bitmap),8192)==(ssize_t)sizeof(bitmap));
    CHECK(corruption==IFS_FS_CORRUPT && !invalid_n);
    CHECK(allocation->map(session,0u,&invalid,1u,&invalid_n)==IFS_FS_OK && invalid_n==1u);
    CHECK(core->stat(session,"/",&entry)==IFS_FS_OK && entry.type==IFS_FS_ENTRY_DIRECTORY);
    CHECK(core->directory_entry(session,"/",0u,&entry)==IFS_FS_END);
    char label[32];uint32_t label_bytes=0u;
    CHECK(vol->label && vol->label(session,label,sizeof(label),&label_bytes)==IFS_FS_OK &&
          label_bytes==8u && !strcmp(label,"EXT4TEST"));
    CHECK(vol->format(&h,4u,"EXT4TEST",0u)==IFS_FS_BUSY);
    CHECK(core->unmount(session)==IFS_FS_OK);
    h.capabilities=IFS_FS_HOST_EXCLUSIVE;
    CHECK(core->mount(&h,&session,&info)!=IFS_FS_OK && !session);
    h.capabilities|=IFS_FS_HOST_DURABLE;
    CHECK(core->mount(&h,&session,&info)==IFS_FS_OK && session);
    const IfsFsDefragOpsV2 *defrag=(const void *)ifs_fs_group_v2(api,IFS_FS_GROUP_DEFRAG);
    CHECK(defrag && defrag->recover);
    uint64_t replayed=1;
    CHECK(defrag->recover(session,0,&replayed)==IFS_FS_OK&&!replayed);
    uint8_t values[4097],actual[4097];
    for(size_t i=0;i<sizeof(values);++i)values[i]=(uint8_t)(i*23u+5u);
    CHECK(core->create(session,"/Alpha",IFS_FS_ENTRY_FILE)==IFS_FS_OK);
    CHECK(core->create(session,"/Alpha",IFS_FS_ENTRY_FILE)==IFS_FS_EXISTS);
    CHECK(core->create(session,"/Beta",IFS_FS_ENTRY_FILE)==IFS_FS_OK);
    CHECK(core->write(session,"/Alpha",0,values,4096)==IFS_FS_OK);
    CHECK(core->write(session,"/Beta",0,values,511)==IFS_FS_OK);
    CHECK(core->create(session,"/Gamma",IFS_FS_ENTRY_FILE)==IFS_FS_OK);
    CHECK(core->write(session,"/Gamma",0,values+1,512)==IFS_FS_OK);
    CHECK(core->write(session,"/Alpha",4096,values+4096,1)==IFS_FS_OK);
    void *plan=NULL;
    uint64_t moved=0,errors=1;
    CHECK(defrag->plan(session,"/",0,&plan)==IFS_FS_OK);
    off_t mtime=4*4096+10*256+16;
    CHECK(pread(m.fd,&original,1,mtime)==1);
    changed=original^1u;
    CHECK(pwrite(m.fd,&changed,1,mtime)==1);
    CHECK(defrag->execute(session,plan,&moved)==IFS_FS_BUSY && !moved);
    CHECK(pwrite(m.fd,&original,1,mtime)==1);
    defrag->release_plan(session,plan);
    /* Fail immediately after a complete relocation record becomes
     * durable. An unrelated log target must be rejected without writes. */
    if(getenv("IFS_TEST_JBD2")){
        CHECK(defrag->plan(session,"/",0,&plan)==IFS_FS_OK);
        m.fail_flush=m.flushes+3u;
        CHECK(defrag->execute(session,plan,&moved)==IFS_FS_IO_ERROR);
        defrag->release_plan(session,plan);
        CHECK(core->unmount(session)==IFS_FS_IO_ERROR);
        if(getenv("IFS_TEST_FOREIGN_REPLAY")){result=0;goto done;}
        off_t tag=71*4096+15;
        CHECK(pread(m.fd,&original,1,tag)==1);
        changed=original^1u;
        CHECK(pwrite(m.fd,&changed,1,tag)==1);
        unsigned before=m.writes;
        CHECK(core->mount(&h,&session,&info)!=IFS_FS_OK && !session && before==m.writes);
        CHECK(pwrite(m.fd,&original,1,tag)==1);
        CHECK(core->mount(&h,&session,&info)==IFS_FS_OK);
        CHECK(defrag->recover(session,0,&replayed)==IFS_FS_OK && replayed==1);
        CHECK(defrag->recover(session,0,&replayed)==IFS_FS_OK && !replayed);
        CHECK(core->read(session,"/Alpha",0,actual,sizeof(actual))==IFS_FS_OK);
        CHECK(!memcmp(actual,values,sizeof(values)));
    }
    for(unsigned pass=0;pass<3u;++pass){
        CHECK(defrag->plan(session,"/",pass?10u:0u,&plan)==IFS_FS_OK && plan);
        CHECK(core->write(session,"/Alpha",9,values,1)==IFS_FS_BUSY);
        CHECK(defrag->execute(session,plan,&moved)==IFS_FS_OK);
        CHECK(!pass?moved==(getenv("IFS_TEST_JBD2")?0:sizeof(values)):pass==1?moved>0u:moved==0u);
        CHECK(defrag->verify(session,plan)==IFS_FS_OK);
        defrag->release_plan(session,plan);
        CHECK(defrag->execute(session,plan,&moved)==IFS_FS_INVALID);
    }
    CHECK(vol->check(session,0,&errors)==IFS_FS_OK && !errors);
    CHECK(core->unmount(session)==IFS_FS_OK);
    CHECK(core->mount(&ro,&session,&info)==IFS_FS_OK);
    CHECK(core->create(session,"/Gamma",IFS_FS_ENTRY_FILE)==IFS_FS_ACCESS);
    CHECK(core->read(session,"/Alpha",0,actual,sizeof(actual))==IFS_FS_OK);
    CHECK(!memcmp(values,actual,sizeof(values)));
    CHECK(core->read(session,"/Beta",0,actual,511)==IFS_FS_OK && !memcmp(values,actual,511));
    CHECK(core->unmount(session)==IFS_FS_OK);
    if(getenv("IFS_TEST_INTERRUPT")) {
        CHECK(core->mount(&h,&session,&info)==IFS_FS_OK);
        /* Stop on the dirty-marker barrier. Neither further mutation nor
         * another writable mount may proceed on this disposable image. */
        m.fail_flush=m.flushes+2u;
        CHECK(core->create(session,"/Interrupted",IFS_FS_ENTRY_FILE)==IFS_FS_IO_ERROR);
        unsigned frozen=m.writes;
        CHECK(core->write(session,"/Beta",0,values,1)==IFS_FS_IO_ERROR);
        CHECK(core->unmount(session)==IFS_FS_IO_ERROR);
        CHECK(core->mount(&h,&session,&info)!=IFS_FS_OK && !session);
        CHECK(frozen==m.writes);
        puts("EXT4 failed metadata barrier and write refusal PASS");
    }
    puts("EXT4 Common V2 native format, probe, root and mount PASS");
    result=0;
done:
    close(m.fd);
    if(result && argc==4)unlink(argv[1]);
    return result;
}
