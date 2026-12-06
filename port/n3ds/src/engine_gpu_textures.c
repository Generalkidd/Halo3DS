/* New3DS integration additions by Kevin Boggs. */
#include "engine_render_commands.h"
/* Native PICA resource allocation. These handles are C3D_Tex, never D3D objects. */
#include <3ds.h>
#include <citro3d.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "engine_textures.h"

enum { PLASMA_TEXTURE_SLOTS=16, PLASMA_TEXTURE_BYTES=128*1024 };
static struct {void *owner,*resource;unsigned int identity,bytes;} plasma_textures[PLASMA_TEXTURE_SLOTS];
static unsigned int plasma_texture_bytes;
static unsigned int vram_texture_bytes,vram_texture_count;
enum { PENDING_VRAM_MAX=16 };
static struct { void *staging; void *dst; unsigned int total; } pending_vram[PENDING_VRAM_MAX];
static void *retired_vram[PENDING_VRAM_MAX];
static unsigned int pending_vram_count,retired_vram_count;
/* Kevin Boggs: n3ds_gpu_textures_flush_vram_uploads */
void n3ds_gpu_textures_flush_vram_uploads(void)
{
    for(unsigned int i=0;i<retired_vram_count;++i) linearFree(retired_vram[i]);
    retired_vram_count=0;
    for(unsigned int i=0;i<pending_vram_count;++i) {
        C3D_SyncTextureCopy((u32 *)pending_vram[i].staging,0,(u32 *)pending_vram[i].dst,0,pending_vram[i].total,8);
        retired_vram[retired_vram_count++]=pending_vram[i].staging;
    }
    pending_vram_count=0;
}
/* Kevin Boggs: texture_vram_drain_sync */
static void texture_vram_drain_sync(void)
{
    for(unsigned int i=0;i<pending_vram_count;++i) {
        C3D_SyncTextureCopy((u32 *)pending_vram[i].staging,0,(u32 *)pending_vram[i].dst,0,pending_vram[i].total,8);
        linearFree(pending_vram[i].staging);
    }
    pending_vram_count=0;
    for(unsigned int i=0;i<retired_vram_count;++i) linearFree(retired_vram[i]);
    retired_vram_count=0;
}
/* Kevin Boggs: texture_addr_vram */
static inline int texture_addr_vram(const void *p)
{
    uintptr_t a=(uintptr_t)p;
    return a>=0x1F000000u && a<0x1F600000u;
}
/* Kevin Boggs: n3ds_gpu_texture_in_vram */
int n3ds_gpu_texture_in_vram(void *resource)
{
    C3D_Tex *tex=resource;
    return tex && C3D_TexGetType(tex)==GPU_TEX_2D && texture_addr_vram(tex->data);
}
/* Original-model RGBA4 font atlases need fresh immutable versions while a
 * frame is queued. Reserve four 32 KiB images at first font creation, before
 * world allocations fragment linear memory. Larger bursts retain malloc/
 * linear fallback; leased images are never overwritten or reclaimed early. */
enum { FONT_TEXTURE_SLOTS=4 };
static C3D_Tex font_textures[FONT_TEXTURE_SLOTS];
static unsigned char font_leased[FONT_TEXTURE_SLOTS];
static unsigned int font_texture_count,font_pool_initialized;
unsigned int n3ds_gpu_texture_variant_bytes(void) {return plasma_texture_bytes;}
unsigned int n3ds_gpu_texture_memory_free(void) {return (unsigned int)linearSpaceFree();}
static C3D_Tex neutral;
static int initialized;
static void *bound[3];
/* Citro3D retains descriptor pointers until draw submission. Own a stable copy
 * rather than retaining stack-local sampler overrides used by effect paths. */
static C3D_Tex bound_sampler[3];
static C3D_TexCube bound_cube[3];
static unsigned int bound_identity[3];
static int bound_valid[3];
static unsigned int bind_requests,bind_updates;
#ifdef HALO_N3DS_RENDER_COMMANDS
static struct {void *owner;C3D_Tex sampler;C3D_TexCube cube;int valid;} prepared_binding[3];
/* Kevin Boggs: texture_prepare_owner */
static void texture_prepare_owner(unsigned int stage,void *resource)
{
    if(n3ds_render_commands_replaying())return;
    C3D_Tex sampler=*(const C3D_Tex *)(resource?resource:&neutral);
    prepared_binding[stage].owner=resource;prepared_binding[stage].sampler=sampler;
    int type=C3D_TexGetType(&sampler);
    if(type==GPU_TEX_CUBE_MAP || type==GPU_TEX_SHADOW_CUBE) {
        if(!sampler.cube){prepared_binding[stage].valid=0;return;}
        prepared_binding[stage].cube=*sampler.cube;
        prepared_binding[stage].sampler.cube=&prepared_binding[stage].cube;
    }
    prepared_binding[stage].valid=1;
}
#endif
/* Derivative identities must not displace the256 ordinary map identities.
 * Keep256 hash buckets; the16 extra records cost192 bytes on ARM32. */
