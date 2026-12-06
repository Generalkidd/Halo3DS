/*
DATA.H

header included in hcex build.
*/

#ifndef __DATA_H
#define __DATA_H
#pragma once

/* ---------- headers */

#include "tag_files.h"

/* ---------- constants */

/* ---------- macros */

/* ---------- structures */

struct data_array
{
	char name[TAG_STRING_LENGTH+1];
	short maximum_count;
	short size;
	boolean valid;
	boolean identifier_zero_invalid;
	unsigned long signature;
	short first_free_absolute_index;
	short count;
	short actual_count;
	short next_identifier;
	void *data;
};

struct datum_header
{
	short identifier;
};

struct data_iterator
{
	struct data_array *data;
	short absolute_index;
	short pad;
	long datum_index;
	unsigned long signature;
};

typedef char data_iterator_size_assert[
	sizeof(struct data_iterator) == 0x10 ? 1 : -1];

/* ---------- prototypes/DATA.C */

long data_allocation_size(short maximum_count, short size);
void data_initialize(struct data_array *data, const char *name, short maximum_count, short size);
void *datum_try_and_get(struct data_array *data, long index);
void data_verify(struct data_array *data);
void *datum_get(struct data_array *data, long index);
#ifdef HALO_N3DS
/* Keep CE's salt, allocation and bounds checks. Hot callers can inline the
 * successful lookup; failures still use datum_get's original diagnostics. */
static inline void *n3ds_datum_lookup(struct data_array *data,long index)
{
    short identifier=(short)(index>>16),absolute=(short)index;
    if(data && data->valid && (identifier || !data->identifier_zero_invalid) &&
       absolute>=0 && absolute<data->count) {
        struct datum_header *header=(struct datum_header *)((byte *)data->data+data->size*absolute);
        if(header->identifier && (!identifier || identifier==header->identifier)) return header;
    }
    return NULL;
}
static inline void *n3ds_datum_get_checked(struct data_array *data,long index)
{
    void *result=n3ds_datum_lookup(data,index);
    return result?result:datum_get(data,index);
}
static inline void *n3ds_datum_try_and_get_checked(struct data_array *data,long index)
{
    if(index==NONE) return NULL;
    short identifier=(short)(index>>16),absolute=(short)index;
    if(data && data->valid && (identifier || !data->identifier_zero_invalid)) {
        if(absolute>=0 && absolute<data->maximum_count) {
            struct datum_header *header=(struct datum_header *)((byte *)data->data+data->size*absolute);
            if(header->identifier && (!identifier || identifier==header->identifier)) return header;
        }
        return NULL;
    }
    return datum_try_and_get(data,index);
}
#ifdef HALO_N3DS_INLINE_DATUM
#define datum_get(data,index) n3ds_datum_get_checked((data),(index))
#define datum_try_and_get(data,index) n3ds_datum_try_and_get_checked((data),(index))
#endif
#endif
struct data_array *data_new(const char *name, short maximum_count, short size);
void data_dispose(struct data_array *data);
void data_make_invalid(struct data_array *data);
long datum_new_at_index(struct data_array *data, long index);
long datum_new(struct data_array *data);
void datum_delete(struct data_array *data, long index);
void data_delete_all(struct data_array *data);
void data_iterator_new(struct data_iterator *iterator, struct data_array *data);
void *data_iterator_next(struct data_iterator *iterator);
long data_next_index(struct data_array *data, long index);
long data_prev_index(struct data_array *data, long index);
void data_compact(struct data_array *data);
void data_make_valid(struct data_array *data);


/* ---------- globals */

/* ---------- public code */

#endif // __DATA_H
