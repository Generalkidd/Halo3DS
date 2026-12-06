/* New3DS integration additions by Kevin Boggs. */
/* Partition immutable models that exceed the 29-bone PICA200 uniform budget
 * (such as first-person hands with ~38 finger/arm bones) into a small number
 * of GPU-skinned sub-batches, each within NATIVE_GPU_MODEL_BONES. */
enum { SPLIT_MESH_SLOTS=16, SPLIT_MAX_CHUNKS=8 };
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
    if(!s || !s->valid || !s->immutable || !s->split_eligible || !index_key || !draw_indices ||
       !index_count || (index_count%3)!=0 || s->count>65535) return NULL;
    for(unsigned int i=0;i<SPLIT_MESH_SLOTS;++i) {
        struct split_gpu_mesh *m=split_meshes+i;
        if(m->revision==s->revision && m->index_key==index_key && m->index_count==index_count) return m;
    }
    unsigned int *vert_stamp=(calloc)(s->count,sizeof(unsigned int));
    struct native_skin_vertex *tmp_verts=(malloc)(index_count*sizeof(*tmp_verts));
    unsigned short *out_indices=(malloc)(index_count*sizeof(*out_indices));
    if(!vert_stamp || !tmp_verts || !out_indices) {
        free(vert_stamp);free(tmp_verts);free(out_indices);return NULL;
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
            if(chunks[chunk_idx].index_count==0 || chunk_idx+1>=SPLIT_MAX_CHUNKS) {ok=0;break;}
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
    free(vert_stamp);
    if(!ok || !total_verts || !chunks[chunk_idx].index_count) {
        free(tmp_verts);free(out_indices);return NULL;
    }
    chunks[chunk_idx].bone_count=cur_bones;
    unsigned int chunk_count=chunk_idx+1;
    struct native_skin_vertex *compact_verts=(malloc)(total_verts*sizeof(*compact_verts));
    if(!compact_verts) {free(tmp_verts);free(out_indices);return NULL;}
    memcpy(compact_verts,tmp_verts,total_verts*sizeof(*compact_verts));
    free(tmp_verts);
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
