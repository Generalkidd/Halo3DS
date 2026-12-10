/* New3DS integration additions by Kevin Boggs. */
/* Engine-owned map bitmaps converted to bounded PICA resources on demand.
 * Supports cached 2D DXT1/3/5 and swizzled color/luminance/alpha images. */
#include "cseries.h"
#include "bitmaps/bitmap_group.h"
#include "bitmaps/bitmaps_internal.h"
#include "cache/texture_cache.h"
#include "cache_reader.h"
#include "engine_cache.h"
#include "engine_textures.h"
#include "engine_bitmaps.h"
#include "engine_input.h"
#include "engine_controls.h"
#include "engine_files.h"
#include "s3tc.h"
#include "rasterizer/rasterizer_swizzle.h"
#include "engine_lightmap_filter.inl"
#include "engine_display_textures.inl"

enum { NATIVE_GAME_TEXTURE_SLOTS = 256, NATIVE_TEXTURE_SLOTS = 768,
    NATIVE_TEXTURE_BUDGET = 4*1024*1024, NATIVE_MENU_TEXTURE_BUDGET = 8*1024*1024 };
struct native_texture_entry {
    struct bitmap_data *bitmap;
    void *resource;
    unsigned int bytes,last_used,promotion_frame;
    unsigned char priority,promotion_levels;
};
static struct native_texture_entry entries[NATIVE_TEXTURE_SLOTS];
static unsigned int texture_count, texture_bytes,texture_frame;
static unsigned int texture_resolution = 128;
static boolean initialized, opened;
/* Layout is also addressed byte-by-byte by the original script globals. */
boolean debug_texture_cache;
struct { boolean graph, list; } texture_cache_debug_options;
_Static_assert(sizeof(texture_cache_debug_options)==2,"Script texture debug flag layout");
void n3ds_log(const char *message);
#include "engine_lightmap_filter_tests.inl"
static struct bitmap_data *pending[NATIVE_TEXTURE_SLOTS];
static unsigned int pending_order[NATIVE_TEXTURE_SLOTS],pending_seen[NATIVE_TEXTURE_SLOTS],request_sequence;
static unsigned char pending_priority[NATIVE_TEXTURE_SLOTS];
static unsigned int hud_prewarm_tag_generation;
static void *load_bitmap_now(struct bitmap_data *bitmap, boolean block, boolean load);
static void texture_evict(unsigned int slot);
#ifdef HALO_N3DS_NEAR_WORLD_WIDTH
static unsigned int near_downgrade_until;
#endif
long long n3ds_engine_ticks(void);
long long n3ds_engine_tick_frequency(void);
static long long idle_ticks[6];
void n3ds_engine_texture_idle_ticks(long long result[6]) { memcpy(result,idle_ticks,sizeof(idle_ticks)); }
void *n3ds_cache_linear_allocate(unsigned long bytes);
void n3ds_cache_linear_release(void *pointer);
#include "engine_texture_archive.inl"
static void *texture_scratch(unsigned int bytes,boolean *linear)
{
    /* The cache already retries failed uploads, so an optional decode must
     * not call cseries' fatal malloc wrapper. Original-model normal heaps
     * can be full while the linear heap still has temporary working space. */
    *linear=FALSE;
    void *result=(malloc)(bytes);
    if(!result && n3ds_input_platform_original_model()) {
        result=n3ds_cache_linear_allocate(bytes);
        if(result) {
            *linear=TRUE;
            static unsigned int reported;
            if(reported++<3) {char message[96];snprintf(message,sizeof(message),"TEXTURE SCRATCH: linear fallback bytes=%u",bytes);n3ds_log(message);}
        }
    }
    return result;
}
static void texture_scratch_free(void *pointer,boolean linear)
{
    if(linear) n3ds_cache_linear_release(pointer);else free(pointer);
}

