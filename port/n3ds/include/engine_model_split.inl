/* New3DS integration additions by Kevin Boggs. */
/* Partition immutable models that exceed the 29-bone PICA200 uniform budget
 * (such as first-person hands with ~38 finger/arm bones) into a small number
 * of GPU-skinned sub-batches, each within NATIVE_GPU_MODEL_BONES. */
enum { SPLIT_MESH_SLOTS=16, SPLIT_MAX_CHUNKS=24 };
struct split_gpu_chunk {
    unsigned int vertex_offset,index_offset,index_count,bone_count;
    byte palette[NATIVE_GPU_MODEL_BONES];
};
static struct split_gpu_mesh {
    unsigned long long revision;
    const void *index_key;
    unsigned int index_count,total_vertices,chunk_count,max_bone;
    struct native_skin_vertex *vertices;
    unsigned short *indices;
    struct native_render_vertex *uploaded;
    unsigned long long uploaded_frame;
    const unsigned short *uploaded_indices;
    unsigned long long uploaded_indices_frame;
    struct split_gpu_chunk chunks[SPLIT_MAX_CHUNKS];
} split_meshes[SPLIT_MESH_SLOTS];
static unsigned int split_mesh_next,split_mesh_draws;

/* Kevin Boggs: split_mesh_release */
static void split_mesh_release(struct split_gpu_mesh *m)
{
    free(m->vertices);free(m->indices);memset(m,0,sizeof(*m));
}

/* Kevin Boggs: split_meshes_release */
static void split_meshes_release(void)
{
    for(unsigned int i=0;i<SPLIT_MESH_SLOTS;++i) split_mesh_release(split_meshes+i);
    split_mesh_next=0;split_mesh_draws=0;
}

