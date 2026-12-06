/* New3DS integration additions by Kevin Boggs. */
/* Compact per-cluster collideable broad-phase cache.
 * Separates stationary scenery from dynamic objects so AI line-of-sight rays
 * and biped pill queries scan contiguous 24-byte L1-cache entries instead of
 * pointer-chasing reference lists and scattered object datums. */
#ifdef HALO_N3DS

enum {
    N3DS_COLL_MAX_CLUSTERS = 256,
    N3DS_COLL_STATIC_CAP = 3072,
    N3DS_COLL_DYN_CAP = 1536,
    N3DS_COLL_FLAG_SKIP_FEATURES = 1u << 0,
    N3DS_COLL_FLAG_INVISIBLE = 1u << 1,
    N3DS_COLL_FLAG_HAS_SIBLING = 1u << 2,
};

struct n3ds_coll_entry {
    long object_index;
    unsigned int mask;
    float cx, cy, cz, r;
};

struct n3ds_coll_cluster {
    unsigned int static_epoch, dyn_topo_epoch, dyn_epoch;
    unsigned short static_start, static_count;
    unsigned short dyn_start, dyn_sight_count, dyn_count;
};

unsigned int n3ds_collision_static_epoch = 1;
unsigned int n3ds_collision_dyn_topo_epoch = 1;
unsigned int n3ds_collision_dyn_epoch = 1;

static struct n3ds_coll_cluster n3ds_coll_clusters[N3DS_COLL_MAX_CLUSTERS];
static struct n3ds_coll_entry n3ds_coll_static_pool[N3DS_COLL_STATIC_CAP];
static struct n3ds_coll_entry n3ds_coll_dyn_pool[N3DS_COLL_DYN_CAP];
static unsigned int n3ds_coll_static_used, n3ds_coll_static_pool_epoch;
static unsigned int n3ds_coll_dyn_used, n3ds_coll_dyn_pool_epoch;

/* Kevin Boggs: n3ds_coll_fill_entry */
static inline void n3ds_coll_fill_entry(struct n3ds_coll_entry *e, long object_index, const struct object_datum *candidate)
{
    unsigned int type_bit = FLAG(candidate->object.type + _collision_test_objects_first_type_bit);
    unsigned int meta = 0;
    if (TEST_FLAG(candidate->object.flags, _object_no_collisions_bit) ||
        (TEST_FLAG(candidate->object.damage_flags, _object_dead_bit) && candidate->object.type == _object_type_biped))
        meta |= N3DS_COLL_FLAG_SKIP_FEATURES;
    if (TEST_FLAG(candidate->object.flags, _object_invisible_bit))
        meta |= N3DS_COLL_FLAG_INVISIBLE;
    if (candidate->object.next_object_index != NONE)
        meta |= N3DS_COLL_FLAG_HAS_SIBLING;
    e->object_index = object_index;
    e->mask = type_bit | meta;
    e->cx = candidate->object.bounding_sphere_center.x;
    e->cy = candidate->object.bounding_sphere_center.y;
    e->cz = candidate->object.bounding_sphere_center.z;
    e->r = candidate->object.bounding_sphere_radius;
}