unsigned int n3ds_engine_texture_count(void) { return texture_count; }
unsigned int n3ds_engine_texture_bytes(void) { return texture_bytes; }
/* Kevin Boggs: n3ds_engine_texture_respawn_transition - New3DS integration. */
void n3ds_engine_texture_respawn_transition(void)
{
#if defined(HALO_N3DS_NEAR_WORLD_WIDTH) && HALO_N3DS_NEAR_WORLD_WIDTH==512
    extern int n3ds_gpu_frame_active(void);
    assert(!n3ds_gpu_frame_active());
    assert(n3ds_gpu_texture_barrier());
    unsigned int removed=0,freed=0;
    for(unsigned int i=0;i<NATIVE_TEXTURE_SLOTS;++i) if(entries[i].bitmap && entries[i].priority==0) {
        freed+=entries[i].bytes;texture_evict(i);++removed;
    }
    for(unsigned int i=0;i<NATIVE_TEXTURE_SLOTS;++i)
        if(pending[i] && pending_priority[i]==0) pending[i]=NULL;
    near_downgrade_until=texture_frame+150;
    char transition_message[160];
    snprintf(transition_message,sizeof(transition_message),
        "TEXTURE SCENE TRANSITION: frame=%u evicted=%u bytes=%u cooldown_until=%u",
        texture_frame,removed,freed,near_downgrade_until);
    n3ds_log(transition_message);
#endif
#ifdef HALO_N3DS_SMOOTH_NEAR_TEXTURE
    unsigned int changed=0;
    for(unsigned int i=0;i<NATIVE_TEXTURE_SLOTS;++i) if(entries[i].bitmap && entries[i].promotion_levels) {
        entries[i].promotion_frame=texture_frame;
        ++changed;
    }
    if(changed) {char message[100];snprintf(message,sizeof(message),"TEXTURE PROMOTION: respawn reset=%u frame=%u",changed,texture_frame);n3ds_log(message);}
#endif
}
static boolean menu_cache(void)
{
    const struct n3ds_cache_view *view=n3ds_engine_cache_view(0);
    return view && view->tags && !strcmp(view->header.name,"ui");
}
/* Kevin Boggs: texture_total_budget - New3DS integration. */
static unsigned int texture_total_budget(void)
{
    unsigned int total=menu_cache()?NATIVE_MENU_TEXTURE_BUDGET:NATIVE_TEXTURE_BUDGET;
#ifndef HALO_N3DS_TEXTURE_PRESSURE_TEST
    if(!menu_cache()) total=n3ds_input_platform_original_model()?(2u*1024*1024):(8u*1024*1024);
#endif
#ifdef HALO_N3DS_EXPERIMENTAL_PC_UI
    extern int n3ds_pc_tags_active(void);
    if(!menu_cache() && !n3ds_input_platform_original_model() &&
       texture_resolution>=128 && n3ds_pc_tags_active()) total=8*1024*1024;
#endif
    return total;
}
static unsigned int texture_budget(void)
{
    /* The original frontend retains several pages of artwork until ui.map
     * unloads. Give those pages a separate bounded allowance; gameplay keeps
     * its existing texture budget and resolution. No in-flight eviction. */
    unsigned int total=texture_total_budget();
    unsigned int variants=n3ds_gpu_texture_variant_bytes();
    return variants<total?total-variants:0;
}
static unsigned int texture_slot_limit(void)
{
    return (menu_cache() || !n3ds_input_platform_original_model()) ? NATIVE_TEXTURE_SLOTS : NATIVE_GAME_TEXTURE_SLOTS;
}
int n3ds_engine_texture_resolution(unsigned int limit)
{
    if(texture_count || (limit!=32 && limit!=64 && limit!=128)) return 0;
    texture_resolution=limit;
    return 1;
}
/* Kevin Boggs: n3ds_engine_texture_apply_saved_profile - New3DS integration. */
int n3ds_engine_texture_apply_saved_profile(void)
{
    int high=n3ds_controls_high_textures();
#ifdef HALO_N3DS_HIGH_TEXTURE_TEST
    high=1;
#endif
    int original=n3ds_input_platform_original_model();
    int applied=n3ds_engine_texture_resolution(original?32:high?128:64);
    if(applied) {
        char message[100];
        snprintf(message,sizeof(message),"TEXTURE PROFILE: %s",original?"original 32":high?"New 128 requested for PC maps":"New standard 64");
        n3ds_log(message);
    }
    return applied;
}
void texture_cache_debug_render(void)
{
    unsigned int i;
    char message[160];
    if(!debug_texture_cache && !texture_cache_debug_options.graph && !texture_cache_debug_options.list) return;
    snprintf(message,sizeof(message),"NATIVE TEXTURE CACHE: count=%u slots=%u bytes=%u budget=%u",texture_count,texture_slot_limit(),texture_bytes,texture_budget());
    n3ds_log(message);
    if(texture_cache_debug_options.graph)
        n3ds_log("Native texture cache graph unavailable; numeric occupancy reported above");
    if(texture_cache_debug_options.list)
        for(i=0;i<NATIVE_TEXTURE_SLOTS;++i) if(entries[i].bitmap) {
            snprintf(message,sizeof(message),"NATIVE TEXTURE ENTRY: slot=%u width=%d height=%d format=%d bytes=%u",
                i,entries[i].bitmap->width,entries[i].bitmap->height,entries[i].bitmap->format,entries[i].bytes);
            n3ds_log(message);
        }
}
static boolean owns_bitmap(const struct bitmap_data *bitmap)
{
    const struct n3ds_cache_view *view = n3ds_engine_cache_view(0);
    struct cache_file_tag_instance *tag;
    struct bitmap_group *group;
    struct bitmap_data *bitmaps;
    long i;
    if (!view->tags || !bitmap || n3ds_cache_resolve(view, bitmap, sizeof(*bitmap)) != bitmap) return FALSE;
    tag = n3ds_cache_tag(view, bitmap->tag_index, BITMAP_GROUP_TAG);
    if (!tag) return FALSE;
    group = n3ds_cache_resolve(view, tag->base_address, sizeof(*group));
    if (!group || group->bitmaps.count <= 0 || group->bitmaps.count > view->tag_bytes/sizeof(*bitmap)) return FALSE;
    bitmaps = n3ds_cache_resolve(view, group->bitmaps.address, group->bitmaps.count*sizeof(*bitmap));
    if (!bitmaps) return FALSE;
    for (i = 0; i < group->bitmaps.count; ++i) if (&bitmaps[i] == bitmap) return TRUE;
    return FALSE;
}
static void *cached_bitmap_resource(struct bitmap_data *bitmap)
{
    const struct n3ds_cache_view *view=n3ds_engine_cache_view(0);
    /* Validate the map address before reading the slot. The slot is only a
     * hint: the live owner and resource must also agree. Unload/eviction clear
     * entries before tag storage is released, so a reused address cannot hit. */
    if(!view || !view->tags || !bitmap || n3ds_cache_resolve(view,bitmap,sizeof(*bitmap))!=bitmap) return NULL;
    unsigned int slot=(unsigned int)bitmap->cache_block_index;
    if(slot>=NATIVE_TEXTURE_SLOTS || entries[slot].bitmap!=bitmap ||
       entries[slot].resource!=bitmap->hardware_format) return NULL;
    struct native_texture_entry *entry=entries+slot;
    entry->last_used=texture_frame;
#ifdef HALO_N3DS_SMOOTH_NEAR_TEXTURE
    if(entry->promotion_levels) {
        unsigned int elapsed=texture_frame-entry->promotion_frame;
        float bias=elapsed>=24?0.f:(float)entry->promotion_levels*(24.f-(float)elapsed)/24.f;
        assert(n3ds_gpu_texture_set_lod_bias(entry->resource,bias));
    }
#endif
    return entry->resource;
}
/* Kevin Boggs: prewarm_hud_name - New3DS integration. */
static int prewarm_hud_name(const char *name)
{
    static const char *const names[] = {
        "ui\\hud\\bitmaps\\combined\\hud_damage_arrows",
        "ui\\hud\\bitmaps\\combined\\hud_reticle_warnings",
        "ui\\hud\\bitmaps\\combined\\hud_waypoints",
        "ui\\hud\\bitmaps\\combined\\hud_counter_numbers",
        "ui\\hud\\bitmaps\\hud_sensor_blip",
        "ui\\hud\\bitmaps\\hud_sensor_blip_custom",
        "ui\\hud\\bitmaps\\hud_multiplayer"
    };
    if(!name) return 0;
    for(unsigned int i=0;i<sizeof(names)/sizeof(names[0]);++i)
        if(!strcmp(name,names[i])) return 1;
    return 0;
}
/* Kevin Boggs: texture_priority_name - New3DS integration. */
static unsigned int texture_priority_name(const char *name)
{
    if(!name) return 0;
    if(!n3ds_input_platform_original_model() &&
       (!strcmp(name,"ui\\hud\\bitmaps\\combined\\hud_damage_arrows") ||
        !strcmp(name,"ui\\hud\\bitmaps\\combined\\hud_reticle_warnings"))) return 3;
    if(!strncmp(name,"ui\\",3)) return 2;
    if(!strncmp(name,"weapons\\",8) || !strncmp(name,"vehicles\\",9) ||
       !strncmp(name,"characters\\",11) || !strncmp(name,"effects\\",8) ||
       !strncmp(name,"powerups\\",9)) return 1;
    return 0;
}
/* Kevin Boggs: texture_priority_bitmap - New3DS integration. */
static unsigned int texture_priority_bitmap(struct bitmap_data *bitmap)
{
    const struct n3ds_cache_view *view=n3ds_engine_cache_view(0);
    struct cache_file_tag_instance *tag=view?n3ds_cache_tag(view,bitmap->tag_index,BITMAP_GROUP_TAG):NULL;
    return tag?texture_priority_name(tag->name):0;
}
static unsigned int texture_oldest_unbound(void)
{
    unsigned int oldest=NATIVE_TEXTURE_SLOTS;
    void *bound[3]={n3ds_gpu_texture_bound(0),n3ds_gpu_texture_bound(1),n3ds_gpu_texture_bound(2)};
    for(unsigned int slot=0;slot<NATIVE_TEXTURE_SLOTS;++slot) {
        struct native_texture_entry *entry=entries+slot;
        /* Protect this and the preceding frame, plus every still-bound sampler.
         * Multi-map materials can retain earlier stages while loading later ones. */
        if(!entry->bitmap || entry->priority==3 || texture_frame-entry->last_used<=2 ||
           entry->resource==bound[0] || entry->resource==bound[1] || entry->resource==bound[2]) continue;
        unsigned int age=texture_frame-entry->last_used;
        unsigned int score=age>entry->priority*8u?age-entry->priority*8u:0;
        unsigned int oldest_age=oldest==NATIVE_TEXTURE_SLOTS?0:texture_frame-entries[oldest].last_used;
        unsigned int oldest_score=oldest==NATIVE_TEXTURE_SLOTS?0:
            (oldest_age>entries[oldest].priority*8u?oldest_age-entries[oldest].priority*8u:0);
        /* A visible world surface wins over an unseen old effect. Importance
         * only shifts the age score by a few frames, avoiding scenery churn. */
        if(oldest==NATIVE_TEXTURE_SLOTS || score>oldest_score ||
           (score==oldest_score && age>oldest_age)) oldest=slot;
    }
    return oldest;
}
static void texture_evict(unsigned int slot)
{
    struct native_texture_entry *entry=entries+slot;
#ifdef HALO_N3DS_SMOOTH_NEAR_TEXTURE
    if(entry->promotion_levels) {
        char message[110];snprintf(message,sizeof(message),"TEXTURE PROMOTION: evicted levels=%u age=%u frame=%u",
            entry->promotion_levels,texture_frame-entry->last_used,texture_frame);n3ds_log(message);
    }
#endif
    entry->bitmap->hardware_format=NULL;entry->bitmap->base_address=NULL;entry->bitmap->cache_block_index=NONE;
    n3ds_gpu_texture_destroy(entry->resource);texture_bytes-=entry->bytes;--texture_count;
    memset(entry,0,sizeof(*entry));
}
static int texture_make_room(unsigned int bytes)
{
    extern int n3ds_gpu_frame_active(void);
    unsigned int budget=texture_budget(),evicted=0;
    if(bytes>budget) return 0;
    int fenced=n3ds_gpu_frame_active();
    while(texture_count>=texture_slot_limit() || texture_bytes>budget-bytes) {
        unsigned int slot=texture_oldest_unbound();
        if(slot==NATIVE_TEXTURE_SLOTS) return 0;
        /* FrameBegin already waits for all previous GPU work. An aged, unbound
         * image cannot be in this frame's command list. Outside a frame, fence
         * once before reclaiming; never begin a nested frame from a draw. */
        if(!fenced) {if(!n3ds_gpu_texture_barrier()) return 0;fenced=1;}
        texture_evict(slot);++evicted;
    }
    if(evicted) {char text[128];snprintf(text,sizeof(text),"TEXTURE CACHE: demand reclaimed=%u requested=%u remaining=%u",evicted,bytes,texture_bytes);n3ds_log(text);}
    return 1;
}
void texture_cache_flush(void)
{
    unsigned int i;
    texture_archive_close();
    memset(pending, 0, sizeof(pending));
#ifdef HALO_N3DS_NEAR_WORLD_WIDTH
    near_downgrade_until=0;
#endif
    if (!texture_count) return;
    /* Map unload happens between frames, before its bitmap structures are freed. */
    {
        int ready = n3ds_gpu_texture_barrier();
        if (!ready) { assert(ready); abort(); }
    }
    for (i = 0; i < NATIVE_TEXTURE_SLOTS; ++i) if (entries[i].bitmap) {
        entries[i].bitmap->hardware_format = NULL;
        entries[i].bitmap->base_address = NULL;
        entries[i].bitmap->cache_block_index = NONE;
        n3ds_gpu_texture_destroy(entries[i].resource);
    }
    memset(entries, 0, sizeof(entries));
    texture_count = texture_bytes = 0;
}
void n3ds_engine_texture_bsp_transition(void)
{
    if(n3ds_input_platform_original_model()) {texture_cache_flush();return;}
    /* Only map-tag bitmaps enter this cache; their owners survive a BSP swap.
     * Whole-map unload still fences and clears every resource before free. */
    const struct n3ds_cache_view *view=n3ds_engine_cache_view(0);
    for(unsigned int i=0;i<NATIVE_TEXTURE_SLOTS;++i) if(entries[i].bitmap)
        assert(n3ds_cache_resolve(view,entries[i].bitmap,sizeof(*entries[i].bitmap))==entries[i].bitmap);
    memset(pending,0,sizeof(pending));texture_frame+=3;
    char message[128];snprintf(message,sizeof(message),"BSP TEXTURES: retained=%u bytes=%u; normal demand eviction remains active",texture_count,texture_bytes);n3ds_log(message);
}
void texture_cache_new(void) { assert(!initialized); initialized = TRUE; }
void texture_cache_open(void) { assert(initialized && !opened); opened = TRUE; }
void texture_cache_close(void) { texture_cache_flush(); opened = FALSE; }
void texture_cache_delete(void) { texture_cache_close(); initialized = FALSE; }
/* Nonblocking requests are queued without file I/O. Service one per idle call.
 * Reclamation is explicit at map boundaries; never evict in-flight GPU data. */