/* Kevin Boggs: split_mesh_get */
static struct split_gpu_mesh *split_mesh_get(struct decoded_stream *s,const void *index_key,
    const unsigned short *draw_indices,unsigned int index_count)
{
    extern int n3ds_input_platform_original_model(void);
    if(!s || !s->valid || !s->immutable || !s->split_eligible || !index_key || !draw_indices ||
       !index_count || (index_count%3)!=0 || s->count>65535) return NULL;
    for(unsigned int i=0;i<SPLIT_MESH_SLOTS;++i) {
        struct split_gpu_mesh *m=split_meshes+i;
        if(m->revision==s->revision && m->index_key==index_key && m->index_count==index_count)
            return m->chunk_count?m:NULL;
    }
    int og_lean=n3ds_input_platform_original_model();
    unsigned int max_chunks=og_lean?SPLIT_MAX_CHUNKS:8u;
    if(og_lean) {
        /* Greedy best-fit chunk binning for Original 3DS: triangle strips on
         * two-handed first-person rigs (e.g. 38-bone cyborg FP hands) alternate
         * across left/right bones and defeat sequential chunk closing. Since
         * split_mesh only handles opaque depth-tested draws, bin triangles into
         * existing open chunks that fit their bones before opening a new chunk. */
        unsigned int tri_n=index_count/3;
        static byte og_tri_chunk[8192];
        static byte og_chunk_remap[SPLIT_MAX_CHUNKS][64];
        static unsigned int og_static_stamp[8192];
        if(tri_n<=8192) {
            struct split_gpu_chunk chunks[SPLIT_MAX_CHUNKS];
            memset(chunks,0,sizeof(chunks));
            memset(og_chunk_remap,255,sizeof(og_chunk_remap));
            unsigned int chunk_count=0,max_bone=0;
            int ok=1;
            for(unsigned int t=0;t<tri_n;++t) {
                unsigned short vi[3]={draw_indices[t*3],draw_indices[t*3+1],draw_indices[t*3+2]};
                byte tb[6];unsigned int tbc=0;
                for(int j=0;j<3;++j) {
                    if(vi[j]>=s->count){ok=0;break;}
                    const struct model_vertex_uncompressed *v=s->vertices+vi[j];
                    for(int k=0;k<2;++k) if(v->node_weights[k]) {
                        int raw_b=v->nodes[k];
                        if(raw_b<0 || raw_b>=64){ok=0;break;}
                        byte b=(byte)raw_b;
                        if(b>max_bone) max_bone=b;
                        int dup=0;for(unsigned int u=0;u<tbc;++u) if(tb[u]==b){dup=1;break;}
                        if(!dup) tb[tbc++]=b;
                    }
                    if(!ok) break;
                }
                if(!ok) break;
                int best_c=-1;unsigned int best_missing=99u;
                for(unsigned int c=0;c<chunk_count;++c) {
                    unsigned int missing=0;
                    for(unsigned int u=0;u<tbc;++u) if(og_chunk_remap[c][tb[u]]==255) ++missing;
                    if(chunks[c].bone_count+missing<=NATIVE_GPU_MODEL_BONES) {
                        if(missing==0){best_c=(int)c;best_missing=0;break;}
                        if(missing<best_missing){best_c=(int)c;best_missing=missing;}
                    }
                }
                if(best_c<0) {
                    if(chunk_count>=max_chunks || tbc>NATIVE_GPU_MODEL_BONES){ok=0;break;}
                    best_c=(int)chunk_count++;
                }
                for(unsigned int u=0;u<tbc;++u) {
                    byte b=tb[u];
                    if(og_chunk_remap[best_c][b]==255) {
                        unsigned int slot=chunks[best_c].bone_count++;
                        og_chunk_remap[best_c][b]=(byte)slot;
                        chunks[best_c].palette[slot]=b;
                    }
                }
                og_tri_chunk[t]=(byte)best_c;
                chunks[best_c].index_count+=3;
            }
            int use_static=(s->count<=8192);
            unsigned int *vert_stamp=ok?(use_static?og_static_stamp:(calloc)(s->count,sizeof(unsigned int))):NULL;
            if(!ok || !chunk_count || !vert_stamp) {
                if(!use_static) free(vert_stamp);
                struct split_gpu_mesh *fm=split_meshes+(split_mesh_next++%SPLIT_MESH_SLOTS);
                split_mesh_release(fm);
                fm->revision=s->revision;fm->index_key=index_key;fm->index_count=index_count;fm->chunk_count=0;
                return NULL;
            }
            memset(vert_stamp,0,s->count*sizeof(unsigned int));
            unsigned int p_total_verts=0,p_total_idx=0;
            for(unsigned int c=0;c<chunk_count && ok;++c) {
                chunks[c].vertex_offset=p_total_verts;
                chunks[c].index_offset=p_total_idx;
                p_total_idx+=chunks[c].index_count;
                unsigned int c_verts=0,stag=(c+1u)<<16;
                for(unsigned int t=0;t<tri_n;++t) {
                    if(og_tri_chunk[t]!=(byte)c) continue;
                    for(int j=0;j<3;++j) {
                        unsigned int idx=draw_indices[t*3+j];
                        if((vert_stamp[idx]&0xffff0000u)!=stag) {
                            vert_stamp[idx]=stag;++c_verts;++p_total_verts;
                        }
                    }
                }
                if(!c_verts || c_verts>65535) ok=0;
            }
            struct native_skin_vertex *compact_verts=(ok && p_total_verts)?(malloc)(p_total_verts*sizeof(*compact_verts)):NULL;
            unsigned short *out_indices=(ok && p_total_verts)?(malloc)(index_count*sizeof(*out_indices)):NULL;
            if(!ok || !p_total_verts || !compact_verts || !out_indices) {
                if(!use_static) free(vert_stamp);
                free(compact_verts);free(out_indices);
                if(!ok || !p_total_verts) {
                    struct split_gpu_mesh *fm=split_meshes+(split_mesh_next++%SPLIT_MESH_SLOTS);
                    split_mesh_release(fm);
                    fm->revision=s->revision;fm->index_key=index_key;fm->index_count=index_count;fm->chunk_count=0;
                }
                return NULL;
            }
            memset(vert_stamp,0,s->count*sizeof(unsigned int));
            unsigned int total_verts=0,out_idx=0;
            for(unsigned int c=0;c<chunk_count;++c) {
                unsigned int cur_verts=0,stag=(c+1u)<<16;
                const byte *cremap=og_chunk_remap[c];
                for(unsigned int t=0;t<tri_n;++t) {
                    if(og_tri_chunk[t]!=(byte)c) continue;
                    for(int j=0;j<3;++j) {
                        unsigned int idx=draw_indices[t*3+j],local_idx;
                        if((vert_stamp[idx]&0xffff0000u)!=stag) {
                            const struct model_vertex_uncompressed *v=s->vertices+idx;
                            struct native_skin_vertex *out=compact_verts+total_verts;
                            memcpy(out->position,&v->position,12);
                            memcpy(out->normal,&v->normal,12);
                            memcpy(out->uv,&v->texcoord,8);
                            for(int k=0;k<2;++k) {
                                out->bones[k]=v->node_weights[k]?cremap[v->nodes[k]]*3:0;
                                out->bones[k+2]=v->node_weights[k];
                            }
                            local_idx=cur_verts++;
                            ++total_verts;
                            vert_stamp[idx]=stag|local_idx;
                        } else {
                            local_idx=vert_stamp[idx]&0xffffu;
                        }
                        out_indices[out_idx++]=(unsigned short)local_idx;
                    }
                }
            }
            if(!use_static) free(vert_stamp);
            struct split_gpu_mesh *m=split_meshes+(split_mesh_next++%SPLIT_MESH_SLOTS);
            split_mesh_release(m);
            m->revision=s->revision;m->index_key=index_key;m->index_count=index_count;
            m->total_vertices=total_verts;m->chunk_count=chunk_count;m->max_bone=max_bone;
            m->vertices=compact_verts;m->indices=out_indices;
            memcpy(m->chunks,chunks,chunk_count*sizeof(*chunks));
            return m;
        }
    }
    static unsigned int og_static_stamp[4096];
    int use_static_stamp=(og_lean && s->count<=4096);
    unsigned int *vert_stamp=use_static_stamp?og_static_stamp:(calloc)(s->count,sizeof(unsigned int));
    unsigned int vert_cap=index_count;
    if(og_lean && vert_stamp) {
        /* Pre-count exact post-split vertices on Original 3DS so fragmented
         * campaign heaps never fail a 180+ KiB worst-case scratch malloc. */
        memset(vert_stamp,0,s->count*sizeof(unsigned int));
        byte pre_remap[64];memset(pre_remap,255,sizeof(pre_remap));
        unsigned int p_chunk=0,p_bones=0,p_chunk_idx_cnt=0,p_total_verts=0;
        unsigned int tri_n=index_count/3;int p_ok=1;
        for(unsigned int t=0;t<tri_n;++t) {
            unsigned short vi[3]={draw_indices[t*3],draw_indices[t*3+1],draw_indices[t*3+2]};
            byte tb[6];unsigned int tbc=0;
            for(int j=0;j<3;++j) {
                if(vi[j]>=s->count){p_ok=0;break;}
                const struct model_vertex_uncompressed *v=s->vertices+vi[j];
                for(int k=0;k<2;++k) if(v->node_weights[k]) {
                    byte b=(byte)v->nodes[k];
                    if(pre_remap[b]==255) {
                        int dup=0;for(unsigned int u=0;u<tbc;++u) if(tb[u]==b){dup=1;break;}
                        if(!dup) tb[tbc++]=b;
                    }
                }
            }
            if(!p_ok) break;
            if(p_bones+tbc>NATIVE_GPU_MODEL_BONES) {
                if(!p_chunk_idx_cnt || p_chunk+1>=max_chunks){p_ok=0;break;}
                ++p_chunk;memset(pre_remap,255,sizeof(pre_remap));p_bones=0;p_chunk_idx_cnt=0;tbc=0;
                for(int j=0;j<3;++j) {
                    const struct model_vertex_uncompressed *v=s->vertices+vi[j];
                    for(int k=0;k<2;++k) if(v->node_weights[k]) {
                        byte b=(byte)v->nodes[k];
                        int dup=0;for(unsigned int u=0;u<tbc;++u) if(tb[u]==b){dup=1;break;}
                        if(!dup) tb[tbc++]=b;
                    }
                }
                if(tbc>NATIVE_GPU_MODEL_BONES){p_ok=0;break;}
            }
            for(unsigned int u=0;u<tbc;++u) pre_remap[tb[u]]=(byte)p_bones++;
            unsigned int stag=(p_chunk+1u)<<16;
            for(int j=0;j<3;++j) if((vert_stamp[vi[j]]&0xffff0000u)!=stag) {
                vert_stamp[vi[j]]=stag;++p_total_verts;
            }
            p_chunk_idx_cnt+=3;
        }
        memset(vert_stamp,0,s->count*sizeof(unsigned int));
        if(!p_ok || !p_total_verts) {
            if(!use_static_stamp) free(vert_stamp);
            if(og_lean) {
                struct split_gpu_mesh *fm=split_meshes+(split_mesh_next++%SPLIT_MESH_SLOTS);
                split_mesh_release(fm);
                fm->revision=s->revision;fm->index_key=index_key;fm->index_count=index_count;fm->chunk_count=0;
            }
            return NULL;
        }
        vert_cap=p_total_verts;
    } else if(use_static_stamp) {
        memset(vert_stamp,0,s->count*sizeof(unsigned int));
    }
    struct native_skin_vertex *tmp_verts=(malloc)(vert_cap*sizeof(*tmp_verts));
    unsigned short *out_indices=(malloc)(index_count*sizeof(*out_indices));
    if(!vert_stamp || !tmp_verts || !out_indices) {
        if(!use_static_stamp) free(vert_stamp);
        free(tmp_verts);free(out_indices);
        if(og_lean) {
            struct split_gpu_mesh *fm=split_meshes+(split_mesh_next++%SPLIT_MESH_SLOTS);
            split_mesh_release(fm);
            fm->revision=s->revision;fm->index_key=index_key;fm->index_count=index_count;fm->chunk_count=0;
        }
        return NULL;
    }
    struct split_gpu_chunk chunks[SPLIT_MAX_CHUNKS];
    memset(chunks,0,sizeof(chunks));
    byte remap[64];memset(remap,255,sizeof(remap));
    unsigned int chunk_idx=0,cur_bones=0,cur_verts=0,total_verts=0,out_idx=0,max_bone=0;
    chunks[0].vertex_offset=0;chunks[0].index_offset=0;
    unsigned int tri_count=index_count/3;
    int ok=1;
    for(unsigned int t=0;t<tri_count;++t) {
        unsigned short vi[3]={draw_indices[t*3],draw_indices[t*3+1],draw_indices[t*3+2]};
        byte tri_bones[6];unsigned int tri_bone_count=0;
        for(int j=0;j<3;++j) {
            if(vi[j]>=s->count) {ok=0;break;}
            const struct model_vertex_uncompressed *v=s->vertices+vi[j];
            for(int k=0;k<2;++k) if(v->node_weights[k]) {
                byte b=(byte)v->nodes[k];
                if(b>max_bone) max_bone=b;
                if(remap[b]==255) {
                    int dup=0;
                    for(unsigned int u=0;u<tri_bone_count;++u) if(tri_bones[u]==b) {dup=1;break;}
                    if(!dup) tri_bones[tri_bone_count++]=b;
                }
            }
        }
        if(!ok) break;
        if(cur_bones+tri_bone_count>NATIVE_GPU_MODEL_BONES) {
            if(chunks[chunk_idx].index_count==0 || chunk_idx+1>=max_chunks) {ok=0;break;}
            chunks[chunk_idx].bone_count=cur_bones;
            ++chunk_idx;
            memset(remap,255,sizeof(remap));
            cur_bones=0;cur_verts=0;
            chunks[chunk_idx].vertex_offset=total_verts;
            chunks[chunk_idx].index_offset=out_idx;
            tri_bone_count=0;
            for(int j=0;j<3;++j) {
                const struct model_vertex_uncompressed *v=s->vertices+vi[j];
                for(int k=0;k<2;++k) if(v->node_weights[k]) {
                    byte b=(byte)v->nodes[k];
                    int dup=0;
                    for(unsigned int u=0;u<tri_bone_count;++u) if(tri_bones[u]==b) {dup=1;break;}
                    if(!dup) tri_bones[tri_bone_count++]=b;
                }
            }
            if(tri_bone_count>NATIVE_GPU_MODEL_BONES) {ok=0;break;}
        }
        for(unsigned int u=0;u<tri_bone_count;++u) {
            byte b=tri_bones[u];
            remap[b]=(byte)cur_bones;
            chunks[chunk_idx].palette[cur_bones++]=b;
        }
        unsigned int stamp_tag=(chunk_idx+1u)<<16;
        for(int j=0;j<3;++j) {
            unsigned int idx=vi[j];
            unsigned int local_idx;
            if((vert_stamp[idx]&0xffff0000u)!=stamp_tag) {
                if(cur_verts>=65535) {ok=0;break;}
                const struct model_vertex_uncompressed *v=s->vertices+idx;
                struct native_skin_vertex *out=tmp_verts+total_verts;
                memcpy(out->position,&v->position,12);
                memcpy(out->normal,&v->normal,12);
                memcpy(out->uv,&v->texcoord,8);
                for(int k=0;k<2;++k) {
                    out->bones[k]=v->node_weights[k]?remap[v->nodes[k]]*3:0;
                    out->bones[k+2]=v->node_weights[k];
                }
                local_idx=cur_verts++;
                ++total_verts;
                vert_stamp[idx]=stamp_tag|local_idx;
            } else {
                local_idx=vert_stamp[idx]&0xffffu;
            }
            out_indices[out_idx++]=(unsigned short)local_idx;
        }
        if(!ok) break;
        chunks[chunk_idx].index_count+=3;
    }
    if(!use_static_stamp) free(vert_stamp);
    if(!ok || !total_verts || !chunks[chunk_idx].index_count) {
        free(tmp_verts);free(out_indices);return NULL;
    }
    chunks[chunk_idx].bone_count=cur_bones;
    unsigned int chunk_count=chunk_idx+1;
    struct native_skin_vertex *compact_verts;
    if(og_lean && total_verts==vert_cap) {
        compact_verts=tmp_verts;
    } else {
        compact_verts=(malloc)(total_verts*sizeof(*compact_verts));
        if(!compact_verts) {free(tmp_verts);free(out_indices);return NULL;}
        memcpy(compact_verts,tmp_verts,total_verts*sizeof(*compact_verts));
        free(tmp_verts);
    }
    struct split_gpu_mesh *m=split_meshes+(split_mesh_next++%SPLIT_MESH_SLOTS);
    split_mesh_release(m);
    m->revision=s->revision;m->index_key=index_key;m->index_count=index_count;
    m->total_vertices=total_verts;m->chunk_count=chunk_count;m->max_bone=max_bone;
    m->vertices=compact_verts;m->indices=out_indices;
    memcpy(m->chunks,chunks,chunk_count*sizeof(*chunks));
    return m;
}