/* Kevin Boggs: n3ds_coll_cluster_prepare */
static const struct n3ds_coll_cluster *n3ds_coll_cluster_prepare(long cluster_index)
{
    if (cluster_index < 0 || cluster_index >= N3DS_COLL_MAX_CLUSTERS) return NULL;
    struct n3ds_coll_cluster *c = &n3ds_coll_clusters[cluster_index];
    unsigned int se = n3ds_collision_static_epoch;
    unsigned int dte = n3ds_collision_dyn_topo_epoch;
    unsigned int de = n3ds_collision_dyn_epoch;

    if (n3ds_coll_static_pool_epoch != se) {
        n3ds_coll_static_used = 0;
        n3ds_coll_static_pool_epoch = se;
    }
    if (n3ds_coll_dyn_pool_epoch != dte) {
        n3ds_coll_dyn_used = 0;
        n3ds_coll_dyn_pool_epoch = dte;
    }

    int need_static = (c->static_epoch != se);
    int need_dyn_topo = (c->dyn_topo_epoch != dte);

    if (need_static || need_dyn_topo) {
        unsigned int s_start = n3ds_coll_static_used;
        unsigned int d_start = n3ds_coll_dyn_used;
        unsigned int s_count = 0, d_sight = 0, d_other = 0;
        struct n3ds_coll_entry temp_other[256];
        long ref, obj_idx;
        for (obj_idx = cluster_get_first_collideable_object(&ref, cluster_index);
             obj_idx != NONE;
             obj_idx = reference_list_get_next_datum_index(collideable_object_cluster_partition.data_reference_data, &ref)) {
            const struct object_datum *cand = object_header_get(obj_idx)->datum;
            if (cand->object.type == _object_type_scenery && cand->object.next_object_index == NONE) {
                if (!need_static) continue;
                if (TEST_FLAG(cand->object.flags, _object_invisible_bit)) continue;
                if (s_start + s_count >= N3DS_COLL_STATIC_CAP) return NULL;
                n3ds_coll_fill_entry(&n3ds_coll_static_pool[s_start + s_count], obj_idx, cand);
                ++s_count;
            } else {
                if (!need_dyn_topo) continue;
                unsigned int tbit = FLAG(cand->object.type + _collision_test_objects_first_type_bit);
                if (cand->object.next_object_index != NONE || (tbit & _collision_test_objects_sight_blocking_flags)) {
                    if (d_start + d_sight >= N3DS_COLL_DYN_CAP) return NULL;
                    n3ds_coll_fill_entry(&n3ds_coll_dyn_pool[d_start + d_sight], obj_idx, cand);
                    ++d_sight;
                } else {
                    if (d_other >= 256) return NULL;
                    n3ds_coll_fill_entry(&temp_other[d_other], obj_idx, cand);
                    ++d_other;
                }
            }
        }
        if (need_static) {
            c->static_start = (unsigned short)s_start;
            c->static_count = (unsigned short)s_count;
            n3ds_coll_static_used = s_start + s_count;
            c->static_epoch = se;
        }
        if (need_dyn_topo) {
            if (d_start + d_sight + d_other > N3DS_COLL_DYN_CAP) return NULL;
            if (d_other) memcpy(&n3ds_coll_dyn_pool[d_start + d_sight], temp_other, d_other * sizeof(struct n3ds_coll_entry));
            c->dyn_start = (unsigned short)d_start;
            c->dyn_sight_count = (unsigned short)d_sight;
            c->dyn_count = (unsigned short)(d_sight + d_other);
            n3ds_coll_dyn_used = d_start + d_sight + d_other;
            c->dyn_topo_epoch = dte;
            c->dyn_epoch = de;
        }
    } else if (c->dyn_epoch != de) {
        struct n3ds_coll_entry *e = &n3ds_coll_dyn_pool[c->dyn_start];
        unsigned int n = c->dyn_count;
        for (unsigned int i = 0; i < n; ++i) {
            const struct object_datum *cand = object_header_get(e[i].object_index)->datum;
            n3ds_coll_fill_entry(&e[i], e[i].object_index, cand);
        }
        c->dyn_epoch = de;
    }
    return c;
}

/* Kevin Boggs: n3ds_coll_ray_hits_sphere */
static inline int n3ds_coll_ray_hits_sphere(
    float px0, float py0, float pz0,
    float vx, float vy, float vz, float a,
    float cx, float cy, float cz, float r)
{
    float dx = px0 - cx, dy = py0 - cy, dz = pz0 - cz;
    float c = dx * dx + dy * dy + dz * dz - r * r;
    if (c < 0.f) return 1;
    float b = vx * dx + vy * dy + vz * dz;
    if (b >= 0.f) return 0;
    float disc = b * b - a * c;
    if (disc <= 0.f) return 0;
    float neg_a_minus_b = -a - b;
    return neg_a_minus_b < 0.f || neg_a_minus_b * neg_a_minus_b < disc;
}

#endif