void texture_cache_idle(void)
{
    unsigned int i;
    assert(initialized);
    ++texture_frame;
    n3ds_engine_texture_prewarm_hud();
    /* Reclaim old working sets only between frames and after the GPU fence.
     * Never evict a texture referenced by this or the preceding frame. */
    unsigned int budget=texture_budget();
    /* Gameplay images are at most128x128 RGBA8 (64KiB); a64px cube is96KiB.
     * Reserve128KiB for the next queued upload, not a quarter of this4MiB
     * cache. Keeping recently visible masks/cubes avoids needless SD reloads.
     * Larger menu artwork retains its previous allowance and watermarks. */
    int menu=menu_cache();
    unsigned int high=menu?budget*7/8:budget-128*1024;
    unsigned int low=menu?budget*3/4:budget-256*1024;
    /* Map textures share linear memory with geometry and mutable HUD images.
     * A cache below its own 4 MiB cap can still crowd those out on original
     * hardware. Reclaim only old, fenced images until 2 MiB is available.
     * Texture resolution and the New-model working set are unchanged. */
    int og_model=n3ds_input_platform_original_model();
    unsigned int headroom_trigger=og_model?(640u*1024):0;
    unsigned int headroom_target=og_model?(896u*1024):0;
    if(texture_count>texture_slot_limit()*7/8 || texture_bytes>high ||
       (headroom_trigger && n3ds_gpu_texture_memory_free()<headroom_trigger)) {
        int waited=0;
        while(texture_count>texture_slot_limit()*3/4 || texture_bytes>low ||
              (headroom_target && n3ds_gpu_texture_memory_free()<headroom_target)) {
            unsigned int oldest=texture_oldest_unbound();
            if(oldest==NATIVE_TEXTURE_SLOTS) break;
            if(!waited) {assert(n3ds_gpu_texture_barrier());waited=1;}
            texture_evict(oldest);
        }
        if(waited) n3ds_log("TEXTURE CACHE: reclaimed inactive textures at frame boundary");
    }
    memset(idle_ticks,0,sizeof(idle_ticks));
    long long start=n3ds_engine_ticks();
    assert(n3ds_dynamic_bitmaps_collect());
    long long collected=n3ds_engine_ticks();idle_ticks[0]=collected-start;
    /* Admit a few small uploads within a soft CPU budget. Old requests that
     * stopped appearing on screen expire; newer requests cannot continually
     * jump ahead of an older still-visible bitmap. No background GPU calls. */
    unsigned int maximum=og_model?(!menu && texture_frame>30?1:2):(!menu && texture_frame>30?2:4);
    long long budget_ticks=n3ds_engine_tick_frequency()/(og_model && !menu?1000:500);
    for(unsigned int serviced=0;serviced<maximum;++serviced) {
        unsigned int oldest=NATIVE_TEXTURE_SLOTS;
        for(i=0;i<NATIVE_TEXTURE_SLOTS;++i) if(pending[i]) {
            if(texture_frame-pending_seen[i]>30) {pending[i]=NULL;continue;}
            unsigned int score=(request_sequence-pending_order[i])+pending_priority[i]*4u;
            unsigned int oldest_score=oldest==NATIVE_TEXTURE_SLOTS?0:
                (request_sequence-pending_order[oldest])+pending_priority[oldest]*4u;
            if(oldest==NATIVE_TEXTURE_SLOTS || score>oldest_score) oldest=i;
        }
        if(oldest==NATIVE_TEXTURE_SLOTS) break;
        struct bitmap_data *bitmap=pending[oldest];pending[oldest]=NULL;
        load_bitmap_now(bitmap,TRUE,TRUE);
        if(n3ds_engine_ticks()-collected>=budget_ticks) break;
    }
    idle_ticks[1]=n3ds_engine_ticks()-collected;
}

/* Xbox swizzle separates the two coordinate contributions even for rectangular
 * images. Sample only texels which survive the existing nearest reduction and
 * write them directly into the same vertically flipped PICA layout. */
static int sampled_raw_texture(const byte *source, unsigned int source_bytes,
    int format, unsigned int width, unsigned int height,
    unsigned int target_width, unsigned int target_height,
    unsigned int *output, unsigned int output_bytes)
{
    static const unsigned int spread[8]={0,1,4,5,16,17,20,21};
    unsigned int xs[512],ys[512],x,y,stride;
    if(!source || !output || !((format>=0 && format<=3) || format==6 || (format>=8 && format<=11) || format==17)) return 0;
    if(width<4 || height<4 || width>1024 || height>1024 || (width&(width-1)) || (height&(height-1)) ||
       target_width<8 || target_height<8 || target_width>512 || target_height>512 ||
       target_width>MAX(width,8) || target_height>MAX(height,8) || (target_width&(target_width-1)) || (target_height&(target_height-1))) return 0;
    stride=format<=2 || format==17?1:format>=10?4:2;
    if(source_bytes<width*height*stride || output_bytes<target_width*target_height*4) return 0;
    for(x=0;x<target_width;++x) {
        long swizzled[2]; bitmap_swizzle_vector2d(width,height,x*width/target_width,0,swizzled);
        xs[x]=swizzled[0];
    }
    for(y=0;y<target_height;++y) {
        long swizzled[2]; bitmap_swizzle_vector2d(width,height,0,y*height/target_height,swizzled);
        ys[y]=swizzled[1];
    }
    for(y=0;y<target_height;++y) for(x=0;x<target_width;++x) {
        unsigned int native_y=target_height-1-y;
        unsigned int offset=((native_y/8)*(target_width/8)+x/8)*64+spread[x&7]+2*spread[native_y&7];
        if(format==17) {
            unsigned int argb=global_vector_palette[source[xs[x]|ys[y]]];
            output[offset]=(argb<<8)|(argb>>24);
        } else output[offset]=n3ds_bitmap_decode_pixel(source+((xs[x]|ys[y])*stride),format);
    }
    return 1;
}

#ifdef HALO_N3DS_EXPERIMENTAL_PC_UI
/* Halo PC stores raw pixels in row order. Keep the same nearest reduction and
 * PICA tile orientation as the Xbox sampler, but use a linear source index. */
/* Kevin Boggs: sampled_pc_raw_texture - New3DS integration. */
static int sampled_pc_raw_texture(const byte *source, unsigned int source_bytes,
    int format, unsigned int width, unsigned int height,
    unsigned int target_width, unsigned int target_height,
    unsigned int *output, unsigned int output_bytes)
{
    static const unsigned int spread[8]={0,1,4,5,16,17,20,21};
    unsigned int stride=format<=2 || format==17?1:format>=10?4:2;
    if (!source || !output || !stride || !width || !height ||
        width>1024 || height>1024 || target_width<8 || target_height<8 ||
        target_width>512 || target_height>512 ||
        source_bytes<width*height*stride ||
        output_bytes<target_width*target_height*4) return 0;
    for (unsigned int y=0;y<target_height;++y)
        for (unsigned int x=0;x<target_width;++x) {
            unsigned int sx=x*width/target_width,sy=y*height/target_height;
            unsigned int native_y=target_height-1-y;
            unsigned int offset=((native_y/8)*(target_width/8)+x/8)*64+
                spread[x&7]+2*spread[native_y&7];
            const byte *pixel=source+(sy*width+sx)*stride;
            if (format==17) {
                unsigned int argb=global_vector_palette[*pixel];
                output[offset]=(argb<<8)|(argb>>24);
            } else output[offset]=n3ds_bitmap_decode_pixel(pixel,format);
        }
    return 1;
}
#endif

/* Compare with the former full-image decode, including discarded pixels, on
 * deterministic varied input. This runs before gameplay timing begins. */