enum { IMMUTABLE_BUCKETS=1024, IMMUTABLE_SLOTS=768+PLASMA_TEXTURE_SLOTS };
static struct {void *resource;unsigned int id;unsigned short next;} immutable[IMMUTABLE_SLOTS];
/* Index+1 chains keep lookups bounded without tombstones after map churn. */
static unsigned short immutable_bucket[IMMUTABLE_BUCKETS];
static unsigned int next_identity;
static unsigned int identity_bucket(void *resource)
{
    uintptr_t key=(uintptr_t)resource;
    key>>=3;key^=key>>8;key^=key>>16;
    return key&(IMMUTABLE_BUCKETS-1);
}
unsigned int n3ds_gpu_texture_content_id(void *resource)
{
    if(!resource) return 0;
    for(unsigned int link=immutable_bucket[identity_bucket(resource)];link;link=immutable[link-1].next)
        if(immutable[link-1].resource==resource) return immutable[link-1].id;
    return 0;
}
unsigned int n3ds_gpu_texture_publish_immutable(void *resource)
{
    N3DS_RENDER_FENCE(N3DS_RENDER_FENCE_TEXTURE);
    C3D_Tex *texture=resource;
    if(!initialized || !texture || !texture->data) return 0;
    unsigned int id=n3ds_gpu_texture_content_id(resource);if(id) return id;
    /* Exhaustion falls back to exact content checks; never recycle an ID. */
    if(next_identity==~0u) return 0;
    for(unsigned int i=0;i<IMMUTABLE_SLOTS;++i) if(!immutable[i].resource) {
        unsigned int bucket=identity_bucket(resource);
        immutable[i].resource=resource;immutable[i].id=++next_identity;
        immutable[i].next=immutable_bucket[bucket];immutable_bucket[bucket]=i+1;
        for(unsigned int stage=0;stage<3;++stage) if(bound[stage]==resource) bound_valid[stage]=0;
        return next_identity;
    }
    return 0;
}
static void forget_identity(void *resource)
{
    if(!resource) return;
    unsigned short *link=immutable_bucket+identity_bucket(resource);
    while(*link) {
        unsigned int i=*link-1;
        if(immutable[i].resource==resource) {
            *link=immutable[i].next;memset(&immutable[i],0,sizeof(immutable[i]));return;
        }
        link=&immutable[i].next;
    }
}
int n3ds_gpu_texture_identity_tests(void)
{
    static C3D_Tex fake[IMMUTABLE_SLOTS+1];
    static unsigned int ids[IMMUTABLE_SLOTS];
    unsigned int pixel=0;
    if(!initialized) return 0;
    for(unsigned int i=0;i<IMMUTABLE_SLOTS;++i) if(immutable[i].resource) return 0;
    memset(fake,0,sizeof(fake));
    for(unsigned int i=0;i<=IMMUTABLE_SLOTS;++i) fake[i].data=&pixel;
    if(n3ds_gpu_texture_content_id(fake) || n3ds_gpu_texture_publish_immutable(NULL)) return 0;
    for(unsigned int i=0;i<IMMUTABLE_SLOTS;++i) {
        ids[i]=n3ds_gpu_texture_publish_immutable(fake+i);
        if(!ids[i] || n3ds_gpu_texture_content_id(fake+i)!=ids[i] || n3ds_gpu_texture_publish_immutable(fake+i)!=ids[i]) return 0;
        if(i && ids[i]<=ids[i-1]) return 0;
    }
    if(n3ds_gpu_texture_publish_immutable(fake+IMMUTABLE_SLOTS)) return 0;
    forget_identity(fake+17);
    if(n3ds_gpu_texture_content_id(fake+17)) return 0;
    unsigned int replacement=n3ds_gpu_texture_publish_immutable(fake+17);
    if(replacement<=ids[IMMUTABLE_SLOTS-1]) return 0;
    /* Delete/reinsert in a permuted order, checking every surviving chain.
     * This catches unlinking a bucket head or interior node incorrectly. */
    for(unsigned int pass=0;pass<2;++pass) for(unsigned int j=0;j<IMMUTABLE_SLOTS;++j) {
        unsigned int i=(j*73)%IMMUTABLE_SLOTS;
        forget_identity(fake+i);
        if(n3ds_gpu_texture_content_id(fake+i)) return 0;
        for(unsigned int k=0;k<IMMUTABLE_SLOTS;++k) if(k!=i && !n3ds_gpu_texture_content_id(fake+k)) return 0;
        if(!n3ds_gpu_texture_publish_immutable(fake+i)) return 0;
    }
    for(unsigned int i=0;i<IMMUTABLE_SLOTS;++i) forget_identity(fake+i);
    for(unsigned int i=0;i<IMMUTABLE_SLOTS;++i) if(n3ds_gpu_texture_content_id(fake+i)) return 0;
    for(unsigned int i=0;i<IMMUTABLE_BUCKETS;++i) if(immutable_bucket[i]) return 0;
    return 1;
}

