/* New3DS integration additions by Kevin Boggs. */
/* Compile the immutable collision-node layout once per map. Each query still
 * reads current region permutations and poses, in the original node order.
 * This removes skeleton nodes that can never contribute a collision and
 * reuses derived inverse transforms only when all source bytes still match. */
enum { COLLISION_LAYOUT_SLOTS=32, COLLISION_LAYOUT_NODES=64 };
struct native_collision_node_bounds {
    real cx,cy,cz,r;
    byte valid;
};
static struct native_collision_layout {
    const struct collision_model *model;
    short count,nodes[COLLISION_LAYOUT_NODES];
    struct native_collision_node_bounds bounds[COLLISION_LAYOUT_NODES];
} collision_layouts[COLLISION_LAYOUT_SLOTS];
static unsigned int collision_layout_next,collision_layout_queries,collision_layout_skipped;
static struct native_collision_transform {
    const real_matrix4x3 *source;
    real_matrix4x3 value,inverse;
} *collision_transforms;
static unsigned int collision_transform_capacity,collision_transform_hits,collision_transform_misses;
static int collision_transform_attempted;

/* Kevin Boggs: native_collision_node_compute_bounds */
static void native_collision_node_compute_bounds(const struct collision_node *node,struct native_collision_node_bounds *out)
{
    out->valid=0;
    real minx=1e30f,miny=1e30f,minz=1e30f,maxx=-1e30f,maxy=-1e30f,maxz=-1e30f;
    int any=0;
    for(long b=0;b<node->bsps.count;++b) {
        const struct collision_bsp *bsp=TAG_BLOCK_GET_ELEMENT(&node->bsps,b,struct collision_bsp);
        if(bsp->bsp3d.nodes.count<=0 || bsp->vertices.count<=0)continue;
        for(long v=0;v<bsp->vertices.count;++v) {
            const struct collision_vertex *vert=TAG_BLOCK_GET_ELEMENT(&bsp->vertices,v,struct collision_vertex);
            real x=vert->point.x,y=vert->point.y,z=vert->point.z;
            if(!isfinite(x)||!isfinite(y)||!isfinite(z))return;
            if(x<minx)minx=x;if(x>maxx)maxx=x;
            if(y<miny)miny=y;if(y>maxy)maxy=y;
            if(z<minz)minz=z;if(z>maxz)maxz=z;
            any=1;
        }
    }
    if(!any)return;
    real cx=.5f*(minx+maxx),cy=.5f*(miny+maxy),cz=.5f*(minz+maxz);
    real max_r2=0.f;
    for(long b=0;b<node->bsps.count;++b) {
        const struct collision_bsp *bsp=TAG_BLOCK_GET_ELEMENT(&node->bsps,b,struct collision_bsp);
        if(bsp->bsp3d.nodes.count<=0 || bsp->vertices.count<=0)continue;
        for(long v=0;v<bsp->vertices.count;++v) {
            const struct collision_vertex *vert=TAG_BLOCK_GET_ELEMENT(&bsp->vertices,v,struct collision_vertex);
            real dx=vert->point.x-cx,dy=vert->point.y-cy,dz=vert->point.z-cz;
            real r2=dx*dx+dy*dy+dz*dz;
            if(r2>max_r2)max_r2=r2;
        }
    }
    real r=sqrtf(max_r2)+0.002f;
    if(!isfinite(r))return;
    out->cx=cx;out->cy=cy;out->cz=cz;out->r=r;out->valid=1;
}

/* Kevin Boggs: native_collision_node_reject_sphere */
static inline int native_collision_node_reject_sphere(const struct native_collision_node_bounds *b,
    const real_matrix4x3 *m,const real_point3d *center,real radius)
{
    if(!b || !b->valid)return 0;
    real s=m->scale;
    real wx=m->position.x+s*(m->forward.i*b->cx+m->left.i*b->cy+m->up.i*b->cz);
    real wy=m->position.y+s*(m->forward.j*b->cx+m->left.j*b->cy+m->up.j*b->cz);
    real wz=m->position.z+s*(m->forward.k*b->cx+m->left.k*b->cy+m->up.k*b->cz);
    real dx=wx-center->x,dy=wy-center->y,dz=wz-center->z;
    real limit=fabsf(s)*b->r+radius+0.002f;
    return dx*dx+dy*dy+dz*dz>limit*limit;
}