int n3ds_engine_sampled_texture_tests(void)
{
    static const int formats[]={0,1,2,3,6,8,9,10,11,17};
    static const unsigned int dimensions[][2]={{8,8},{16,32},{32,16},{128,128},{256,64},{64,256},{1024,8},{8,1024},{4,4},{4,512},{512,4},{512,64},{64,512}};
    static const unsigned int limits[]={32,64,128,256,512};
    static const unsigned int spread[8]={0,1,4,5,16,17,20,21};
    enum { TEST_BYTES=131072 };
    byte *source=malloc(TEST_BYTES),*rgba=malloc(TEST_BYTES);
    unsigned int *expected=malloc(TEST_BYTES),*actual=malloc(TEST_BYTES+8);
    unsigned int state=0x128abc73U,f,d,l,x,y,cases=0,rejected=0;
    int result=1;
    if(!source || !rgba || !expected || !actual) goto done;
    for(f=0;f<TEST_BYTES;++f) {state^=state<<13;state^=state>>17;state^=state<<5;source[f]=state;}
    for(f=0;f<sizeof(formats)/sizeof(*formats);++f) for(d=0;d<sizeof(dimensions)/sizeof(*dimensions);++d) {
        unsigned int width=dimensions[d][0],height=dimensions[d][1],stride=formats[f]<=2 || formats[f]==17?1:formats[f]>=10?4:2;
        /* Retained reference: decode every source pixel, then reduce and tile. */
        for(y=0;y<height;++y) for(x=0;x<width;++x) {
            long swizzled[2];bitmap_swizzle_vector2d(width,height,x,y,swizzled);
            unsigned int color;
            if(formats[f]==17) {
                unsigned int argb=bitmap_format_to_a8r8g8b8(17,source,swizzled[0]|swizzled[1]);
                color=((argb>>16)&255)<<24|((argb>>8)&255)<<16|(argb&255)<<8|(argb>>24);
            } else color=n3ds_bitmap_decode_pixel(source+(swizzled[0]|swizzled[1])*stride,formats[f]);
            byte *p=rgba+(y*width+x)*4;p[0]=color>>24;p[1]=color>>16;p[2]=color>>8;p[3]=color;
        }
        for(l=0;l<sizeof(limits)/sizeof(*limits);++l) {
            unsigned int tw=MAX(8,MIN(width,limits[l])),th=MAX(8,MIN(height,limits[l]));
            for(y=0;y<th;++y) for(x=0;x<tw;++x) {
                unsigned int ny=th-1-y,offset=((ny/8)*(tw/8)+x/8)*64+spread[x&7]+2*spread[ny&7];
                const byte *p=rgba+((y*height/th)*width+x*width/tw)*4;
                expected[offset]=(unsigned)p[0]<<24|(unsigned)p[1]<<16|(unsigned)p[2]<<8|p[3];
            }
            memset(actual,0x5a,TEST_BYTES+8);
            if(!sampled_raw_texture(source,width*height*stride,formats[f],width,height,tw,th,actual+1,tw*th*4) ||
               memcmp(actual+1,expected,tw*th*4) || actual[0]!=0x5a5a5a5aU || actual[tw*th+1]!=0x5a5a5a5aU) goto done;
            ++cases;
        }
    }
    memset(actual,0x5a,TEST_BYTES+8);
#define REJECT(s,b,f,w,h,tw,th,o,ob) do { if(sampled_raw_texture(s,b,f,w,h,tw,th,o,ob)) goto done; ++rejected; } while(0)
    REJECT(NULL,256,11,8,8,8,8,actual,256);
    REJECT(source,256,11,8,8,8,8,NULL,256);
    REJECT(source,256,7,8,8,8,8,actual,256);
    REJECT(source,255,11,8,8,8,8,actual,256);
    REJECT(source,256,11,8,8,8,8,actual,255);
    REJECT(source,65536,11,12,8,8,8,actual,256);
    REJECT(source,65536,11,8,8,16,8,actual,512);
    REJECT(source,TEST_BYTES,11,1024,8,1024,8,actual,TEST_BYTES);
    REJECT(source,65536,11,2048,8,128,8,actual,4096);
    REJECT(source,256,11,8,8,4,8,actual,256);
#undef REJECT
    for(x=0;x<(TEST_BYTES+8)/4;++x) if(actual[x]!=0x5a5a5a5aU) goto done;
    {char message[160];snprintf(message,sizeof(message),"PASS: sampled raw textures: %u exact full-decode comparisons across 10 formats (including Xbox P8 bump), 13 dimensions, 5 limits; %u rejected inputs",cases,rejected);n3ds_log(message);}
    result=0;
done:
    free(source);free(rgba);free(expected);free(actual);return result;
}

/* For reduced non-mipped DXT images, decode only blocks that contribute to
 * the output. A single 4x4 tile replaces the full-size RGBA scratch image. */