int n3ds_gpu_textures_initialize(void)
{
    N3DS_RENDER_FENCE(N3DS_RENDER_FENCE_TEXTURE);
    if (initialized || !C3D_TexInit(&neutral, 8, 8, GPU_RGBA8)) return 0;
    memset(neutral.data, 255, 8*8*4);
    C3D_TexFlush(&neutral);
    initialized = 1;
    memset(bound_valid,0,sizeof(bound_valid));
    for (unsigned int stage = 0; stage < 3; ++stage) n3ds_gpu_texture_bind(stage,NULL);
    return 1;
}
static inline __attribute__((always_inline)) int bind_descriptor(unsigned int stage,void *resource,C3D_Tex sampler)
{
    if (!initialized || stage >= 3) return 0;
    int cube=C3D_TexGetType(&sampler)==GPU_TEX_CUBE_MAP || C3D_TexGetType(&sampler)==GPU_TEX_SHADOW_CUBE;
    if(stage && C3D_TexGetType(&sampler)!=GPU_TEX_2D) return 0;
    ++bind_requests;
    unsigned int identity=bound_valid[stage] && resource==bound[stage] ?
        bound_identity[stage] : n3ds_gpu_texture_content_id(resource);
    int changed=!bound_valid[stage];
    if(cube) {
        if(!sampler.cube) return 0;
        changed=changed || memcmp(&bound_cube[stage],sampler.cube,sizeof(C3D_TexCube));
        bound_cube[stage]=*sampler.cube;sampler.cube=&bound_cube[stage];
    }
    changed=changed || memcmp(&bound_sampler[stage],&sampler,sizeof(sampler));
    /* Mutable pixel contents require a real bind even with unchanged sampler
     * bits. A newly published allocation also invalidates address reuse. */
    if(changed || (resource && !identity) || identity!=bound_identity[stage]) {
        bound_sampler[stage]=sampler;bound_valid[stage]=1;bound_identity[stage]=identity;
        C3D_TexBind(stage,&bound_sampler[stage]);++bind_updates;
    }
    bound[stage] = resource;
#ifdef HALO_N3DS_RENDER_COMMANDS
    texture_prepare_owner(stage,resource);
#endif
    return 1;
}
#ifdef HALO_N3DS_RENDER_COMMANDS
struct native_sampler_command {unsigned int stage;void *resource;C3D_Tex sampler;C3D_TexCube cube;};
/* Kevin Boggs: sampler_command_execute */
static int sampler_command_execute(const void *payload)
{
    const struct native_sampler_command *p=payload;
    return bind_descriptor(p->stage,p->resource,p->sampler);
}
#endif
/* Kevin Boggs: sampler_command_bind */
static int sampler_command_bind(unsigned int stage,void *resource,C3D_Tex sampler)
{
#ifdef HALO_N3DS_RENDER_COMMANDS
    int type=C3D_TexGetType(&sampler),cube=type==GPU_TEX_CUBE_MAP || type==GPU_TEX_SHADOW_CUBE;
    if(stage>=3 || (stage && type!=GPU_TEX_2D) || (cube && !sampler.cube))return 0;
    if(n3ds_render_commands_recording()) {
        struct native_sampler_command *p=n3ds_render_command_allocate(sampler_command_execute,sizeof(*p));
        if(p) {
            p->stage=stage;p->resource=resource;p->sampler=sampler;
            if(cube){p->cube=*sampler.cube;p->sampler.cube=&p->cube;}
            return 1;
        }
    }
    N3DS_RENDER_FENCE(N3DS_RENDER_FENCE_TEXTURE);
#endif
    return bind_descriptor(stage,resource,sampler);
}
/* Kevin Boggs: n3ds_gpu_texture_bind_snapshot */
int n3ds_gpu_texture_bind_snapshot(unsigned int stage,void *owner,const void *descriptor)
{
    N3DS_RENDER_FENCE(N3DS_RENDER_FENCE_TEXTURE);
    if(!descriptor)return 0;
    return bind_descriptor(stage,owner,*(const C3D_Tex *)descriptor);
}
int n3ds_gpu_texture_bind(unsigned int stage,void *resource)
{
    N3DS_RENDER_FENCE(N3DS_RENDER_FENCE_TEXTURE);
    if(!initialized || stage>=3) return 0;
    return bind_descriptor(stage,resource,*(C3D_Tex *)(resource?resource:&neutral));
}
int n3ds_gpu_texture_bind_sampler(unsigned int stage,void *resource,unsigned int flags)
{
    N3DS_RENDER_FENCE(N3DS_RENDER_FENCE_TEXTURE);
    if(!initialized || stage>=3 || (flags&~31u)) return 0;
    C3D_Tex sampler=*(C3D_Tex *)(resource?resource:&neutral);
    if(flags&NATIVE_SAMPLER_PROJECTIVE) {
        if(stage || C3D_TexGetType(&sampler)!=GPU_TEX_2D) return 0;
        sampler.param=(sampler.param&~(7u<<28))|(GPU_TEX_PROJECTION<<28);
    }
    C3D_TexSetFilter(&sampler,flags&NATIVE_SAMPLER_MAG_POINT?GPU_NEAREST:GPU_LINEAR,
        flags&NATIVE_SAMPLER_MIN_POINT?GPU_NEAREST:GPU_LINEAR);
    C3D_TexSetWrap(&sampler,flags&NATIVE_SAMPLER_CLAMP_U?GPU_CLAMP_TO_EDGE:GPU_REPEAT,
        flags&NATIVE_SAMPLER_CLAMP_V?GPU_CLAMP_TO_EDGE:GPU_REPEAT);
    return bind_descriptor(stage,resource,sampler);
}
/* Kevin Boggs: n3ds_gpu_texture_prepare_bind */
int n3ds_gpu_texture_prepare_bind(unsigned int stage,void *resource,unsigned int flags)
{
    if(!initialized || stage>=3 || (flags!=~0u && (flags&~31u)))return 0;
    C3D_Tex sampler=*(C3D_Tex *)(resource?resource:&neutral);
    if(flags!=~0u) {
        if(flags&NATIVE_SAMPLER_PROJECTIVE) {
            if(stage || C3D_TexGetType(&sampler)!=GPU_TEX_2D)return 0;
            sampler.param=(sampler.param&~(7u<<28))|(GPU_TEX_PROJECTION<<28);
        }
        C3D_TexSetFilter(&sampler,flags&NATIVE_SAMPLER_MAG_POINT?GPU_NEAREST:GPU_LINEAR,
            flags&NATIVE_SAMPLER_MIN_POINT?GPU_NEAREST:GPU_LINEAR);
        C3D_TexSetWrap(&sampler,flags&NATIVE_SAMPLER_CLAMP_U?GPU_CLAMP_TO_EDGE:GPU_REPEAT,
            flags&NATIVE_SAMPLER_CLAMP_V?GPU_CLAMP_TO_EDGE:GPU_REPEAT);
    }
    int result=sampler_command_bind(stage,resource,sampler);
#ifdef HALO_N3DS_RENDER_COMMANDS
    if(result)texture_prepare_owner(stage,resource);
#endif
    return result;
}
/* Kevin Boggs: n3ds_gpu_texture_capture_bound */
int n3ds_gpu_texture_capture_bound(unsigned int stage,void **owner,void *descriptor,void *cube)
{
    if(!initialized || stage>=3 || !owner || !descriptor || !cube)return 0;
    C3D_Tex *sampler=descriptor;
#ifdef HALO_N3DS_RENDER_COMMANDS
    if(n3ds_render_commands_replaying())return 0;
    if(!prepared_binding[stage].valid) {
        N3DS_RENDER_FENCE(N3DS_RENDER_FENCE_TEXTURE);
        texture_prepare_owner(stage,bound[stage]);
    }
    *owner=prepared_binding[stage].owner;*sampler=prepared_binding[stage].sampler;
#else
    *owner=n3ds_gpu_texture_bound(stage);*sampler=*(const C3D_Tex *)(*owner?*owner:&neutral);
#endif
    int type=C3D_TexGetType(sampler);
    if(type==GPU_TEX_CUBE_MAP || type==GPU_TEX_SHADOW_CUBE) {
        if(!sampler->cube)return 0;
        *(C3D_TexCube *)cube=*sampler->cube;sampler->cube=cube;
    }
    return 1;
}
/* Kevin Boggs: n3ds_gpu_texture_prepared_tests */
int n3ds_gpu_texture_prepared_tests(void)
{
#ifdef HALO_N3DS_RENDER_COMMANDS
    if(n3ds_render_commands_recording())return 0;
    unsigned int pixels[6*64];for(unsigned int i=0;i<6*64;++i)pixels[i]=0x123456ffu;
    void *owners[2]={n3ds_gpu_texture_create(pixels,8,8),n3ds_gpu_texture_create_cube((const void *)pixels,8)};
    int active=0,ok=0;
    if(!owners[0] || !owners[1])goto done;
    for(unsigned int kind=0;kind<2;++kind) {
        C3D_Tex source=*(C3D_Tex *)owners[kind],expected=source;
        C3D_TexCube faces,expected_faces;
        if(kind){faces=*source.cube;expected_faces=faces;source.cube=&faces;}
        n3ds_render_commands_begin(700+kind);active=1;
        for(unsigned int i=0;i<8;++i)if(!n3ds_gpu_texture_prepare_bind(0,&source,~0u))goto done;
        /* Destroy descriptor inputs, retaining only the image allocation. */
        memset(&source,0,sizeof(source));if(kind)memset(&faces,0,sizeof(faces));
        C3D_Tex captured;C3D_TexCube captured_faces;void *captured_owner=NULL;
        if(!n3ds_gpu_texture_capture_bound(0,&captured_owner,&captured,&captured_faces) || captured_owner!=&source)goto done;
        C3D_Tex expected_capture=expected;if(kind)expected_capture.cube=&captured_faces;
        if(memcmp(&captured,&expected_capture,sizeof(captured)) ||
            (kind && memcmp(&captured_faces,&expected_faces,sizeof(captured_faces))))goto done;
        n3ds_render_commands_submit();n3ds_render_commands_end();active=0;
        if(kind)expected.cube=&bound_cube[0];
        if(memcmp(&bound_sampler[0],&expected,sizeof(expected)) ||
           (kind && memcmp(bound_cube,&expected_faces,sizeof(expected_faces))))goto done;
        n3ds_gpu_texture_bind(0,NULL);
    }
    ok=1;
done:
    if(active)n3ds_render_commands_end();
    n3ds_gpu_texture_bind(0,NULL);
    for(unsigned int i=0;i<2;++i)if(owners[i])n3ds_gpu_texture_destroy(owners[i]);
    if(!ok)return 0;
    {extern void n3ds_log(const char *);n3ds_log("RESULT: PASS prepared samplers: descriptor and cube faces survive caller overwrite");}
#endif
    return 1;
}
void *n3ds_gpu_texture_bound(unsigned int stage)
{
    N3DS_RENDER_FENCE(N3DS_RENDER_FENCE_TEXTURE);
    return stage < 3 ? bound[stage] : NULL;
}
int n3ds_gpu_texture_sampler_tests(void)
{
    unsigned int texels[64];for(int i=0;i<64;++i) texels[i]=0x123456ff;
    void *original[3]={bound[0],bound[1],bound[2]};
    C3D_Tex *texture=n3ds_gpu_texture_create(texels,8,8);int result=0;
    if(!texture) return 0;
    C3D_Tex owner=*texture;unsigned int before;
#define SAMPLER_CHECK(e) do {if(!(e)) goto done;}while(0)
    SAMPLER_CHECK(n3ds_gpu_texture_bind(0,texture));before=bind_updates;
    SAMPLER_CHECK(n3ds_gpu_texture_bind_sampler(0,texture,0));
    SAMPLER_CHECK(bind_updates==before+1); /* mutable owner must rebind */
    SAMPLER_CHECK(n3ds_gpu_texture_publish_immutable(texture));
    SAMPLER_CHECK(n3ds_gpu_texture_bind(0,texture));before=bind_updates;
    for(int i=0;i<100;++i) {
        SAMPLER_CHECK(n3ds_gpu_texture_bind_sampler(0,texture,0));
        SAMPLER_CHECK(n3ds_gpu_texture_bind(0,texture));
    }
    SAMPLER_CHECK(bind_updates==before);
    for(unsigned int stage=0;stage<3;++stage) for(unsigned int flags=0;flags<(stage?16:32);++flags) {
        C3D_Tex expected=owner;
        C3D_TexSetFilter(&expected,flags&1?GPU_NEAREST:GPU_LINEAR,flags&2?GPU_NEAREST:GPU_LINEAR);
        C3D_TexSetWrap(&expected,flags&4?GPU_CLAMP_TO_EDGE:GPU_REPEAT,flags&8?GPU_CLAMP_TO_EDGE:GPU_REPEAT);
        if(flags&16) expected.param=(expected.param&~(7u<<28))|(GPU_TEX_PROJECTION<<28);
        SAMPLER_CHECK(n3ds_gpu_texture_bind_sampler(stage,texture,flags));
        SAMPLER_CHECK(bound[stage]==texture && !memcmp(&owner,texture,sizeof(owner)) &&
            !memcmp(&expected,bound_sampler+stage,sizeof(expected)));
        before=bind_updates;
        SAMPLER_CHECK(n3ds_gpu_texture_bind_sampler(stage,texture,flags));
        SAMPLER_CHECK(bind_updates==before);
        SAMPLER_CHECK(n3ds_gpu_texture_bind(stage,texture));
        SAMPLER_CHECK(!memcmp(&owner,bound_sampler+stage,sizeof(owner)));
    }
    SAMPLER_CHECK(!n3ds_gpu_texture_bind_sampler(1,texture,16) && !n3ds_gpu_texture_bind_sampler(0,texture,32));
    result=1;
done:
    for(unsigned int stage=0;stage<3;++stage) n3ds_gpu_texture_bind(stage,original[stage]);
    n3ds_gpu_texture_destroy(texture);
    if(result) {extern void n3ds_log(const char *);n3ds_log("PASS: sampler owners: mutable rebinding, publication, 64 filter/wrap/projective combinations, immutable reuse and original descriptor restoration");}
#undef SAMPLER_CHECK
    return result;
}
int n3ds_gpu_texture_wrap(unsigned int stage,int clamp_u,int clamp_v)
{
    N3DS_RENDER_FENCE(N3DS_RENDER_FENCE_TEXTURE);
    if(!initialized || stage>=3 || !bound_valid[stage]) return 0;
    u32 previous=bound_sampler[stage].param;
    C3D_TexSetWrap(&bound_sampler[stage],clamp_u?GPU_CLAMP_TO_EDGE:GPU_REPEAT,clamp_v?GPU_CLAMP_TO_EDGE:GPU_REPEAT);
    if(previous!=bound_sampler[stage].param) {C3D_TexBind(stage,&bound_sampler[stage]);++bind_updates;}
    return 1;
}
void n3ds_gpu_textures_dispose(void)
{
    N3DS_RENDER_FENCE(N3DS_RENDER_FENCE_TEXTURE);
    if (!initialized) return;
    if (!n3ds_gpu_texture_barrier()) abort();
    texture_vram_drain_sync();
    {extern void n3ds_log(const char *);char message[120];
     snprintf(message,sizeof(message),"NATIVE SAMPLERS: requests=%u descriptor_updates=%u vram_tex=%u/%u",bind_requests,bind_updates,vram_texture_count,vram_texture_bytes);n3ds_log(message);}
    vram_texture_bytes=vram_texture_count=0;
    for(unsigned int i=0;i<PLASMA_TEXTURE_SLOTS;++i) if(plasma_textures[i].resource) {
        void *child=plasma_textures[i].resource;memset(plasma_textures+i,0,sizeof(plasma_textures[i]));
        n3ds_gpu_texture_destroy(child);
    }
    plasma_texture_bytes=0;
    bind_requests=bind_updates=0;
    memset(bound, 0, sizeof(bound));
#ifdef HALO_N3DS_RENDER_COMMANDS
    memset(prepared_binding,0,sizeof(prepared_binding));
#endif
    memset(bound_valid,0,sizeof(bound_valid));
    memset(immutable,0,sizeof(immutable));
    memset(immutable_bucket,0,sizeof(immutable_bucket));
    for(unsigned int i=0;i<font_texture_count;++i) C3D_TexDelete(font_textures+i);
    memset(font_textures,0,sizeof(font_textures));memset(font_leased,0,sizeof(font_leased));
    font_texture_count=font_pool_initialized=0;
    C3D_TexDelete(&neutral);
    initialized = 0;
    /* Caller immediately finalizes Citro3D; no draw may follow disposal. */
}