/* Kevin Boggs: split_mesh_upload_vertices */
static const struct native_skin_vertex *split_mesh_upload_vertices(struct decoded_stream *s,struct split_gpu_mesh *m)
{
    unsigned long long frame=n3ds_gpu_model_frame_serial();
    unsigned int bytes=m->total_vertices*sizeof(struct native_skin_vertex);
    void *resident=n3ds_gpu_model_resident_upload((unsigned int)(s-decoded_streams),s->revision,m->vertices,bytes);
    if(resident) return (const struct native_skin_vertex *)resident;
    if(m->uploaded && m->uploaded_frame==frame) return (const struct native_skin_vertex *)m->uploaded;
    struct native_render_vertex *gpu=n3ds_gpu_model_vertices_allocate((bytes+sizeof(*gpu)-1)/sizeof(*gpu));
    if(!gpu) return NULL;
    memcpy(gpu,m->vertices,bytes);n3ds_gpu_geometry_flush(gpu,bytes);
    m->uploaded=gpu;m->uploaded_frame=frame;
    return (const struct native_skin_vertex *)gpu;
}

/* Kevin Boggs: split_mesh_upload_indices */
static const unsigned short *split_mesh_upload_indices(struct split_gpu_mesh *m)
{
    if(!n3ds_gpu_frame_active()) return m->indices;
    unsigned long long frame=n3ds_gpu_model_frame_serial();
    if(!m->uploaded_indices || m->uploaded_indices_frame!=frame) {
        m->uploaded_indices=n3ds_gpu_indices_upload(m->indices,m->index_count);
        m->uploaded_indices_frame=frame;
    }
    return m->uploaded_indices?m->uploaded_indices:m->indices;
}