static int sampled_dxt_texture(const byte *source,unsigned int source_bytes,int format,
    unsigned int width,unsigned int height,unsigned int tw,unsigned int th,unsigned int *out)
{
    static const unsigned int spread[8]={0,1,4,5,16,17,20,21};
    unsigned int block_bytes=format==14?8:16,step_x=MAX(1,4*tw/width),step_y=MAX(1,4*th/height);
    byte rgba[64];
    for(unsigned int y=0;y<th;y+=step_y) for(unsigned int x=0;x<tw;x+=step_x) {
        unsigned int offset=((y*height/th/4)*((width+3)/4)+x*width/tw/4)*block_bytes;
        if(offset>source_bytes || block_bytes>source_bytes-offset || halo_s3tc_decode(format==14?0x0c:format==15?0x0e:0x0f,
            source+offset,block_bytes,4,4,rgba,sizeof(rgba),16)) return 0;
        for(unsigned int yy=y;yy<MIN(y+step_y,th);++yy) for(unsigned int xx=x;xx<MIN(x+step_x,tw);++xx) {
            const byte *p=rgba+(((yy*height/th)%4)*4+(xx*width/tw)%4)*4;
            unsigned int ny=th-1-yy,index=((ny/8)*(tw/8)+xx/8)*64+spread[xx&7]+2*spread[ny&7];
            out[index]=(unsigned)p[0]<<24|(unsigned)p[1]<<16|(unsigned)p[2]<<8|p[3];
        }
    }
    return 1;
}
int n3ds_sampled_dxt_tests(void)
{
    const unsigned int sizes[][4]={{128,128,32,32},{64,256,32,64},{4,512,8,64},{512,4,64,8},{8,8,8,8},{4,4,8,8},{1024,8,32,8}};
    byte *source=malloc(65536),*reference=malloc(65536);unsigned int *actual=malloc(32768),state=17297,cases=0;
    if(!source || !reference || !actual) {free(source);free(reference);free(actual);return 3;}
    static const unsigned int spread[8]={0,1,4,5,16,17,20,21};
    for(unsigned int i=0;i<65536;++i) {state=state*1664525u+1013904223u;source[i]=state>>24;}
    for(int f=14;f<=16;++f) for(unsigned int c=0;c<NUMBEROF(sizes);++c) {
        unsigned int w=sizes[c][0],h=sizes[c][1],tw=sizes[c][2],th=sizes[c][3],bytes=((w+3)/4)*((h+3)/4)*(f==14?8:16);
        /* Larger synthetic inputs are generated with a smaller valid extent. */
        if(bytes>65536 || w*h*4>65536) continue;
        if(halo_s3tc_decode(f==14?0x0c:f==15?0x0e:0x0f,source,bytes,w,h,reference,65536,w*4) ||
           !sampled_dxt_texture(source,bytes,f,w,h,tw,th,actual)) return 1;
        for(unsigned int y=0;y<th;++y) for(unsigned int x=0;x<tw;++x) {
            unsigned int ny=th-1-y,index=((ny/8)*(tw/8)+x/8)*64+spread[x&7]+2*spread[ny&7];
            const byte *p=reference+((y*h/th)*w+x*w/tw)*4;
            if(actual[index]!=((unsigned)p[0]<<24|(unsigned)p[1]<<16|(unsigned)p[2]<<8|p[3])) return 2;
        }
        ++cases;
    }
    char message[128];snprintf(message,sizeof(message),"PASS: sampled DXT: %u exact reduced/rectangular/upsampled comparisons",cases);n3ds_log(message);free(source);free(reference);free(actual);return 0;
}
struct native_cube_layout {unsigned int side,level,skip,bytes,stride,total,target;};
static int cube_layout(const struct bitmap_data *b,unsigned int limit,struct native_cube_layout *out)
{
    int raw=b && ((b->format>=0 && b->format<=3) || b->format==6 || (b->format>=8 && b->format<=11));
    if(!b || !out || b->signature!='bitm' || b->type!=2 || b->depth!=1 ||
       b->width<4 || b->width>1024 || b->height!=b->width || (b->width&(b->width-1)) ||
       !(b->flags&0x80) || !(b->flags&1) || (b->flags&16) ||
       (raw?(!(b->flags&8) || (b->flags&2)):((b->flags&8) || b->format<14 || b->format>16)) ||
       b->mipmap_count<0 || b->mipmap_count>10 || b->pixels_size<=0 || b->pixels_offset<2048 ||
       (limit!=32 && limit!=64)) return 0;
    struct native_cube_layout r={0};
    unsigned int side=b->width,skip=0,level=0;
    unsigned int pixel=raw?(b->format<=2?1:b->format>=10?4:2):0;
    unsigned int block=b->format==14?8:16;
    for(;;) {
        unsigned int bytes=raw?side*side*pixel:((side+3)/4)*((side+3)/4)*block;
        if(!r.side || (r.side>limit && side<r.side)) {
            r.side=side;r.level=level;r.skip=skip;r.bytes=bytes;
        }
        skip+=bytes;
        /* Xbox compressed chains stop at4x4; raw chains stop at1x1. */
        if(level==(unsigned int)b->mipmap_count || side==(raw?1u:4u)) break;
        side>>=1;++level;
    }
    r.stride=(skip+127)&~127u;r.total=r.stride*6;r.target=MAX(8,MIN(r.side,limit));
    if(r.total>(unsigned int)b->pixels_size || (unsigned int)b->pixels_offset>0x7fffffffu-r.total) return 0;
    *out=r;return 1;
}
static void *load_cube_now(struct bitmap_data *bitmap)
{
    struct native_cube_layout layout;
    if(!cube_layout(bitmap,MIN(texture_resolution,64),&layout)) return NULL;
    unsigned int output_bytes=layout.target*layout.target*6*4;
    if(!texture_make_room(output_bytes)) return NULL;
    boolean source_linear=FALSE,rgba_linear=FALSE;
    byte *source=texture_scratch(layout.bytes,&source_linear),*rgba=texture_scratch(output_bytes,&rgba_linear);
    void *resource=NULL;
    if(!source || !rgba) goto done;
    int raw=bitmap->format<14;
    unsigned int pixel=bitmap->format<=2?1:bitmap->format>=10?4:2;
    unsigned int block_bytes=bitmap->format==14?8:16;
    for(unsigned int face=0;face<6;++face) {
        /* Cached Xbox payload is already hardware +X,-X,+Y,-Y,+Z,-Z order.
         * Each face has a full mip chain, padded independently to128bytes. */
        if(!n3ds_engine_cache_read(bitmap->pixels_offset+face*layout.stride+layout.skip,layout.bytes,source)) goto done;
        unsigned int last_block=~0u;byte block_rgba[64];
        for(unsigned int y=0;y<layout.target;++y) for(unsigned int x=0;x<layout.target;++x) {
            unsigned int sx=x*layout.side/layout.target,sy=y*layout.side/layout.target;
            byte *out=rgba+((face*layout.target+y)*layout.target+x)*4;
            if(raw) {
                long swizzled[2];bitmap_swizzle_vector2d(layout.side,layout.side,sx,sy,swizzled);
                unsigned int color=n3ds_bitmap_decode_pixel(source+(swizzled[0]|swizzled[1])*pixel,bitmap->format);
                out[0]=color>>24;out[1]=color>>16;out[2]=color>>8;out[3]=color;
            } else {
                unsigned int index=(sy/4)*((layout.side+3)/4)+sx/4;
                if(index!=last_block) {
                    if(halo_s3tc_decode(bitmap->format==14?0x0c:bitmap->format==15?0x0e:0x0f,
                        source+index*block_bytes,block_bytes,4,4,block_rgba,sizeof(block_rgba),16)) goto done;
                    last_block=index;
                }
                memcpy(out,block_rgba+((sy%4)*4+sx%4)*4,4);
            }
        }
    }
    texture_scratch_free(source,source_linear);source=NULL;source_linear=FALSE;
    resource=n3ds_gpu_texture_create_cube(rgba,layout.target);if(!resource) goto done;
    n3ds_gpu_texture_publish_immutable(resource);
    unsigned int slot;for(slot=0;slot<NATIVE_TEXTURE_SLOTS && entries[slot].bitmap;++slot) {}
    assert(slot<NATIVE_TEXTURE_SLOTS);
    entries[slot]=(struct native_texture_entry){bitmap,resource,output_bytes,texture_frame};
    entries[slot].priority=(unsigned char)texture_priority_bitmap(bitmap);
    bitmap->hardware_format=resource;bitmap->cache_block_index=slot;bitmap->base_address=NULL;
    texture_bytes+=output_bytes;++texture_count;
    {char message[192];snprintf(message,sizeof(message),"NATIVE CUBE TEXTURE: tag=%08lx format=%d side=%u mip=%u face_stride=%u native=%u bytes=%u",bitmap->tag_index,bitmap->format,layout.side,layout.level,layout.stride,layout.target,output_bytes);n3ds_log(message);}
done:
    texture_scratch_free(source,source_linear);texture_scratch_free(rgba,rgba_linear);return resource;
}
#ifdef HALO_N3DS_TEXTURE_PRESSURE_TEST
static int texture_pressure_tests(void)
{
    extern int n3ds_gpu_frame_begin(void);
    extern void n3ds_gpu_present(void);
    struct bitmap_data bitmaps[64]={0};
    enum { image_bytes=128*128*4 };
    unsigned int *pixels=(malloc)(image_bytes),saved_frame=texture_frame;
    void *saved[3];int active=0,result=1;
    if(texture_count || texture_bytes || !pixels) {free(pixels);return 1;}
    for(unsigned int i=0;i<3;++i) saved[i]=n3ds_gpu_texture_bound(i);
    texture_frame=100;
#define PRESSURE_CHECK(x) do {if(!(x)) {n3ds_log("TEXTURE PRESSURE FAIL: " #x);goto done;} } while(0)
    for(unsigned int i=0;i<64;++i) {
        for(unsigned int p=0;p<128*128;++p) pixels[p]=0x112233ffu+i*0x01000000u;
        void *resource=n3ds_gpu_texture_create(pixels,128,128);PRESSURE_CHECK(resource);
        entries[i]=(struct native_texture_entry){bitmaps+i,resource,image_bytes,90};
        bitmaps[i].hardware_format=resource;bitmaps[i].cache_block_index=i;
        ++texture_count;texture_bytes+=image_bytes;
    }
    for(unsigned int i=0;i<3;++i) PRESSURE_CHECK(n3ds_gpu_texture_bind(i,entries[i].resource));
    entries[3].last_used=100;entries[4].last_used=99;entries[5].last_used=98;
    PRESSURE_CHECK(n3ds_gpu_frame_begin());active=1;
    PRESSURE_CHECK(texture_make_room(image_bytes));
    PRESSURE_CHECK(texture_count==63 && texture_bytes==63*image_bytes && !entries[6].bitmap);
    PRESSURE_CHECK(!bitmaps[6].hardware_format && bitmaps[6].cache_block_index==NONE);
    for(unsigned int i=0;i<6;++i) PRESSURE_CHECK(entries[i].resource==bitmaps[i].hardware_format);
    for(unsigned int i=0;i<64;++i) if(entries[i].bitmap) entries[i].last_used=texture_frame;
    PRESSURE_CHECK(!texture_make_room(2*image_bytes) && texture_count==63);
    n3ds_gpu_present();active=0;
    entries[7].last_used=90;
    entries[8].last_used=89;entries[8].priority=1;
    PRESSURE_CHECK(texture_make_room(2*image_bytes) && texture_count==62 &&
        !entries[7].bitmap && entries[8].bitmap);
    result=0;
done:
    if(active) n3ds_gpu_present();
    if(!n3ds_gpu_texture_barrier()) abort();
    for(unsigned int i=0;i<3;++i) n3ds_gpu_texture_bind(i,saved[i]);
    texture_cache_flush();texture_frame=saved_frame;free(pixels);
    if(!result) n3ds_log("PASS: texture pressure: 4 MiB full cache, synchronous admission, bound/recent protection, active-frame rejection and fenced out-of-frame eviction");
#undef PRESSURE_CHECK
    return result;
}
#endif
int n3ds_engine_cube_layout_tests(void)
{
#ifdef HALO_N3DS_TEXTURE_PRESSURE_TEST
    if(texture_pressure_tests()) return 1;
#endif
    struct bitmap_data b={.signature='bitm',.width=64,.height=64,.depth=1,.type=2,.format=14,
        .flags=0x83,.mipmap_count=6,.pixels_offset=2048,.pixels_size=16896};
    struct native_cube_layout r;
    if(!cube_layout(&b,32,&r) || r.side!=32 || r.level!=1 || r.skip!=2048 || r.bytes!=512 || r.stride!=2816 || r.total!=16896) return 1;
    b.format=11;b.flags=0x89;b.pixels_size=131328;
    if(!cube_layout(&b,32,&r) || r.side!=32 || r.skip!=16384 || r.bytes!=4096 || r.stride!=21888 || r.total!=131328) return 1;
    --b.pixels_size;if(cube_layout(&b,32,&r)) return 1;++b.pixels_size;
    b.height=32;if(cube_layout(&b,32,&r)) return 1;b.height=64;
    b.type=0;if(cube_layout(&b,32,&r)) return 1;b.type=2;
    b.pixels_offset=0x7fffffff;if(cube_layout(&b,32,&r)) return 1;
    n3ds_log("PASS: native cube mip layout: compressed4x4/raw1x1 tails,128byte face alignment, truncated/range/type rejection");return 0;
}