static void *texture_create(const void *pixels, unsigned int width, unsigned int height, GPU_TEXCOLOR format)
{
    C3D_Tex *texture;
    if (!pixels || width < 8 || height < 8 || width > 512 || height > 512 ||
        (width & (width-1)) || (height & (height-1))) return NULL;
    texture=NULL;
    if(width==128 && height==128 && format==GPU_RGBA4) {
        if(!font_pool_initialized) {
            font_pool_initialized=1;
            for(unsigned int i=0;i<FONT_TEXTURE_SLOTS;++i) {
                if(!C3D_TexInit(font_textures+i,128,128,GPU_RGBA4)) break;
                ++font_texture_count;
            }
        }
        for(unsigned int i=0;i<font_texture_count;++i) if(!font_leased[i]) {
            font_leased[i]=1;texture=font_textures+i;break;
        }
    }
    if(!texture) {
        texture=calloc(1,sizeof(*texture));if(!texture)return NULL;
        if(!C3D_TexInit(texture,width,height,format)){free(texture);return NULL;}
    }
    memcpy(texture->data, pixels, texture->size);
    C3D_TexSetFilter(texture, GPU_LINEAR, GPU_LINEAR);
    C3D_TexSetWrap(texture, GPU_REPEAT, GPU_REPEAT);
    C3D_TexFlush(texture);
    return texture;
}
void *n3ds_gpu_texture_create(const unsigned int *pixels, unsigned int width, unsigned int height)
{
    N3DS_RENDER_FENCE(N3DS_RENDER_FENCE_TEXTURE); return texture_create(pixels,width,height,GPU_RGBA8); }
