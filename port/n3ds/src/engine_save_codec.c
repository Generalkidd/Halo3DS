/* New3DS integration additions by Kevin Boggs.
 * Independently compressed, immutable blocks shared by consecutive snapshots.
 * See vendor/lz4/LICENSE (unmodified upstream codec). The disk format is unchanged. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "engine_parallel.h"
#define LZ4_HEAPMODE 1
#include "../vendor/lz4/lz4.c"
enum { SAVE_BLOCK=32768, SAVE_LIMIT=0x345000, SAVE_BLOCKS=(SAVE_LIMIT+SAVE_BLOCK-1)/SAVE_BLOCK };
struct save_block { unsigned int refs,packed,checksum; unsigned char raw; unsigned char data[]; };
struct save_snapshot {
    unsigned int refs,bytes,packed,checksum;
    struct save_block *blocks[SAVE_BLOCKS];
};
unsigned int n3ds_save_memory_crc(const void *,unsigned int,const void *,unsigned int);
int n3ds_input_platform_original_model(void);
void n3ds_save_snapshot_release(const void *);

/* Kevin Boggs: snapshot_checksum */
static unsigned int snapshot_checksum(const struct save_snapshot *s)
{
    unsigned int metadata[2+SAVE_BLOCKS*2]={s->bytes,s->packed};
    for(unsigned int i=0;i<(s->bytes+SAVE_BLOCK-1)/SAVE_BLOCK;++i) {
        metadata[2+i*2]=s->blocks[i]->packed;
        metadata[3+i*2]=s->blocks[i]->checksum;
    }
    return n3ds_save_memory_crc(metadata,sizeof(metadata),NULL,0);
}
/* Kevin Boggs: n3ds_save_snapshot_validate */
int n3ds_save_snapshot_validate(const void *snapshot)
{
    const struct save_snapshot *s=snapshot;
    if(!s || !s->bytes || s->bytes>SAVE_LIMIT || s->packed>SAVE_LIMIT+4096)return 0;
    unsigned int total=0;
    for(unsigned int i=0;i<(s->bytes+SAVE_BLOCK-1)/SAVE_BLOCK;++i) {
        const struct save_block *b=s->blocks[i];
        unsigned int max_packed=b&&b->raw?SAVE_BLOCK:(unsigned int)LZ4_compressBound(SAVE_BLOCK);
        if(!b || !b->packed || b->packed>max_packed ||
           b->checksum!=n3ds_save_memory_crc(b->data,b->packed,NULL,0))return 0;
        total+=b->packed;
    }
    return total==s->packed && s->checksum==snapshot_checksum(s);
}
unsigned int n3ds_save_pack_bound(void){return LZ4_compressBound(SAVE_BLOCK);}
unsigned int n3ds_save_pack(const void *src,unsigned int bytes,void *dst,unsigned int capacity)
{return bytes<=SAVE_BLOCK?LZ4_compress_default(src,dst,bytes,capacity):0;}
int n3ds_save_unpack(const void *src,unsigned int bytes,void *dst,unsigned int size)
{return bytes && bytes<=LZ4_compressBound(SAVE_BLOCK) && size<=SAVE_BLOCK && LZ4_decompress_safe(src,dst,bytes,size)==(int)size;}
/* Kevin Boggs: n3ds_save_snapshot_read */
int n3ds_save_snapshot_read(const void *snapshot,unsigned int offset,void *out,unsigned int bytes)
{
    const struct save_snapshot *s=snapshot;
    if(!s || offset%SAVE_BLOCK || offset>=s->bytes || bytes!=(s->bytes-offset>SAVE_BLOCK?SAVE_BLOCK:s->bytes-offset))return 0;
    const struct save_block *b=s->blocks[offset/SAVE_BLOCK];
    if(!b) return 0;
    if(b->raw) {
        if(b->packed!=bytes) return 0;
        memcpy(out,b->data,bytes);
        return 1;
    }
    return n3ds_save_unpack(b->data,b->packed,out,bytes);
}
/* Kevin Boggs: snapshot_zero_block */
static int snapshot_zero_block(const unsigned char *source,unsigned int bytes)
{
    /* The arena and block offsets are aligned, but retain a portable fallback
     * for callers supplying another buffer. Word loads avoid bytewise scans. */
    while(bytes && ((uintptr_t)source&3u)){if(*source++)return 0;--bytes;}
    while(bytes>=16) {
        const uint32_t *words=(const uint32_t *)(const void *)source;
        if(words[0]|words[1]|words[2]|words[3])return 0;
        source+=16;bytes-=16;
    }
    while(bytes--){if(*source++)return 0;}
    return 1;
}
struct snapshot_compress_context {
    const unsigned char *input;
    unsigned int bytes;
    int accel,use_raw;
    const struct save_snapshot *old;
    LZ4_stream_t *codecs[2];
    unsigned char *scratch[2];
    unsigned int indices[SAVE_BLOCKS];
    struct save_block *blocks[SAVE_BLOCKS];
    unsigned char reused[SAVE_BLOCKS];
};
/* Kevin Boggs: snapshot_compress_range */
static int snapshot_compress_range(void *context,unsigned int begin,unsigned int end)
{
    struct snapshot_compress_context *ctx=context;
    unsigned int wid=begin?1u:0u;
    LZ4_stream_t *codec=ctx->codecs[wid];
    unsigned char *packed=ctx->scratch[wid];
    unsigned int bound=(unsigned int)LZ4_compressBound(SAVE_BLOCK);
    for(unsigned int k=begin;k<end;++k) {
        unsigned int i=ctx->indices[k];
        unsigned int offset=i*SAVE_BLOCK;
        unsigned int n=ctx->bytes-offset;if(n>SAVE_BLOCK)n=SAVE_BLOCK;
        const unsigned char *src=ctx->input+offset;
        if(ctx->use_raw) {
            unsigned int crc=n3ds_save_memory_crc(src,n,NULL,0);
            struct save_block *b=ctx->old?ctx->old->blocks[i]:NULL;
            if(b && b->raw && b->packed==n && b->checksum==crc && !memcmp(b->data,src,n)) {
                ctx->blocks[k]=b;ctx->reused[k]=1;
            } else {
                b=malloc(sizeof(*b)+n);if(!b) return 0;
                b->refs=1;b->packed=n;b->raw=1;memcpy(b->data,src,n);b->checksum=crc;
                ctx->blocks[k]=b;ctx->reused[k]=0;
            }
            continue;
        }
        unsigned int count=(unsigned int)LZ4_compress_fast_extState_fastReset(
            codec,(const char *)src,(char *)packed,(int)n,(int)bound,ctx->accel);
        if(!count) return 0;
        unsigned int crc=n3ds_save_memory_crc(packed,count,NULL,0);
        struct save_block *b=ctx->old?ctx->old->blocks[i]:NULL;
        if(b && !b->raw && b->packed==count && b->checksum==crc && !memcmp(b->data,packed,count)) {
            ctx->blocks[k]=b;ctx->reused[k]=1;
        } else {
            b=malloc(sizeof(*b)+count);if(!b) return 0;
            b->refs=1;b->packed=count;b->raw=0;memcpy(b->data,packed,count);b->checksum=crc;
            ctx->blocks[k]=b;ctx->reused[k]=0;
        }
    }
    return 1;
}
/* Kevin Boggs: n3ds_save_snapshot_create_reusing */
void *n3ds_save_snapshot_create_reusing(const void *input,unsigned int bytes,const void *previous)
{
    if(!input || !bytes || bytes>SAVE_LIMIT)return NULL;
    const struct save_snapshot *old=previous;
    if(old && old->bytes!=bytes)old=NULL;
    struct save_snapshot *s=calloc(1,sizeof(*s));
    int original=n3ds_input_platform_original_model();
    unsigned int bound=(unsigned int)LZ4_compressBound(SAVE_BLOCK);
    struct snapshot_compress_context *ctx=calloc(1,sizeof(*ctx));
    if(!s || !ctx) {free(s);free(ctx);return NULL;}
    ctx->input=(const unsigned char *)input;ctx->bytes=bytes;ctx->old=old;
    ctx->accel=1;
    ctx->use_raw=!original;
    if(!ctx->use_raw) {
        ctx->codecs[0]=malloc(sizeof(*ctx->codecs[0]));
        ctx->scratch[0]=malloc(bound);
        if(!ctx->codecs[0] || !ctx->scratch[0] || !LZ4_initStream(ctx->codecs[0],sizeof(*ctx->codecs[0]))) {
            free(ctx->codecs[0]);free(ctx->scratch[0]);free(ctx);free(s);return NULL;
        }
    }
    unsigned int limit=original?1536*1024:SAVE_LIMIT+4096;
    unsigned int block_count=(bytes+SAVE_BLOCK-1)/SAVE_BLOCK;
    unsigned char is_zero[SAVE_BLOCKS]={0};
    unsigned int first_zero=SAVE_BLOCKS,nz_count=0;
    for(unsigned int i=0;i<block_count;++i) {
        unsigned int offset=i*SAVE_BLOCK;
        unsigned int n=bytes-offset;if(n>SAVE_BLOCK)n=SAVE_BLOCK;
        if(n==SAVE_BLOCK && snapshot_zero_block(ctx->input+offset,n)) {
            is_zero[i]=1;
            if(first_zero==SAVE_BLOCKS) {first_zero=i;ctx->indices[nz_count++]=i;}
        } else {
            ctx->indices[nz_count++]=i;
        }
    }
    int ok=1;
    if(nz_count) {
        if(!original && nz_count>=4) ok=n3ds_parallel_range(snapshot_compress_range,ctx,nz_count,4,0);
        else ok=snapshot_compress_range(ctx,0,nz_count);
    }
    s->refs=1;s->bytes=bytes;
    if(!ok) {
        for(unsigned int k=0;k<nz_count;++k) if(ctx->blocks[k] && !ctx->reused[k]) free(ctx->blocks[k]);
        goto fail;
    }
    for(unsigned int k=0;k<nz_count;++k) {
        unsigned int i=ctx->indices[k];
        if(ctx->reused[k]) ++ctx->blocks[k]->refs;
        s->blocks[i]=ctx->blocks[k];
    }
    struct save_block *zero_block=first_zero<SAVE_BLOCKS?s->blocks[first_zero]:NULL;
    for(unsigned int i=0;i<block_count;++i) {
        if(is_zero[i] && !s->blocks[i]) {
            s->blocks[i]=zero_block;++zero_block->refs;
        }
        s->packed+=s->blocks[i]->packed;
        if(s->packed>limit) goto fail;
    }
    s->checksum=snapshot_checksum(s);
    free(ctx->codecs[0]);free(ctx->codecs[1]);free(ctx->scratch[0]);free(ctx->scratch[1]);free(ctx);
    return s;
fail:
    free(ctx->codecs[0]);free(ctx->codecs[1]);free(ctx->scratch[0]);free(ctx->scratch[1]);free(ctx);
    n3ds_save_snapshot_release(s);return NULL;
}
void *n3ds_save_snapshot_create(const void *input,unsigned int bytes)
{return n3ds_save_snapshot_create_reusing(input,bytes,NULL);}
void n3ds_save_snapshot_retain(const void *snapshot){if(snapshot)++((struct save_snapshot *)snapshot)->refs;}
/* Kevin Boggs: n3ds_save_snapshot_release */
void n3ds_save_snapshot_release(const void *snapshot)
{
    struct save_snapshot *s=(void *)snapshot;
    /* Snapshot/block reference counts are owned by the main thread; workers
     * only read their retained immutable snapshot, and are joined before release. */
    if(s && !--s->refs) {
        for(unsigned int i=0;i<SAVE_BLOCKS;++i)if(s->blocks[i] && !--s->blocks[i]->refs)free(s->blocks[i]);
        free(s);
    }
}
unsigned int n3ds_save_snapshot_size(const void *snapshot)
{const struct save_snapshot *s=snapshot;return s?s->packed+sizeof(*s)+((s->bytes+SAVE_BLOCK-1)/SAVE_BLOCK)*sizeof(struct save_block):0;}
int n3ds_save_snapshot_matches(const void *snapshot,const void *input)
{
    const struct save_snapshot *s=snapshot;unsigned char *block=malloc(SAVE_BLOCK);int ok=s && block;
    if(ok)for(unsigned int offset=0;offset<s->bytes;offset+=SAVE_BLOCK){unsigned int n=s->bytes-offset;if(n>SAVE_BLOCK)n=SAVE_BLOCK;
        if(!n3ds_save_snapshot_read(s,offset,block,n) || memcmp(block,(const unsigned char *)input+offset,n)){ok=0;break;}}
    free(block);return ok;
}
/* Kevin Boggs: n3ds_save_codec_tests */
int n3ds_save_codec_tests(void)
{
    unsigned int bytes=SAVE_BLOCK*2+113;
    unsigned char *source=malloc(bytes),*output=malloc(SAVE_BLOCK);
    if(!source || !output){free(source);free(output);return 0;}
    unsigned int seed=123;for(unsigned int i=0;i<bytes;++i){seed=seed*1664525u+1013904223u;source[i]=(i%7)?0:seed>>24;}
    struct save_snapshot *s=n3ds_save_snapshot_create(source,bytes);
    int ok=s && n3ds_save_snapshot_validate(s) && n3ds_save_snapshot_matches(s,source);
    struct save_snapshot *next=NULL;
    if(ok){source[SAVE_BLOCK+900]^=1;next=n3ds_save_snapshot_create_reusing(source,bytes,s);
        ok=next && n3ds_save_snapshot_validate(next) && n3ds_save_snapshot_matches(next,source) &&
           next->blocks[0]==s->blocks[0] && next->blocks[1]!=s->blocks[1] && next->blocks[2]==s->blocks[2] &&
           !n3ds_save_snapshot_matches(s,source);}
    if(ok){n3ds_save_snapshot_retain(s);n3ds_save_snapshot_release(s);
        ok=n3ds_save_snapshot_read(next,SAVE_BLOCK,output,SAVE_BLOCK) && !memcmp(output,source+SAVE_BLOCK,SAVE_BLOCK) && !n3ds_save_snapshot_read(s,1,output,10);}
    n3ds_save_snapshot_release(s);
    if(ok){ok=n3ds_save_snapshot_validate(next) && n3ds_save_snapshot_matches(next,source);
        next->blocks[0]->data[0]^=1;ok=ok && !n3ds_save_snapshot_validate(next);next->blocks[0]->data[0]^=1;
        ok=ok && n3ds_save_snapshot_validate(next);}
    n3ds_save_snapshot_release(next);free(source);free(output);return ok;
}