static void *load_bitmap_now(struct bitmap_data *bitmap, boolean block, boolean load)
{
    unsigned int i, width, height, target_width, target_height, level, skip, bytes, block_bytes, x, y, output_bytes, allocated_bytes;
    unsigned int hash = 2166136261U;
    unsigned int resolution=texture_resolution,priority=0,promotion_levels=0;
    unsigned int display_resolution=0;
#ifndef HALO_N3DS_MENU_TEXTURE_BASELINE
    /* UI-map assets have their own 8 MiB cache. Improve their source texels
     * without changing world resolution, gameplay assets, or render passes. */
    extern int n3ds_input_platform_original_model(void);
    if(menu_cache()) resolution=MAX(resolution,n3ds_input_platform_original_model()?64:128);
#endif
    byte *compressed = NULL, *rgba = NULL;
    unsigned int *tiled = NULL;
    boolean compressed_linear=FALSE,rgba_linear=FALSE,tiled_linear=FALSE;
    int lightmap=0;
    void *resource = NULL;
    boolean raw=bitmap && ((bitmap->format>=0 && bitmap->format<=3) || bitmap->format==6 ||
        (bitmap->format>=8 && bitmap->format<=11) || bitmap->format==17);
    int ui_texture=0;
    unsigned int pixel_stride=bitmap && (bitmap->format<=2 || bitmap->format==17)?1:bitmap && bitmap->format>=10?4:2;
    int pc_bitmap=0,pc_world=0;
#ifdef HALO_N3DS_EXPERIMENTAL_PC_UI
    extern int n3ds_pc_tags_active(void);
    extern int n3ds_pc_overlay_contains(const void *, unsigned long);
    pc_world=n3ds_pc_tags_active();
    pc_bitmap=pc_world ||
        n3ds_pc_overlay_contains(bitmap,bitmap?sizeof(*bitmap):0);
#endif
    if(!menu_cache() && !pc_world && !n3ds_input_platform_original_model())resolution=64;
    assert(load || !block);
    if (!initialized || !opened) return NULL;
    resource=cached_bitmap_resource(bitmap);if(resource) return resource;
    if(!owns_bitmap(bitmap)) return NULL;
    /* Interface artwork controls legibility independently of world detail.
     * Only menu headings/logo need the larger bound; other assets retain
     * their existing reductions and all remain within the cache budget. */
    {
        const struct n3ds_cache_view *view=n3ds_engine_cache_view(0);
        struct cache_file_tag_instance *tag=n3ds_cache_tag(view,bitmap->tag_index,BITMAP_GROUP_TAG);
        const struct bitmap_group *group=n3ds_cache_resolve(view,tag->base_address,sizeof(*group));
        lightmap=group->usage==4 && bitmap->format==6 && bitmap->type==0;
        priority=texture_priority_name(tag->name);
        ui_texture=menu_cache() || !strncmp(tag->name,"ui\\",3);
#ifdef HALO_N3DS_NEAR_WORLD_WIDTH
        if(pc_world && !n3ds_input_platform_original_model() &&
           !strcmp(tag->name,"levels\\test\\timberland\\bitmaps\\timberland_ground"))
            resolution=texture_frame<near_downgrade_until?128:HALO_N3DS_NEAR_WORLD_WIDTH;
#ifdef HALO_N3DS_SMOOTH_NEAR_TEXTURE
        if(pc_world && !n3ds_input_platform_original_model() &&
           !strcmp(tag->name,"levels\\test\\timberland\\bitmaps\\timberland_ground") &&
           texture_frame>=near_downgrade_until)
            promotion_levels=HALO_N3DS_NEAR_WORLD_WIDTH==512?2:1;
#endif
#endif
#ifndef HALO_N3DS_DISPLAY_TEXTURE_BASELINE
        if(bitmap->type==0 && group->type==0 && group->usage!=2 && !lightmap)
            display_resolution=display_texture_resolution(tag->name,n3ds_input_platform_original_model());
        resolution=MAX(resolution,display_resolution);
#endif
        /* HUD requests are deferred to the next frame, outside HUD begin/end.
         * The original asset namespace identifies those atlases persistently. */
        /* World reductions must not shrink menu labels, buttons or pause UI. */
        if(!strncmp(tag->name,"ui\\",3) && resolution<64) resolution=64;
#ifndef HALO_N3DS_MENU_TEXTURE_BASELINE
        if(!strncmp(tag->name,"ui\\shell\\",9) && resolution<128) resolution=128;
#endif
        if(group->type==4 || !strncmp(tag->name,"ui\\hud\\",7)) resolution=128;
        if(menu_cache() && !strncmp(tag->name,"ui\\shell\\",9)) {
            /* Match the256pixel composited heading width rather than keeping
             * twice as many horizontal samples for every retained page. */
            if(strstr(tag->name,"\\header_") ||
               !strncmp(tag->name,"ui\\shell\\main_menu\\menu_",24)) {
                resolution=256;
#ifndef HALO_N3DS_MENU_TEXTURE_BASELINE
                if(!n3ds_input_platform_original_model())resolution=512;
#endif
            }
            else if(!strcmp(tag->name,"ui\\shell\\main_menu\\halo_logo")) resolution=512;
        }
    }
    for (i = 0; i < NATIVE_TEXTURE_SLOTS; ++i)
        if (entries[i].bitmap == bitmap) {entries[i].last_used=texture_frame;return entries[i].resource;}
    if (!load) return NULL;
    if(bitmap->type==2) return load_cube_now(bitmap);
    int invalid_layout=raw ? (!(bitmap->flags&8) || (bitmap->flags&(2|16))) :
        ((bitmap->flags&8) || bitmap->format<14 || bitmap->format>16);
#ifdef HALO_N3DS_EXPERIMENTAL_PC_UI
    if (pc_bitmap) invalid_layout=raw ? !!(bitmap->flags&(2|8|16)) :
        (!(bitmap->flags&2) || (bitmap->flags&(8|16)) ||
            bitmap->format<14 || bitmap->format>16);
#endif
    int maximum_mips=10;
#ifdef HALO_N3DS_EXPERIMENTAL_PC_UI
    if (pc_bitmap) maximum_mips=11;
#endif
    if (bitmap->signature != 'bitm' || !(bitmap->flags & 0x80) ||
        (!!(bitmap->flags&4)!=(bitmap->format==17)) ||
        invalid_layout ||
        bitmap->type != 0 || bitmap->depth != 1 ||
        bitmap->width < 4 || bitmap->height < 4 || bitmap->width > 2048 || bitmap->height > 2048 ||
        bitmap->mipmap_count < 0 || bitmap->mipmap_count > maximum_mips ||
        bitmap->pixels_size <= 0) return NULL;
    width = bitmap->width; height = bitmap->height;
    if ((width & (width-1)) || (height & (height-1))) return NULL;
    block_bytes = bitmap->format == 14 ? 8 : 16;
    level = skip = 0;
    while ((width > resolution || height > resolution) && width >= 16 && height >= 16 && level < (unsigned)bitmap->mipmap_count) {
        skip += raw ? width*height*pixel_stride : ((width+3)/4)*((height+3)/4)*block_bytes;
        width >>= 1; height >>= 1; ++level;
    }
    /* Retail Halo's inner-ring image is 2048x128, with smaller mip levels.
     * Apply the CPU decode bound after selecting a mip, not to the original
     * image dimensions. No larger PICA texture or decode buffer is needed. */
    if(width>1024 || height>1024) return NULL;
    /* Original menu solid fills are 4x4; its gradient is 4x512. Expand
     * only the short axis to PICA's eight-texel minimum, preserving UVs. */
    target_width = MAX(8,MIN(width,resolution));
    target_height = MAX(8,MIN(height,resolution));
    output_bytes = target_width*target_height*4;
    int two_mips=pc_world && !menu_cache() && !lightmap &&
        texture_resolution>=128 && target_width>=16 && target_height>=16;
    int compact_16=!ui_texture && (bitmap->format==6 || bitmap->format==8 || bitmap->format==10 ||
        bitmap->format==14 || bitmap->format==17);
    unsigned int mip_levels=0;
    if(promotion_levels==2) mip_levels=2;
    else if(two_mips) mip_levels=1;
    else if(!ui_texture && !lightmap && target_width>=16 && target_height>=16) {
        while((target_width>>mip_levels)>=16 && (target_height>>mip_levels)>=16) ++mip_levels;
    }
    unsigned int base_gpu_bytes=target_width*target_height*(compact_16?2u:4u);
    allocated_bytes=0;
    for(unsigned int ml=0;ml<=mip_levels;++ml) allocated_bytes+=base_gpu_bytes>>(2*ml);
    if (!texture_make_room(allocated_bytes)) return NULL;
    bytes = raw ? width*height*pixel_stride : ((width+3)/4)*((height+3)/4)*block_bytes;
    if (skip > (unsigned)bitmap->pixels_size || bytes > (unsigned)bitmap->pixels_size-skip ||
        bitmap->pixels_offset < 2048 || (unsigned)bitmap->pixels_offset > 0x7fffffffU-skip) return NULL;
    tiled=texture_scratch(output_bytes,&tiled_linear);
    if(!tiled) goto done;
    long long stamp=n3ds_engine_ticks(),next;
    /* Older .ntx archives used nearest sampling of atlas padding. Decode only
     * lightmaps again; existing assets and other cached textures remain valid. */
    int archived=!lightmap &&
#ifdef HALO_N3DS_EXPERIMENTAL_PC_UI
        !pc_bitmap &&
#endif
        texture_archive_read(bitmap,resolution,bitmap->pixels_offset+skip,bytes,target_width,target_height,tiled);
    next=n3ds_engine_ticks();idle_ticks[2]+=next-stamp;stamp=next;
#ifdef HALO_N3DS_ARCHIVE_VERIFY
    byte *archive_reference=NULL;
    if(archived) {archive_reference=malloc(output_bytes);memcpy(archive_reference,tiled,output_bytes);archived=0;}
#endif
    if(!archived) {
    int sampled=!raw && (target_width<width || target_height<height);
    compressed=texture_scratch(bytes,&compressed_linear);
    if(!raw && !sampled) rgba=texture_scratch(width*height*4,&rgba_linear);
    if (!compressed || (!raw && !sampled && !rgba) || !tiled) goto done;
    if (!n3ds_engine_cache_read(bitmap->pixels_offset+skip, bytes, compressed)) goto done;
    next=n3ds_engine_ticks();idle_ticks[2]+=next-stamp;stamp=next;
    if(raw) {
        if(lightmap) {
            boolean distance_linear;unsigned short *distance=texture_scratch(target_width*target_height*sizeof(*distance),&distance_linear);
            if(!distance) goto done;
            int ok=lightmap_reduce(compressed,bytes,width,height,target_width,target_height,tiled,distance,pc_bitmap);
            texture_scratch_free(distance,distance_linear);if(!ok) goto done;
        } else {
            int decoded;
#ifdef HALO_N3DS_EXPERIMENTAL_PC_UI
            if (pc_bitmap) decoded=sampled_pc_raw_texture(compressed,bytes,bitmap->format,width,height,target_width,target_height,tiled,output_bytes);
            else
#endif
                decoded=sampled_raw_texture(compressed,bytes,bitmap->format,width,height,target_width,target_height,tiled,output_bytes);
            if (!decoded) goto done;
        }
    } else if(sampled) {
        if(!sampled_dxt_texture(compressed,bytes,bitmap->format,width,height,target_width,target_height,tiled)) goto done;
    } else if(halo_s3tc_decode(bitmap->format == 14 ? 0x0c : bitmap->format == 15 ? 0x0e : 0x0f,
            compressed, bytes, width, height, rgba, width*height*4, width*4)) goto done;
    next=n3ds_engine_ticks();idle_ticks[3]+=next-stamp;stamp=next;
    if(!raw && !sampled) for (y = 0; y < target_height; ++y) for (x = 0; x < target_width; ++x) {
        static const unsigned int spread[8] = {0,1,4,5,16,17,20,21};
        /* Halo image rows start at v=0; PICA samples from the opposite edge. */
        unsigned int native_y = target_height-1-y;
        unsigned int offset = ((native_y/8)*(target_width/8)+x/8)*64+spread[x&7]+2*spread[native_y&7];
        const byte *pixel = rgba + ((y*height/target_height)*width+x*width/target_width)*4;
        tiled[offset] = (unsigned)pixel[0]<<24 | (unsigned)pixel[1]<<16 | (unsigned)pixel[2]<<8 | pixel[3];
    }
    next=n3ds_engine_ticks();idle_ticks[4]+=next-stamp;stamp=next;
    }
#ifdef HALO_N3DS_ARCHIVE_VERIFY
    if(archive_reference) {assert(!memcmp(archive_reference,tiled,output_bytes));free(archive_reference);}
#endif
    /* Decoder input and full-size RGBA are dead now. Returning them before
     * C3D_TexInit avoids holding both decode scratch and final GPU storage. */
    texture_scratch_free(compressed,compressed_linear);compressed=NULL;compressed_linear=FALSE;
    texture_scratch_free(rgba,rgba_linear);rgba=NULL;rgba_linear=FALSE;
    int format_kind=0;
    if(compact_16) {
        if(bitmap->format==8) format_kind=2;
        else if(bitmap->format==14) {
            format_kind=1;
            unsigned int texel_count=target_width*target_height;
            for(unsigned int t=0;t<texel_count;++t) if((tiled[t]&255u)<255u) {format_kind=2;break;}
        } else format_kind=1;
    }
    if(promotion_levels==2)
        resource=n3ds_gpu_texture_create_mips(tiled,target_width,target_height,2);
    else if(!ui_texture && (format_kind || mip_levels))
        resource=n3ds_gpu_texture_create_world(tiled,target_width,target_height,format_kind,mip_levels,format_kind>0,two_mips);
    else
        resource=n3ds_gpu_texture_create(tiled,target_width,target_height);
    if (!resource) goto done;
#ifdef HALO_N3DS_SMOOTH_NEAR_TEXTURE
    if(promotion_levels) assert(n3ds_gpu_texture_set_lod_bias(resource,(float)promotion_levels));
#endif
    if (!format_kind && !n3ds_gpu_texture_in_vram(resource)) {
        for (i = 0; i < output_bytes; ++i) hash = (hash ^ ((byte *)tiled)[i])*16777619U;
        /* Verify the published PICA allocation contains exactly the converted bytes. */
        if (n3ds_gpu_texture_checksum(resource) != hash) { n3ds_gpu_texture_destroy(resource); resource = NULL; goto done; }
    }
    /* Cached map texels are read-only; mutable font/bitmap owners never publish. */
    n3ds_gpu_texture_publish_immutable(resource);
    for (i = 0; i < NATIVE_TEXTURE_SLOTS && entries[i].bitmap; ++i) {}
    entries[i].bitmap = bitmap; entries[i].resource = resource;entries[i].last_used=texture_frame;
    entries[i].bytes = allocated_bytes;entries[i].priority=priority;
    entries[i].promotion_levels=promotion_levels;entries[i].promotion_frame=texture_frame;
    bitmap->hardware_format = resource; bitmap->cache_block_index = i;
    /* base_address remains NULL: native tiled RGBA is not Xbox CPU pixel data. */
    bitmap->base_address = NULL;
    texture_bytes += allocated_bytes; ++texture_count;
    if(display_resolution) {
        const struct n3ds_cache_view *view=n3ds_engine_cache_view(0);
        struct cache_file_tag_instance *tag=n3ds_cache_tag(view,bitmap->tag_index,BITMAP_GROUP_TAG);
        char message[200];snprintf(message,sizeof(message),"DISPLAY TEXTURE: %.130s native=%ux%u cache_bytes=%u",tag->name,target_width,target_height,texture_bytes);n3ds_log(message);
    }
#ifdef HALO_N3DS_NEAR_WORLD_WIDTH
    if(pc_world && bitmap->type==0) {
        const struct n3ds_cache_view *view=n3ds_engine_cache_view(0);
        struct cache_file_tag_instance *tag=n3ds_cache_tag(view,bitmap->tag_index,BITMAP_GROUP_TAG);
        if(tag && !strcmp(tag->name,"levels\\test\\timberland\\bitmaps\\timberland_ground")) {
            char message[190];snprintf(message,sizeof(message),"NEAR WORLD TEXTURE: %.110s native=%ux%u cache=%u cooldown=%d",
                tag->name,target_width,target_height,texture_bytes,texture_frame<near_downgrade_until);
            n3ds_log(message);
        }
    }
#endif
    idle_ticks[5]+=n3ds_engine_ticks()-stamp;
    if(raw) {
        char message[192];snprintf(message,sizeof(message),"NATIVE RAW TEXTURE: tag=%08lx format=%d level=%u source=%ux%u native=%ux%u bytes=%u hash=%08x",bitmap->tag_index,bitmap->format,level,width,height,target_width,target_height,output_bytes,hash);n3ds_log(message);
    }
done:
    texture_scratch_free(tiled,tiled_linear);texture_scratch_free(rgba,rgba_linear);texture_scratch_free(compressed,compressed_linear);
    return resource;
}