/* Kevin Boggs: mip_texel - New3DS integration. */
static unsigned int mip_texel(unsigned int width,unsigned int x,unsigned int y)
{
    static const unsigned int spread[8]={0,1,4,5,16,17,20,21};
    return ((y/8)*(width/8)+x/8)*64+spread[x&7]+2*spread[y&7];
}
void *n3ds_gpu_texture_create_mips(const unsigned int *pixels,unsigned int width,unsigned int height,unsigned int levels)
{
    N3DS_RENDER_FENCE(N3DS_RENDER_FENCE_TEXTURE);
    if(!initialized || !pixels || width<16 || height<16 || width>512 || height>512 ||
       (width&(width-1)) || (height&(height-1)) || levels<1 || levels>2 ||
       width<(8u<<levels) || height<(8u<<levels)) return NULL;
    C3D_Tex *texture=calloc(1,sizeof(*texture));if(!texture) return NULL;
    if(!C3D_TexInitWithParams(texture,NULL,(C3D_TexInitParams){width,height,levels,GPU_RGBA8,GPU_TEX_2D,false})) {
        free(texture);return NULL;
    }
    memcpy(texture->data,pixels,texture->size);
    for(unsigned int level=1;level<=levels;++level) {
        unsigned int parent_width=width>>(level-1),parent_height=height>>(level-1);
        const unsigned int *parent=C3D_Tex2DGetImagePtr(texture,level-1,NULL);
        unsigned int *child=C3D_Tex2DGetImagePtr(texture,level,NULL);
        if(!parent || !child) {C3D_TexDelete(texture);free(texture);return NULL;}
        for(unsigned int y=0;y<parent_height/2;++y) for(unsigned int x=0;x<parent_width/2;++x) {
            unsigned int a=parent[mip_texel(parent_width,2*x,2*y)];
            unsigned int b=parent[mip_texel(parent_width,2*x+1,2*y)];
            unsigned int c=parent[mip_texel(parent_width,2*x,2*y+1)];
            unsigned int d=parent[mip_texel(parent_width,2*x+1,2*y+1)];
            unsigned int color=0;
            for(unsigned int shift=0;shift<32;shift+=8)
                color|=((((a>>shift)&255)+((b>>shift)&255)+((c>>shift)&255)+((d>>shift)&255)+2)/4)<<shift;
            child[mip_texel(parent_width/2,x,y)]=color;
        }
    }
    C3D_TexSetFilter(texture,GPU_LINEAR,GPU_LINEAR);
    C3D_TexSetFilterMipmap(texture,GPU_LINEAR);
    C3D_TexSetWrap(texture,GPU_REPEAT,GPU_REPEAT);
    unsigned int total=C3D_TexCalcTotalSize(texture->size,texture->maxLevel);
    if(R_FAILED(GSPGPU_FlushDataCache(texture->data,total))) {
        C3D_TexDelete(texture);free(texture);return NULL;
    }
    return texture;
}
/* Kevin Boggs: pack_tiled_level */
static void pack_tiled_level(const unsigned int *src,void *dst,unsigned int count,int format_kind)
{
    if(format_kind==0) {
        memcpy(dst,src,count*4);
    } else if(format_kind==1) {
        unsigned short *out=dst;
        for(unsigned int i=0;i<count;++i) {
            unsigned int rgba=src[i];
            unsigned int r=(((rgba>>24)&255u)*31u+127u)/255u;
            unsigned int g=(((rgba>>16)&255u)*63u+127u)/255u;
            unsigned int b=(((rgba>>8)&255u)*31u+127u)/255u;
            out[i]=(unsigned short)((r<<11)|(g<<5)|b);
        }
    } else {
        unsigned short *out=dst;
        for(unsigned int i=0;i<count;++i) {
            unsigned int rgba=src[i];
            unsigned int r=(((rgba>>24)&255u)*31u+127u)/255u;
            unsigned int g=(((rgba>>16)&255u)*31u+127u)/255u;
            unsigned int b=(((rgba>>8)&255u)*31u+127u)/255u;
            unsigned int a=(rgba&255u)>=128u?1u:0u;
            out[i]=(unsigned short)((r<<11)|(g<<6)|(b<<1)|a);
        }
    }
}
/* Kevin Boggs: downsample_tiled_rgba8 */
static void downsample_tiled_rgba8(const unsigned int *parent,unsigned int pw,unsigned int ph,unsigned int *child,int cutout)
{
    unsigned int cw=pw/2,ch=ph/2;
    for(unsigned int y=0;y<ch;++y) for(unsigned int x=0;x<cw;++x) {
        unsigned int s[4]={
            parent[mip_texel(pw,2*x,2*y)],parent[mip_texel(pw,2*x+1,2*y)],
            parent[mip_texel(pw,2*x,2*y+1)],parent[mip_texel(pw,2*x+1,2*y+1)]
        };
        if(cutout) {
            unsigned int r=0,g=0,b=0,n=0;
            for(int k=0;k<4;++k) if((s[k]&255u)>=128u) {
                r+=(s[k]>>24)&255u;g+=(s[k]>>16)&255u;b+=(s[k]>>8)&255u;++n;
            }
            if(n) {
                r=(r+n/2)/n;g=(g+n/2)/n;b=(b+n/2)/n;
                child[mip_texel(cw,x,y)]=(r<<24)|(g<<16)|(b<<8)|(n>=2u?255u:0u);
            } else {
                unsigned int color=0;
                for(unsigned int shift=8;shift<32;shift+=8)
                    color|=((((s[0]>>shift)&255u)+((s[1]>>shift)&255u)+((s[2]>>shift)&255u)+((s[3]>>shift)&255u)+2u)/4u)<<shift;
                child[mip_texel(cw,x,y)]=color;
            }
        } else {
            unsigned int color=0;
            for(unsigned int shift=0;shift<32;shift+=8)
                color|=((((s[0]>>shift)&255u)+((s[1]>>shift)&255u)+((s[2]>>shift)&255u)+((s[3]>>shift)&255u)+2u)/4u)<<shift;
            child[mip_texel(cw,x,y)]=color;
        }
    }
}
/* Kevin Boggs: n3ds_gpu_texture_create_world */
void *n3ds_gpu_texture_create_world(const unsigned int *pixels,unsigned int width,unsigned int height,
    int format_kind,unsigned int levels,int prefer_vram,int trilinear)
{
    N3DS_RENDER_FENCE(N3DS_RENDER_FENCE_TEXTURE);
    extern int n3ds_gpu_frame_active(void);
    if(!initialized || !pixels || width<8 || height<8 || width>512 || height>512 ||
       (width&(width-1)) || (height&(height-1)) || format_kind<0 || format_kind>2) return NULL;
    unsigned int max_allowed=0;
    while((width>>max_allowed)>=16 && (height>>max_allowed)>=16) ++max_allowed;
    if(levels>max_allowed) levels=max_allowed;
    GPU_TEXCOLOR gpu_fmt=format_kind==1?GPU_RGB565:format_kind==2?GPU_RGBA5551:GPU_RGBA8;
    unsigned int bpp=format_kind?2u:4u;
    unsigned int base_size=width*height*bpp;
    unsigned int total=C3D_TexCalcTotalSize(base_size,levels);
    C3D_Tex *texture=calloc(1,sizeof(*texture));if(!texture) return NULL;
    enum { VRAM_TEX_CAP=1536u*1024u, VRAM_TEX_RESERVE=2400u*1024u };
    int use_vram=prefer_vram && !n3ds_gpu_frame_active() &&
        total<=VRAM_TEX_CAP && vram_texture_bytes<=VRAM_TEX_CAP-total &&
        vramSpaceFree()>=VRAM_TEX_RESERVE+total;
    void *staging=NULL;
    if(use_vram) {
        staging=linearAlloc(total);
        if(!staging || !C3D_TexInitWithParams(texture,NULL,(C3D_TexInitParams){width,height,(u8)levels,gpu_fmt,GPU_TEX_2D,true})) {
            if(staging) {linearFree(staging);staging=NULL;}
            use_vram=0;
        }
    }
    if(!use_vram) {
        if(!C3D_TexInitWithParams(texture,NULL,(C3D_TexInitParams){width,height,(u8)levels,gpu_fmt,GPU_TEX_2D,false})) {
            free(texture);return NULL;
        }
    }
    unsigned char *dst=(unsigned char *)(use_vram?staging:texture->data);
    pack_tiled_level(pixels,dst,width*height,format_kind);
    if(levels>0) {
        unsigned int *tmp0=malloc((width/2)*(height/2)*4);
        unsigned int *tmp1=levels>1?malloc((width/4)*(height/4)*4):NULL;
        if(!tmp0 || (levels>1 && !tmp1)) {
            free(tmp0);free(tmp1);
            if(staging) linearFree(staging);
            C3D_TexDelete(texture);free(texture);return NULL;
        }
        const unsigned int *parent=pixels;
        unsigned int offset=base_size;
        for(unsigned int level=1;level<=levels;++level) {
            unsigned int pw=width>>(level-1),ph=height>>(level-1);
            unsigned int *child=(level&1)?tmp0:tmp1;
            downsample_tiled_rgba8(parent,pw,ph,child,format_kind==2);
            unsigned int count=(pw/2)*(ph/2);
            pack_tiled_level(child,dst+offset,count,format_kind);
            offset+=count*bpp;
            parent=child;
        }
        free(tmp0);free(tmp1);
    }
    C3D_TexSetFilter(texture,GPU_LINEAR,GPU_LINEAR);
    if(levels) C3D_TexSetFilterMipmap(texture,trilinear?GPU_LINEAR:GPU_NEAREST);
    C3D_TexSetWrap(texture,GPU_REPEAT,GPU_REPEAT);
    if(use_vram) {
        if(R_FAILED(GSPGPU_FlushDataCache(staging,total))) {
            linearFree(staging);C3D_TexDelete(texture);free(texture);return NULL;
        }
        if(n3ds_gpu_frame_counter()>0 && pending_vram_count<PENDING_VRAM_MAX) {
            pending_vram[pending_vram_count].staging=staging;
            pending_vram[pending_vram_count].dst=texture->data;
            pending_vram[pending_vram_count].total=total;
            ++pending_vram_count;
        } else {
            C3D_SyncTextureCopy((u32 *)staging,0,(u32 *)texture->data,0,total,8);
            linearFree(staging);
        }
        vram_texture_bytes+=total;++vram_texture_count;
    } else {
        if(R_FAILED(GSPGPU_FlushDataCache(texture->data,total))) {
            C3D_TexDelete(texture);free(texture);return NULL;
        }
    }
    return texture;
}
void *n3ds_gpu_texture_create_two_mips(const unsigned int *pixels,unsigned int width,unsigned int height)
{
    N3DS_RENDER_FENCE(N3DS_RENDER_FENCE_TEXTURE); return n3ds_gpu_texture_create_mips(pixels,width,height,1); }