/* Kevin Boggs: native_collision_node_reject_vector */
static inline int native_collision_node_reject_vector(const struct native_collision_node_bounds *b,
    const real_matrix4x3 *m,const real_point3d *point,const real_vector3d *vector,real max_t)
{
    if(!b || !b->valid)return 0;
    real s=m->scale;
    real wx=m->position.x+s*(m->forward.i*b->cx+m->left.i*b->cy+m->up.i*b->cz);
    real wy=m->position.y+s*(m->forward.j*b->cx+m->left.j*b->cy+m->up.j*b->cz);
    real wz=m->position.z+s*(m->forward.k*b->cx+m->left.k*b->cy+m->up.k*b->cz);
    real r=fabsf(s)*b->r+0.002f;
    real dx=wx-point->x,dy=wy-point->y,dz=wz-point->z;
    real vx=vector->i,vy=vector->j,vz=vector->k;
    real v2=vx*vx+vy*vy+vz*vz;
    real t=0.f;
    if(v2>1e-12f) {
        real seg_max=max_t<1.f?max_t:1.f;
        if(seg_max<0.f)seg_max=0.f;
        t=(dx*vx+dy*vy+dz*vz)/v2;
        if(t<0.f)t=0.f;
        else if(t>seg_max)t=seg_max;
    }
    real ex=dx-vx*t,ey=dy-vy*t,ez=dz-vz*t;
    return ex*ex+ey*ey+ez*ez>r*r;
}

/* Kevin Boggs: native_collision_layout_get */
static const struct native_collision_layout *native_collision_layout_get(const struct collision_model *model)
{
#ifndef HALO_N3DS_COLLISION_LAYOUT
    return NULL;
#endif
    if(model->nodes.count<0 || model->nodes.count>COLLISION_LAYOUT_NODES)return NULL;
    ++collision_layout_queries;
    for(unsigned int i=0;i<COLLISION_LAYOUT_SLOTS;++i)if(collision_layouts[i].model==model) {
        collision_layout_skipped+=model->nodes.count-collision_layouts[i].count;
        return collision_layouts+i;
    }
    struct native_collision_layout *layout=collision_layouts+(collision_layout_next++%COLLISION_LAYOUT_SLOTS);
    layout->model=model;layout->count=0;
    for(short i=0;i<model->nodes.count;++i) {
        const struct collision_node *node=TAG_BLOCK_GET_ELEMENT(&model->nodes,i,struct collision_node);
        if(node->region_index!=NONE && node->bsps.count>0) {
            short s=layout->count++;
            layout->nodes[s]=i;
            native_collision_node_compute_bounds(node,&layout->bounds[s]);
        }
    }
    collision_layout_skipped+=model->nodes.count-layout->count;return layout;
}

/* Kevin Boggs: native_collision_inverse */
static void native_collision_inverse(const real_matrix4x3 *source,real_matrix4x3 *out)
{
#ifdef HALO_N3DS_COLLISION_LAYOUT
    if(!collision_transform_attempted) {
        extern int n3ds_input_platform_original_model(void);
        collision_transform_attempted=1;
        collision_transform_capacity=n3ds_input_platform_original_model()?128:512;
        collision_transforms=(calloc)(collision_transform_capacity,sizeof(*collision_transforms));
    }
    if(collision_transforms) {
        unsigned int hash=((unsigned long)source>>2)*2654435761u;
        struct native_collision_transform *slot=collision_transforms+((hash>>16)&(collision_transform_capacity-1));
        if(slot->source==source && !memcmp(source,&slot->value,sizeof(*source))) {
            *out=slot->inverse;++collision_transform_hits;
#ifdef HALO_N3DS_COLLISION_LAYOUT_VERIFY
            real_matrix4x3 reference;matrix4x3_inverse(source,&reference);
            if(memcmp(out,&reference,sizeof(reference)))abort();
#endif
            return;
        }
        slot->source=source;slot->value=*source;matrix4x3_inverse(source,&slot->inverse);
        *out=slot->inverse;++collision_transform_misses;return;
    }
#endif
    matrix4x3_inverse(source,out);
}

/* Kevin Boggs: n3ds_collision_layout_clear */
void n3ds_collision_layout_clear(void)
{
    memset(collision_layouts,0,sizeof(collision_layouts));collision_layout_next=0;
    free(collision_transforms);collision_transforms=NULL;
    collision_transform_capacity=0;collision_transform_attempted=0;
}

/* Kevin Boggs: n3ds_collision_layout_report */
void n3ds_collision_layout_report(void)
{
    extern void n3ds_log(const char *);char line[192];
    snprintf(line,sizeof(line),"RESULT: collision layout queries=%u empty_nodes_skipped=%u inverse_hits=%u misses=%u",
        collision_layout_queries,collision_layout_skipped,collision_transform_hits,collision_transform_misses);
    n3ds_log(line);
}