/* Kevin Boggs: n3ds_engine_texture_prewarm_hud - New3DS integration. */
void n3ds_engine_texture_prewarm_hud(void)
{
    const struct n3ds_cache_view *view=n3ds_engine_cache_view(0);
    unsigned int generation=n3ds_engine_tag_generation();
    extern int n3ds_gpu_frame_active(void);
    if(!initialized || !opened || n3ds_input_platform_original_model() ||
       !view || !view->tags || !view->tag_header || !view->instances ||
       !strcmp(view->header.name,"ui") || n3ds_gpu_frame_active() ||
       hud_prewarm_tag_generation==generation) return;
    hud_prewarm_tag_generation=generation;
    unsigned int loaded=0,failed=0,before=texture_bytes;
    for(long i=0;i<view->tag_header->tag_count;++i) {
        struct cache_file_tag_instance *tag=view->instances+i;
        if((unsigned long)tag->group_tag!=BITMAP_GROUP_TAG ||
           !prewarm_hud_name(tag->name)) continue;
        struct bitmap_group *group=n3ds_cache_resolve(view,tag->base_address,sizeof(*group));
        if(!group || group->bitmaps.count<=0 || group->bitmaps.count>16) {++failed;continue;}
        struct bitmap_data *bitmaps=n3ds_cache_resolve(view,group->bitmaps.address,
            group->bitmaps.count*sizeof(*bitmaps));
        if(!bitmaps) {++failed;continue;}
        for(long image=0;image<group->bitmaps.count;++image)
            if(load_bitmap_now(bitmaps+image,TRUE,TRUE)) ++loaded;else ++failed;
    }
    char message[128];snprintf(message,sizeof(message),
        "HUD PREWARM: images=%u failed=%u added_kib=%u cache_kib=%u",
        loaded,failed,(texture_bytes>before?texture_bytes-before:0)/1024,texture_bytes/1024);
    n3ds_log(message);
}