/* Kevin Boggs: n3ds_gpu_texture_set_lod_bias - New3DS integration. */
int n3ds_gpu_texture_set_lod_bias(void *resource,float bias)
{
    N3DS_RENDER_FENCE(N3DS_RENDER_FENCE_TEXTURE);
    if(!resource || bias<0.f || bias>2.f) return 0;
    C3D_Tex *texture=resource;
    if(C3D_TexGetType(texture)!=GPU_TEX_2D || texture->maxLevel<(unsigned int)bias) return 0;
    C3D_TexSetLodBias(texture,bias);
#ifdef HALO_N3DS_RENDER_COMMANDS
    for(unsigned int stage=0;stage<3;++stage)
        if(prepared_binding[stage].owner==resource)texture_prepare_owner(stage,resource);
#endif
    return 1;
}
void *n3ds_gpu_texture_create_rgba4(const void *pixels, unsigned int width, unsigned int height)
{
    N3DS_RENDER_FENCE(N3DS_RENDER_FENCE_TEXTURE); return texture_create(pixels,width,height,GPU_RGBA4); }
void *n3ds_gpu_texture_create_cube(const unsigned char *rgba,unsigned int side)
{
    N3DS_RENDER_FENCE(N3DS_RENDER_FENCE_TEXTURE);
    if(!initialized || !rgba || side<8 || side>64 || (side&(side-1))) return NULL;
    C3D_Tex *texture=calloc(1,sizeof(C3D_Tex)+sizeof(C3D_TexCube));if(!texture) return NULL;
    C3D_TexCube *cube=(C3D_TexCube *)(texture+1);
    if(!C3D_TexInitWithParams(texture,cube,(C3D_TexInitParams){side,side,0,GPU_RGBA8,GPU_TEX_CUBE_MAP,false})) {free(texture);return NULL;}
    static const unsigned int spread[8]={0,1,4,5,16,17,20,21};
    for(unsigned int face=0;face<6;++face) {
        unsigned int *out=cube->data[face];
        for(unsigned int y=0;y<side;++y) for(unsigned int x=0;x<side;++x) {
            unsigned int native_y=side-1-y;
            unsigned int offset=((native_y/8)*(side/8)+x/8)*64+spread[x&7]+2*spread[native_y&7];
            const unsigned char *pixel=rgba+((face*side+y)*side+x)*4;
            out[offset]=(unsigned int)pixel[0]<<24 | (unsigned int)pixel[1]<<16 | (unsigned int)pixel[2]<<8 | pixel[3];
        }
    }
    C3D_TexSetFilter(texture,GPU_LINEAR,GPU_LINEAR);C3D_TexSetWrap(texture,GPU_CLAMP_TO_EDGE,GPU_CLAMP_TO_EDGE);
    /* This Citro3D version flushes tex->data as a 2D image. For a cube that
     * member is the face-pointer table, so flush each actual face explicitly. */
    for(unsigned int face=0;face<6;++face) if(R_FAILED(GSPGPU_FlushDataCache(cube->data[face],side*side*4))) {
        C3D_TexDelete(texture);free(texture);return NULL;
    }
    return texture;
}
int n3ds_gpu_texture_barrier(void)
{
    N3DS_RENDER_FENCE(N3DS_RENDER_FENCE_TEXTURE);
    /* FrameBegin waits for submitted GPU commands. Refuse resource reclamation
     * inside an active frame: its commands may still refer to these textures. */
    /* The suspend hook drained the queue before HOME took the GPU. Closing
     * must free resources without submitting an empty frame or waiting VBlank. */
    if(aptShouldClose()) return 1;
    if (!C3D_FrameBegin(0)) return 0;
    /* No CPU vertex data is submitted by this barrier. Flushing all linear
     * memory here can overwrite GPU-written scanout buffers with stale data. */
    C3D_FrameEnd(GX_CMDLIST_FLUSH);
    texture_vram_drain_sync();
    return 1;
}
void n3ds_gpu_texture_destroy(void *resource)
{
    N3DS_RENDER_FENCE(N3DS_RENDER_FENCE_TEXTURE);
    if (!resource) return;
    for(unsigned int i=0;i<PLASMA_TEXTURE_SLOTS;++i) if(plasma_textures[i].owner==resource) {
        void *child=plasma_textures[i].resource;
        plasma_texture_bytes-=plasma_textures[i].bytes;memset(plasma_textures+i,0,sizeof(plasma_textures[i]));
        n3ds_gpu_texture_destroy(child);
    }
    forget_identity(resource);
    for (unsigned int stage = 0; stage < 3; ++stage) {
#ifdef HALO_N3DS_RENDER_COMMANDS
        if(prepared_binding[stage].owner==resource)prepared_binding[stage].valid=0;
#endif
        if (bound[stage] == resource) n3ds_gpu_texture_bind(stage, NULL);
    }
    for(unsigned int i=0;i<font_texture_count;++i) if(resource==font_textures+i) {
        if(!font_leased[i])abort();font_leased[i]=0;return;
    }
    C3D_Tex *tex=resource;
    if(C3D_TexGetType(tex)==GPU_TEX_2D && tex->data && texture_addr_vram(tex->data)) {
        for(unsigned int k=0;k<pending_vram_count;++k) {
            if(pending_vram[k].dst==tex->data) {
                linearFree(pending_vram[k].staging);
                pending_vram[k]=pending_vram[--pending_vram_count];
                break;
            }
        }
        unsigned int total=C3D_TexCalcTotalSize(tex->size,tex->maxLevel);
        vram_texture_bytes=total<vram_texture_bytes?vram_texture_bytes-total:0;
        if(vram_texture_count) --vram_texture_count;
    }
    C3D_TexDelete(resource);
    free(resource);
}
unsigned int n3ds_gpu_texture_checksum(void *resource)
{
    N3DS_RENDER_FENCE(N3DS_RENDER_FENCE_TEXTURE);
    C3D_Tex *texture = resource;
    if(!texture || (C3D_TexGetType(texture)==GPU_TEX_2D && texture_addr_vram(texture->data))) return 0;
    unsigned int hash = 2166136261U;
    unsigned int faces=C3D_TexGetType(texture)==GPU_TEX_CUBE_MAP?6:1;
    for(unsigned int face=0;face<faces;++face) {
        const unsigned char *data=faces==6?texture->cube->data[face]:texture->data;
        for (unsigned int i = 0; i < texture->size; ++i) hash = (hash ^ data[i])*16777619U;
    }
    return hash;
}

void *n3ds_gpu_texture_plasma(void *resource,unsigned int available)
{
    N3DS_RENDER_FENCE(N3DS_RENDER_FENCE_TEXTURE);
    C3D_Tex *source=resource;unsigned int identity=n3ds_gpu_texture_content_id(resource),slot=PLASMA_TEXTURE_SLOTS;
    if(!initialized || !identity || !source || C3D_TexGetType(source)!=GPU_TEX_2D || source->fmt!=GPU_RGBA8 ||
       texture_addr_vram(source->data) || source->size!=(unsigned int)source->width*source->height*4) return NULL;
    for(unsigned int i=0;i<PLASMA_TEXTURE_SLOTS;++i) {
        if(plasma_textures[i].owner==source && plasma_textures[i].identity==identity) return plasma_textures[i].resource;
        if(!plasma_textures[i].resource && slot==PLASMA_TEXTURE_SLOTS) slot=i;
    }
    if(slot==PLASMA_TEXTURE_SLOTS || plasma_texture_bytes>available || source->size>available-plasma_texture_bytes ||
       plasma_texture_bytes>PLASMA_TEXTURE_BYTES || source->size>PLASMA_TEXTURE_BYTES-plasma_texture_bytes) return NULL;
    unsigned int *copy=malloc(source->size);if(!copy) return NULL;
    const unsigned int *original=source->data;
    /* RGBA -> ARGB, same tiled coordinates. A linear permutation commutes
     * with bilinear filtering; changing alpha into a nonlinear normal does not. */
    for(unsigned int i=0;i<source->size/4;++i) copy[i]=(original[i]>>8)|(original[i]<<24);
    void *result=n3ds_gpu_texture_create(copy,source->width,source->height);free(copy);if(!result) return NULL;
    n3ds_gpu_texture_publish_immutable(result);
    plasma_textures[slot].owner=source;plasma_textures[slot].resource=result;
    plasma_textures[slot].identity=identity;plasma_textures[slot].bytes=source->size;plasma_texture_bytes+=source->size;
    return result;
}
int n3ds_gpu_texture_plasma_tests(void)
{
    void *owners[PLASMA_TEXTURE_SLOTS+1]={0};unsigned int pixels[64],old_bytes=plasma_texture_bytes;int ok=0;
    if(old_bytes) return 1;
    for(unsigned int i=0;i<64;++i) pixels[i]=0x01020304u+i*0x0305070bu;
    for(unsigned int i=0;i<PLASMA_TEXTURE_SLOTS+1;++i) {
        owners[i]=n3ds_gpu_texture_create(pixels,8,8);if(!owners[i]) goto done;
        if(n3ds_gpu_texture_plasma(owners[i],PLASMA_TEXTURE_BYTES)) goto done;
        if(!n3ds_gpu_texture_publish_immutable(owners[i])) goto done;
        if(i==PLASMA_TEXTURE_SLOTS) {if(n3ds_gpu_texture_plasma(owners[i],PLASMA_TEXTURE_BYTES)) goto done;break;}
        if(n3ds_gpu_texture_plasma(owners[i],plasma_texture_bytes+255)) goto done;
        C3D_Tex *copy=n3ds_gpu_texture_plasma(owners[i],PLASMA_TEXTURE_BYTES);if(!copy) goto done;
        if(copy!=n3ds_gpu_texture_plasma(owners[i],PLASMA_TEXTURE_BYTES)) goto done;
        for(unsigned int p=0;p<64;++p) if(((unsigned int *)copy->data)[p]!=((pixels[p]>>8)|(pixels[p]<<24)) ||
            ((unsigned int *)((C3D_Tex *)owners[i])->data)[p]!=pixels[p]) goto done;
    }
    if(plasma_texture_bytes!=PLASMA_TEXTURE_SLOTS*256) goto done;
    n3ds_gpu_texture_destroy(owners[0]);owners[0]=NULL;
    if(plasma_texture_bytes!=(PLASMA_TEXTURE_SLOTS-1)*256 || !n3ds_gpu_texture_plasma(owners[PLASMA_TEXTURE_SLOTS],PLASMA_TEXTURE_BYTES)) goto done;
    ok=1;
done:
    if(!n3ds_gpu_texture_barrier()) abort();
    for(unsigned int i=0;i<PLASMA_TEXTURE_SLOTS+1;++i) n3ds_gpu_texture_destroy(owners[i]);
    if(plasma_texture_bytes!=old_bytes) ok=0;
    if(ok) {extern void n3ds_log(const char *);n3ds_log("PASS: plasma texture variants: exact channel permutation, immutable-only, reuse, budget rejection, slot exhaustion and owner cleanup");}
    return !ok;
}