/* Kevin Boggs: prewarm_group_bitmaps */
static unsigned int prewarm_group_bitmaps(const struct n3ds_cache_view *view,const struct cache_file_tag_instance *tag,unsigned int max_slots,unsigned int max_bytes,int allow_lightmaps)
{
    if(!tag || texture_count>=max_slots || texture_bytes>=max_bytes) return 0;
    struct bitmap_group *group=n3ds_cache_resolve(view,tag->base_address,sizeof(*group));
    if(!group || group->bitmaps.count<=0 || group->bitmaps.count>64) return 0;
    if(!allow_lightmaps && group->usage==4) return 0;
    struct bitmap_data *bitmaps=n3ds_cache_resolve(view,group->bitmaps.address,
        group->bitmaps.count*sizeof(*bitmaps));
    if(!bitmaps) return 0;
    unsigned int loaded=0;
    for(long image=0;image<group->bitmaps.count;++image) {
        if(texture_count>=max_slots || texture_bytes>=max_bytes) break;
        if(bitmaps[image].type!=0) continue;
        if(cached_bitmap_resource(bitmaps+image)) continue;
        if(load_bitmap_now(bitmaps+image,TRUE,TRUE)) ++loaded;
    }
    return loaded;
}

/* Kevin Boggs: n3ds_engine_texture_prewarm_bsp */
void n3ds_engine_texture_prewarm_bsp(long lightmap_group_index)
{
#ifdef HALO_N3DS_TEXTURE_PRESSURE_TEST
    (void)lightmap_group_index;
    return;
#else
    const struct n3ds_cache_view *view=n3ds_engine_cache_view(0);
    unsigned int generation=n3ds_engine_tag_generation();
    extern int n3ds_gpu_frame_active(void);
    if(!initialized || !opened || n3ds_input_platform_original_model() ||
       !view || !view->tags || !view->tag_header || !view->instances ||
       !strcmp(view->header.name,"ui") || n3ds_gpu_frame_active()) return;
    static unsigned int prewarm_combat_generation;
    static long prewarm_lightmap_group=NONE;
    static unsigned int prewarm_lightmap_generation;
    unsigned int max_slots=600u,max_bytes=6u*1024u*1024u;
    unsigned int before=texture_bytes,loaded=0;
    if(lightmap_group_index!=NONE &&
       (prewarm_lightmap_group!=lightmap_group_index || prewarm_lightmap_generation!=generation)) {
        prewarm_lightmap_group=lightmap_group_index;
        prewarm_lightmap_generation=generation;
        struct cache_file_tag_instance *lm_tag=n3ds_cache_tag(view,lightmap_group_index,BITMAP_GROUP_TAG);
        loaded+=prewarm_group_bitmaps(view,lm_tag,max_slots,max_bytes,1);
    }
    if(prewarm_combat_generation!=generation) {
        prewarm_combat_generation=generation;
        char map_prefix[48];
        snprintf(map_prefix,sizeof(map_prefix),"levels\\%s\\",view->header.name);
        size_t map_prefix_len=strlen(map_prefix);
        for(int pass=0;pass<2;++pass) {
            for(long i=0;i<view->tag_header->tag_count;++i) {
                if(texture_count>=max_slots || texture_bytes>=max_bytes) break;
                struct cache_file_tag_instance *tag=view->instances+i;
                if((unsigned long)tag->group_tag!=BITMAP_GROUP_TAG || !tag->name) continue;
                int match=pass==0 ?
                    (!strncmp(tag->name,map_prefix,map_prefix_len) ||
                     !strncmp(tag->name,"weapons\\",8) ||
                     !strncmp(tag->name,"characters\\",11) ||
                     !strncmp(tag->name,"vehicles\\",9) ||
                     !strncmp(tag->name,"effects\\",8)) :
                    (!strncmp(tag->name,"levels\\",7) ||
                     !strncmp(tag->name,"scenery\\",8) ||
                     !strncmp(tag->name,"bitmaps\\",8));
                if(match) loaded+=prewarm_group_bitmaps(view,tag,max_slots,max_bytes,0);
            }
        }
    }
    if(loaded) {
        char message[144];snprintf(message,sizeof(message),
            "BSP PREWARM: images=%u added_kib=%u cache_slots=%u cache_kib=%u",
            loaded,(texture_bytes>before?texture_bytes-before:0)/1024,texture_count,texture_bytes/1024);
        n3ds_log(message);
    }
#endif
}

void *_texture_cache_bitmap_get_hardware_format(struct bitmap_data *bitmap, boolean block, boolean load)
{
    unsigned int i;
    void *resource;
    assert(load || !block);
    /* Warm map textures already carry an owner-checked native slot. Resolve
     * that O(1) hit before searching the unrelated64-slot mutable/font atlas
     * table. Dynamic bitmaps still work while the map cache is closed. */
    resource=initialized && opened?cached_bitmap_resource(bitmap):NULL;
    if(resource) return resource;
    resource=n3ds_dynamic_bitmap_resource(bitmap);
    if(resource) return resource;
    if (!initialized || !opened) return NULL;
    if(!owns_bitmap(bitmap)) return NULL;
    resource = load_bitmap_now(bitmap, FALSE, FALSE);
    if (resource || !load) return resource;
    for (i = 0; i < NATIVE_TEXTURE_SLOTS; ++i) if (pending[i] == bitmap) {
        if (!block) {pending_seen[i]=texture_frame;return NULL;}
        pending[i] = NULL;
        break;
    }
    if (block) return load_bitmap_now(bitmap, TRUE, TRUE);
    for (i = 0; i < NATIVE_TEXTURE_SLOTS; ++i) if (!pending[i]) {
        pending[i] = bitmap;pending_seen[i]=texture_frame;pending_order[i]=++request_sequence;
        pending_priority[i]=(unsigned char)texture_priority_bitmap(bitmap);
        break;
    }
    return NULL;
}

void texture_cache_bitmap_delete(struct bitmap_data *bitmap)
{
    unsigned int i;
    if(!bitmap) return;
    for(i=0;i<NATIVE_TEXTURE_SLOTS;++i) if(pending[i]==bitmap) pending[i]=NULL;
    for(i=0;i<NATIVE_TEXTURE_SLOTS;++i) if(entries[i].bitmap==bitmap) {
        assert(n3ds_gpu_texture_barrier());
        n3ds_gpu_texture_destroy(entries[i].resource);
        texture_bytes-=entries[i].bytes; --texture_count;
        memset(&entries[i],0,sizeof(entries[i]));
        bitmap->hardware_format=NULL;
        break;
    }
    if(bitmap->flags&0x80) {
        bitmap->flags&=~0x80; bitmap->cache_block_index=NONE; bitmap->base_address=NULL;
    }
}

int n3ds_engine_bitmap_bind_plasma(unsigned int stage,const struct bitmap_data *bitmap,unsigned int flags)
{
    if(stage!=2 || !bitmap || (flags&~15u)) return 0;
    void *source=texture_cache_bitmap_load((struct bitmap_data *)bitmap);if(!source) return 0;
    unsigned int total=texture_total_budget();
    if(texture_bytes>total) return 0;
    void *variant=n3ds_gpu_texture_plasma(source,total-texture_bytes);
    return variant && n3ds_gpu_texture_prepare_bind(stage,variant,flags);
}
