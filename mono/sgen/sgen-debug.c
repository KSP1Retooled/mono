/**
 * \file
 * Collector debugging
 *
 * Author:
 * 	Paolo Molaro (lupus@ximian.com)
 *  Rodrigo Kumpera (kumpera@gmail.com)
 *
 * Copyright 2005-2011 Novell, Inc (http://www.novell.com)
 * Copyright 2011 Xamarin Inc (http://www.xamarin.com)
 * Copyright 2011 Xamarin, Inc.
 * Copyright (C) 2012 Xamarin Inc
 *
 * Licensed under the MIT license. See LICENSE file in the project root for full license information.
 */

#include "config.h"
#ifdef HAVE_SGEN_GC

#include <string.h>

#include "mono/sgen/sgen-gc.h"
#include "mono/sgen/sgen-cardtable.h"
#include "mono/sgen/sgen-protocol.h"
#include "mono/sgen/sgen-memory-governor.h"
#include "mono/sgen/sgen-pinning.h"
#include "mono/sgen/sgen-pointer-queue.h"
#include "mono/sgen/sgen-workers.h"
#include "mono/sgen/sgen-client.h"

#if _MSC_VER
#pragma warning(disable:4312) // FIXME pointer cast to different size
#endif

#ifndef DISABLE_SGEN_DEBUG_HELPERS


#define LOAD_VTABLE	SGEN_LOAD_VTABLE

#define object_is_forwarded	SGEN_OBJECT_IS_FORWARDED
#define object_is_pinned	SGEN_OBJECT_IS_PINNED
#define safe_object_get_size	sgen_safe_object_get_size

void sgen_describe_ptr (char *ptr);
void sgen_check_object (GCObject *obj);

/*
 * ######################################################################
 * ########  Collector debugging
 * ######################################################################
 */

static const char*descriptor_types [] = {
	"INVALID",
	"run length",
	"bitmap",
	"small pointer-free",
	"complex",
	"vector",
	"complex arrray",
	"complex pointer-free"
};

static char* describe_nursery_ptr (char *ptr, gboolean need_setup);

static void
describe_pointer (char *ptr, gboolean need_setup)
{
	GCVTable vtable;
	SgenDescriptor desc;
	int type;
	char *start;
	char *forwarded;
	mword size;

 restart:
	if (sgen_ptr_in_nursery (ptr)) {
		start = describe_nursery_ptr (ptr, need_setup);
		if (!start)
			return;
		ptr = start;
		vtable = LOAD_VTABLE ((GCObject*)ptr);
	} else {
		if (sgen_ptr_is_in_los (ptr, &start)) {
			if (ptr == start)
				printf ("Pointer is the start of object %p in LOS space.\n", start);
			else
				printf ("Pointer is at offset 0x%x of object %p in LOS space.\n", (int)(ptr - start), start);
			ptr = start;
			mono_sgen_los_describe_pointer (ptr);
			vtable = LOAD_VTABLE ((GCObject*)ptr);
		} else if (sgen_major_collector.ptr_is_in_non_pinned_space (ptr, &start)) {
			if (ptr == start)
				printf ("Pointer is the start of object %p in oldspace.\n", start);
			else if (start)
				printf ("Pointer is at offset 0x%x of object %p in oldspace.\n", (int)(ptr - start), start);
			else
				printf ("Pointer inside oldspace.\n");
			if (start)
				ptr = start;
			vtable = (GCVTable)sgen_major_collector.describe_pointer (ptr);
		} else if (sgen_major_collector.ptr_is_from_pinned_alloc (ptr)) {
			// FIXME: Handle pointers to the inside of objects
			printf ("Pointer is inside a pinned chunk.\n");
			vtable = LOAD_VTABLE ((GCObject*)ptr);
		} else {
			printf ("Pointer unknown.\n");
			return;
		}
	}

	if (object_is_pinned (ptr))
		printf ("Object is pinned.\n");

	if ((forwarded = (char *)object_is_forwarded (ptr))) {
		printf ("Object is forwarded to %p:\n", forwarded);
		ptr = forwarded;
		goto restart;
	}

	printf ("VTable: %p\n", vtable);
	if (vtable == NULL) {
		printf ("VTable is invalid (empty).\n");
		goto invalid_vtable;
	}
	if (sgen_ptr_in_nursery (vtable)) {
		printf ("VTable is invalid (points inside nursery).\n");
		goto invalid_vtable;
	}
	printf ("Class: %s.%s\n", sgen_client_vtable_get_namespace (vtable), sgen_client_vtable_get_name (vtable));

	desc = sgen_vtable_get_descriptor (vtable);
	printf ("Descriptor: %lx\n", (long)desc);

	type = desc & DESC_TYPE_MASK;
	printf ("Descriptor type: %d (%s)\n", type, descriptor_types [type]);

	size = sgen_safe_object_get_size ((GCObject*)ptr);
	printf ("Size: %d\n", (int)size);

 invalid_vtable:
	;
	sgen_client_describe_invalid_pointer ((GCObject *) ptr);
}

void
sgen_describe_ptr (char *ptr)
{
	describe_pointer (ptr, TRUE);
}

static gboolean missing_remsets;

/*
 * A store a preemptive suspend interrupts before its barrier call leaves
 * the stored value pinned as a stack root, with no remset added yet. That
 * pin is what excuses the miss below in the default build.
 */
#ifdef SGEN_STRICT_REMSET_CHECK

typedef struct {
	char *holder;
	int offset;
	char *target;
	gint32 collection;
} MissingRemsetCandidate;

/*
 * Caps the candidate table below. A triple that arrives once the table is
 * full is dropped, so the miss it describes goes unreported.
 */
#define MAX_MISSING_REMSET_CANDIDATES 256

static MissingRemsetCandidate missing_remset_candidates [MAX_MISSING_REMSET_CANDIDATES];
static int missing_remset_candidate_count;

/*
 * A reference to a pinned target that is barriered keeps a remset entry.
 * The scan that processes one re-adds it for as long as the target stays
 * in the nursery (mono/sgen/sgen-marksweep-drain-gray-stack.h). It is
 * remembered again at the very next collection, and HANDLE_PTR never sees
 * it miss twice. An un-barriered store has no entry to re-add, so it
 * misses every collection it survives. Seeing the same (holder, offset,
 * target) at an earlier collection than this one rules out the excuse, so
 * only that second sighting gets reported.
 */
static gboolean
confirm_missing_remset_candidate (char *holder, int offset, char *target)
{
	gint32 collection = mono_atomic_load_i32 (&mono_gc_stats.minor_gc_count);
	gboolean matched = FALSE, confirmed = FALSE;
	int i, kept = 0;

	for (i = 0; i < missing_remset_candidate_count; ++i) {
		MissingRemsetCandidate c = missing_remset_candidates [i];

		/*
		 * A triple is three raw addresses, and both heaps recycle a
		 * dead object's address for a later allocation. Keeping an
		 * entry past the collection that can confirm it lets a
		 * recycled holder and target match it by coincidence.
		 */
		if (collection - c.collection > 1)
			continue;

		if (c.holder == holder && c.offset == offset && c.target == target) {
			matched = TRUE;
			confirmed = c.collection < collection;
			c.collection = collection;
		}
		missing_remset_candidates [kept++] = c;
	}
	missing_remset_candidate_count = kept;

	if (!matched && kept < MAX_MISSING_REMSET_CANDIDATES) {
		missing_remset_candidates [kept].holder = holder;
		missing_remset_candidates [kept].offset = offset;
		missing_remset_candidates [kept].target = target;
		missing_remset_candidates [kept].collection = collection;
		missing_remset_candidate_count = kept + 1;
	}

	return confirmed;
}

#define SGEN_PIN_EXCUSES_MISSING_REMSET(pinned, holder, offset, target) \
	((pinned) && !confirm_missing_remset_candidate ((holder), (offset), (target)))
#define SGEN_SHOULD_LOG_MISSING_REMSET(excused) (!(excused))
#define SGEN_MISSING_REMSET_CONFIRMED(pinned, excused) ((pinned) && !(excused))
#define SGEN_MISSING_REMSET_FIELD_NAME(vt, off) sgen_client_field_name_for_offset ((vt), (off))
#else
#define SGEN_PIN_EXCUSES_MISSING_REMSET(pinned, holder, offset, target) (pinned)
#define SGEN_SHOULD_LOG_MISSING_REMSET(excused) TRUE
#define SGEN_MISSING_REMSET_CONFIRMED(pinned, excused) FALSE
#define SGEN_MISSING_REMSET_FIELD_NAME(vt, off) NULL
#endif

#undef HANDLE_PTR
#define HANDLE_PTR(ptr,obj)	do {	\
		if (*(ptr) && sgen_ptr_in_nursery ((char*)*(ptr))) {	\
			if (!sgen_get_remset ()->find_address ((char*)(ptr)) && !sgen_cement_lookup (*(ptr))) { \
				GCVTable __vt = SGEN_LOAD_VTABLE (obj);	\
				ptrdiff_t __full_offset = (char*)(ptr) - (char*)(obj);	\
				int __offset = (int) __full_offset;	\
				gboolean is_pinned = object_is_pinned (*(ptr));	\
				gboolean excused = SGEN_PIN_EXCUSES_MISSING_REMSET (is_pinned, (char*)(obj), __offset, (char*)*(ptr));	\
				if (SGEN_SHOULD_LOG_MISSING_REMSET (excused)) {	\
					const char *__field = SGEN_MISSING_REMSET_FIELD_NAME (__vt, __offset);	\
					if (SGEN_MISSING_REMSET_CONFIRMED (is_pinned, excused) && __field)	\
						SGEN_LOG (0, "Missing write barrier: %s.%s field '%s' at %p holds nursery object %p.", sgen_client_vtable_get_namespace (__vt), sgen_client_vtable_get_name (__vt), __field, (obj), *(ptr)); \
					else if (SGEN_MISSING_REMSET_CONFIRMED (is_pinned, excused))	\
						SGEN_LOG (0, "Missing write barrier: %s.%s offset %ld at %p holds nursery object %p.", sgen_client_vtable_get_namespace (__vt), sgen_client_vtable_get_name (__vt), (long)__full_offset, (obj), *(ptr)); \
					else					\
						SGEN_LOG (0, "Oldspace->newspace reference %p at offset %ld%s%s%s in object %p (%s.%s) not found in remsets%s.", *(ptr), (long)__full_offset, __field ? " (field " : "", __field ? __field : "", __field ? ")" : "", (obj), sgen_client_vtable_get_namespace (__vt), sgen_client_vtable_get_name (__vt), excused ? ", but object is pinned" : (is_pinned ? ", object is pinned but that does not excuse it" : "")); \
					sgen_binary_protocol_missing_remset ((obj), __vt, __offset, *(ptr), (gpointer)LOAD_VTABLE(*(ptr)), is_pinned); \
				}						\
				if (!excused)				\
					missing_remsets = TRUE;		\
			}						\
		}							\
	} while (0)

/*
 * Check that each object reference which points into the nursery can
 * be found in the remembered sets.
 */
static void
check_consistency_callback (GCObject *obj, size_t size, void *dummy)
{
	char *start = (char*)obj;
	GCVTable vt = LOAD_VTABLE (obj);
	SgenDescriptor desc = sgen_vtable_get_descriptor (vt);
	SGEN_LOG (8, "Scanning object %p, vtable: %p (%s)", start, vt, sgen_client_vtable_get_name (vt));

#include "sgen-scan-object.h"
}

#ifdef SGEN_HEAP_FORENSICS

/* How many stale references the collection now finishing has found. */
static int stale_nursery_ref_count;

#undef HANDLE_PTR
#define HANDLE_PTR(ptr,obj)	do {	\
		char *__p = *(char**)(ptr);	\
		if (__p && sgen_ptr_in_nursery (__p)) {	\
			mword __w = *(mword*)__p;	\
			if (!SGEN_VTABLE_IS_PINNED (__w)) {	\
				GCVTable __vt = SGEN_LOAD_VTABLE ((GCObject*)(obj));	\
				int __off = (int)((char*)(ptr) - (char*)(obj));	\
				const char *__f = sgen_client_field_name_for_offset (__vt, __off);	\
				if (stale_nursery_ref_count++ < 12)	\
					SGEN_LOG (0, "[stale] %p (word %p forwarded=%d) still named by %p (%s.%s) field %s offset %d holder_in_nursery=%d",	\
							__p, (void*)__w, (int)!!SGEN_VTABLE_IS_FORWARDED (__w),	\
							(obj), sgen_client_vtable_get_namespace (__vt),	\
							sgen_client_vtable_get_name (__vt),	\
							__f ? __f : "?", __off, (int)sgen_ptr_in_nursery (obj));	\
			}	\
		}	\
	} while (0)

static void
check_stale_nursery_refs_callback (GCObject *obj, size_t size, void *data)
{
	char *start = (char*)obj;
	SgenDescriptor desc = sgen_obj_get_descriptor_safe (obj);

#include "sgen-scan-object.h"
}

/*
 * The nursery survivors are the pinned objects: a forwarded one is the corpse
 * the copy left behind and the rest is garbage, so only a pinned object's
 * fields still have to be right once the collection is done.
 */
static void
check_stale_pinned_nursery_callback (GCObject *obj, size_t size, void *data)
{
	char *start = (char*)obj;
	SgenDescriptor desc;

	if (SGEN_OBJECT_IS_FORWARDED (obj) || !SGEN_OBJECT_IS_PINNED (obj))
		return;
	if (sgen_client_object_is_array_fill (obj))
		return;

	desc = sgen_obj_get_descriptor_safe (obj);

#include "sgen-scan-object.h"
}

/*
 * A conservative scan pins what it finds, so an address a thread stack or a
 * saved register holds cannot also be one this collection moved from. Anything
 * reported here is an object the scan failed to pin and the collection then
 * moved out from under the thread that still names it.
 */
static void
dbg_check_threads_for_moved_from (void)
{
#ifndef SGEN_WITHOUT_MONO
	int reported = 0;

	FOREACH_THREAD_EXCLUDE (info, MONO_THREAD_INFO_FLAGS_NO_GC) {
		char **start = (char**)info->client_info.stack_start;
		char **end = (char**)info->client_info.info.stack_end;
		mword *c, *cend;

		if (info->client_info.skip || !start)
			continue;

		for (; start < end; start++) {
			if (!sgen_dbg_moved_test (*start))
				continue;
			if (reported++ < 12)
				SGEN_LOG (0, "[movedstk] %p moved from this collection, still on thread %p stack slot %p",
						*start, info, (void*)start);
		}

		for (c = (mword*)&info->client_info.ctx, cend = (mword*)(&info->client_info.ctx + 1); c < cend; c++) {
			if (!sgen_dbg_moved_test ((void*)*c))
				continue;
			if (reported++ < 12)
				SGEN_LOG (0, "[movedreg] %p moved from this collection, still in thread %p ctx word %d",
						(void*)*c, info, (int)(c - (mword*)&info->client_info.ctx));
		}
	} FOREACH_THREAD_END

	if (reported)
		SGEN_LOG (0, "[movedstk] %d thread location(s) name an address this collection moved from", reported);
#endif
}

/*
 * Run once the gray stack is drained and before the fragments are rebuilt,
 * where every reference the collection reached has already been updated. A
 * reference into the nursery may then only name a pinned object: anything else
 * is a slot the collection did not update, reported while the object holding it
 * is still the one that had it, rather than a collection later once the mutator
 * has copied the stale value around.
 */
void
sgen_dbg_check_no_stale_nursery_refs (void)
{
	stale_nursery_ref_count = 0;

	dbg_check_threads_for_moved_from ();

	sgen_major_collector.iterate_objects (ITERATE_OBJECTS_SWEEP_ALL, check_stale_nursery_refs_callback, NULL);
	sgen_los_iterate_objects (check_stale_nursery_refs_callback, NULL);
	sgen_scan_area_with_callback (sgen_nursery_section->data, sgen_nursery_section->end_data,
			check_stale_pinned_nursery_callback, NULL, TRUE, FALSE);

	if (stale_nursery_ref_count)
		SGEN_LOG (0, "[stale] %d stale nursery reference(s) survived the collection", stale_nursery_ref_count);
}

#endif /* SGEN_HEAP_FORENSICS */

/*
 * Perform consistency check of the heap.
 *
 * Assumes the world is stopped.
 */
void
sgen_check_remset_consistency (void)
{
	// Need to add more checks

	missing_remsets = FALSE;

	SGEN_LOG (1, "Begin heap consistency check...");

	// Check that oldspace->newspace pointers are registered with the collector
	sgen_major_collector.iterate_objects (ITERATE_OBJECTS_SWEEP_ALL, (IterateObjectCallbackFunc)check_consistency_callback, NULL);

	sgen_los_iterate_objects ((IterateObjectCallbackFunc)check_consistency_callback, NULL);

	SGEN_LOG (1, "Heap consistency check done.");

	if (missing_remsets)
		sgen_binary_protocol_flush_buffers (TRUE);
	if (!sgen_binary_protocol_is_enabled ())
		g_assert (!missing_remsets);
}

static gboolean
is_major_or_los_object_marked (GCObject *obj)
{
	if (sgen_safe_object_get_size ((GCObject*)obj) > SGEN_MAX_SMALL_OBJ_SIZE) {
		return sgen_los_object_is_pinned (obj);
	} else {
		return sgen_get_major_collector ()->is_object_live (obj);
	}
}

static SgenPointerQueue gray_objects = SGEN_POINTER_QUEUE_INIT (INTERNAL_MEM_TEMPORARY);

static void
add_gray_object (GCObject *obj, void *data)
{
	sgen_pointer_queue_add ((SgenPointerQueue *) data, obj);
}

static gboolean
object_is_gray (GCObject *obj)
{
	size_t index = sgen_pointer_queue_search (&gray_objects, obj);
	return index < gray_objects.next_slot && gray_objects.data [index] == obj;
}

#undef HANDLE_PTR
#define HANDLE_PTR(ptr,obj)	do {	\
	if (*(ptr) && !sgen_ptr_in_nursery ((char*)*(ptr)) && !is_major_or_los_object_marked ((GCObject*)*(ptr))) { \
		if (!cards || !sgen_get_remset ()->find_address_with_cards (start, cards, (char*)(ptr))) { \
			GCVTable __vt = SGEN_LOAD_VTABLE (obj);	\
			/* The regular card separates the two ways this happens: marked
			 * means the barrier ran and the fold into the mod-union lost it,
			 * clear means no barrier ran for the store. */ \
			SGEN_LOG (0, "major->major reference %p at offset %ld in object %p (%s.%s) not found in remsets. regular_card=%d cards=%d", *(ptr), (long)((char*)(ptr) - (char*)(obj)), (obj), sgen_client_vtable_get_namespace (__vt), sgen_client_vtable_get_name (__vt), (int)sgen_card_table_address_is_marked ((mword)(ptr)), (int)(cards != NULL)); \
			sgen_binary_protocol_missing_remset ((obj), __vt, (int) ((char*)(ptr) - (char*)(obj)), *(ptr), (gpointer)LOAD_VTABLE(*(ptr)), object_is_pinned (*(ptr))); \
			missing_remsets = TRUE;				\
		}																\
	}																	\
	} while (0)

static void
check_mod_union_callback (GCObject *obj, size_t size, void *dummy)
{
	char *start = (char*)obj;
	gboolean in_los = (gboolean) (size_t) dummy;
	GCVTable vt = LOAD_VTABLE (obj);
	SgenDescriptor desc = sgen_vtable_get_descriptor (vt);
	guint8 *cards;
	SGEN_LOG (8, "Scanning object %p, vtable: %p (%s)", obj, vt, sgen_client_vtable_get_name (vt));

	/* A forced finish can leave marked objects queued but not yet scanned. */
	if (!is_major_or_los_object_marked (obj) || object_is_gray (obj))
		return;

	if (in_los)
		cards = sgen_los_header_for_object (obj)->cardtable_mod_union;
	else
		cards = sgen_get_major_collector ()->get_cardtable_mod_union_for_reference (start);

#include "sgen-scan-object.h"
}

void
sgen_check_mod_union_consistency (void)
{
	missing_remsets = FALSE;

	sgen_pointer_queue_clear (&gray_objects);
	sgen_workers_foreach_gray_object (GENERATION_OLD, add_gray_object, &gray_objects);
	sgen_pointer_queue_sort_uniq (&gray_objects);
	sgen_major_collector.iterate_objects (ITERATE_OBJECTS_SWEEP_ALL, (IterateObjectCallbackFunc)check_mod_union_callback, (void*)FALSE);

	sgen_los_iterate_objects ((IterateObjectCallbackFunc)check_mod_union_callback, (void*)TRUE);

	sgen_pointer_queue_clear (&gray_objects);

	if (!sgen_binary_protocol_is_enabled ())
		g_assert (!missing_remsets);
}

#undef HANDLE_PTR
#define HANDLE_PTR(ptr,obj)	do {					\
		if (*(ptr) && !LOAD_VTABLE (*(ptr)))						\
			g_error ("Could not load vtable for obj %p slot %ld (size %ld)", obj, (long)((char*)ptr - (char*)obj), (long)safe_object_get_size ((GCObject*)obj)); \
	} while (0)

static void
check_major_refs_callback (GCObject *obj, size_t size, void *dummy)
{
	char *start = (char*)obj;
	SgenDescriptor desc = sgen_obj_get_descriptor (obj);

#include "sgen-scan-object.h"
}

void
sgen_check_major_refs (void)
{
	sgen_major_collector.iterate_objects (ITERATE_OBJECTS_SWEEP_ALL, (IterateObjectCallbackFunc)check_major_refs_callback, NULL);
	sgen_los_iterate_objects ((IterateObjectCallbackFunc)check_major_refs_callback, NULL);
}

/* Check that the reference is valid */
#undef HANDLE_PTR
#define HANDLE_PTR(ptr,obj)	do {	\
		if (*(ptr)) {	\
			g_assert (sgen_client_vtable_get_namespace (SGEN_LOAD_VTABLE_UNCHECKED (*(ptr))));	\
		}	\
	} while (0)

/*
 * sgen_check_object:
 *
 *   Perform consistency check on an object. Currently we only check that the
 * reference fields are valid.
 */
void
sgen_check_object (GCObject *obj)
{
	char *start = (char*)obj;
	SgenDescriptor desc;

	if (!start)
		return;

	desc = sgen_obj_get_descriptor (obj);

#include "sgen-scan-object.h"
}


static GCObject **valid_nursery_objects;
static int valid_nursery_object_count;
static gboolean broken_heap;

static void 
setup_mono_sgen_scan_area_with_callback (GCObject *object, size_t size, void *data)
{
	valid_nursery_objects [valid_nursery_object_count++] = object;
}

static void
setup_valid_nursery_objects (void)
{
	if (!valid_nursery_objects)
		valid_nursery_objects = (GCObject **)sgen_alloc_os_memory (sgen_nursery_max_size, (SgenAllocFlags)(SGEN_ALLOC_INTERNAL | SGEN_ALLOC_ACTIVATE), "debugging data", MONO_MEM_ACCOUNT_SGEN_DEBUGGING);
	valid_nursery_object_count = 0;
	sgen_scan_area_with_callback (sgen_nursery_section->data, sgen_nursery_section->end_data, setup_mono_sgen_scan_area_with_callback, NULL, FALSE, FALSE);
}

static gboolean
find_object_in_nursery_dump (char *object)
{
	int first = 0, last = valid_nursery_object_count;
	while (first < last) {
		int middle = first + ((last - first) >> 1);
		if (object == (char*)valid_nursery_objects [middle])
			return TRUE;

		if (object < (char*)valid_nursery_objects [middle])
			last = middle;
		else
			first = middle + 1;
	}
	g_assert (first == last);
	return FALSE;
}

#ifdef SGEN_HEAP_FORENSICS

/* The object whose extent covers `p`, by binary search over the nursery walk
 * setup_valid_nursery_objects () builds, so an interior pointer resolves to the
 * object it points into rather than being discarded for not being a start. */
static GCObject*
dbg_nursery_object_containing (char *p)
{
	int first = 0, last = valid_nursery_object_count;
	GCObject *obj;

	while (first < last) {
		int middle = first + ((last - first) >> 1);

		if ((char*)valid_nursery_objects [middle] <= p)
			first = middle + 1;
		else
			last = middle;
	}
	if (first == 0)
		return NULL;

	obj = valid_nursery_objects [first - 1];
	if (p < (char*)obj + safe_object_get_size (obj))
		return obj;
	return NULL;
}

/*
 * A conservative stack scan pins rather than updates, so a stack slot keeps the
 * address it holds and stays correct only because the object it names does not
 * move. Run after pinning and before anything is copied, this asserts the other
 * half: every nursery object a scanned stack word points at is pinned. What it
 * reports is an object about to move out from under a live stack reference.
 */
void
sgen_dbg_check_stack_pins (void)
{
#ifndef SGEN_WITHOUT_MONO
	int reported = 0;
	int ctx_reported = 0;

	setup_valid_nursery_objects ();

	FOREACH_THREAD_EXCLUDE (info, MONO_THREAD_INFO_FLAGS_NO_GC) {
		char **start = (char**)info->client_info.stack_start;
		char **end = (char**)info->client_info.info.stack_end;

		/* A thread the stop-the-world did not suspend has no stack_start (NULL),
		 * and scanning from there would walk from address zero. */
		if (info->client_info.skip || !start) {
			SGEN_LOG (0, "[stackpin] thread %p not scanned (skip %d), stack %p-%p", info, info->client_info.skip, (void*)start, (void*)end);
			continue;
		}

		for (; start < end; start++) {
			char *p = *start;
			GCObject *obj;
			GCVTable vt;

			if (!sgen_ptr_in_nursery (p))
				continue;
			obj = dbg_nursery_object_containing (p);
			if (!obj || sgen_client_object_is_array_fill (obj) || SGEN_OBJECT_IS_PINNED (obj))
				continue;

			vt = SGEN_LOAD_VTABLE (obj);
			if (reported++ < 12)
				SGEN_LOG (0, "[stackpin] UNPINNED %p (+%d in %p %s.%s) thread %p slot %p stack %p-%p word %d",
						p, (int)(p - (char*)obj), obj,
						sgen_client_vtable_get_namespace (vt), sgen_client_vtable_get_name (vt),
						info, (void*)start,
						(void*)info->client_info.stack_start, (void*)end,
						(int)(start - (char**)info->client_info.stack_start));
		}

		/* The saved register context, which the stack loop above does not
		 * cover. A reference living only in a callee-saved register is pinned
		 * from here or from nowhere. */
		{
			mword *c = (mword*)&info->client_info.ctx;
			mword *cend = (mword*)(&info->client_info.ctx + 1);
			int nonzero = 0;
			mword *w;

			for (w = c; w < cend; w++) {
				char *p = (char*)*w;
				GCObject *obj;

				if (*w)
					nonzero++;
				if (!sgen_ptr_in_nursery (p))
					continue;
				obj = dbg_nursery_object_containing (p);
				if (!obj || sgen_client_object_is_array_fill (obj) || SGEN_OBJECT_IS_PINNED (obj))
					continue;

				SGEN_LOG (0, "[regpin] UNPINNED %p (+%d in %p %s.%s) thread %p ctx word %d",
						p, (int)(p - (char*)obj), obj,
						sgen_client_vtable_get_namespace (SGEN_LOAD_VTABLE (obj)),
						sgen_client_vtable_get_name (SGEN_LOAD_VTABLE (obj)),
						info, (int)(w - c));
				reported++;
			}
			if (ctx_reported++ < 4)
				SGEN_LOG (0, "[regpin] thread %p ctx %d words, %d non-zero, ip %p sp %p",
						info, (int)(cend - c), nonzero,
						MONO_CONTEXT_GET_IP (&info->client_info.ctx),
						MONO_CONTEXT_GET_SP (&info->client_info.ctx));
		}
	} FOREACH_THREAD_END

	if (reported)
		SGEN_LOG (0, "[stackpin] %d unpinned nursery object(s) referenced from a scanned stack", reported);
#endif
}

#endif /* SGEN_HEAP_FORENSICS */

static void
iterate_valid_nursery_objects (IterateObjectCallbackFunc callback, void *data)
{
	int i;
	for (i = 0; i < valid_nursery_object_count; ++i) {
		GCObject *obj = valid_nursery_objects [i];
		callback (obj, safe_object_get_size (obj), data);
	}
}

static char*
describe_nursery_ptr (char *ptr, gboolean need_setup)
{
	int i;

	if (need_setup)
		setup_valid_nursery_objects ();

	for (i = 0; i < valid_nursery_object_count - 1; ++i) {
		if ((char*)valid_nursery_objects [i + 1] > ptr)
			break;
	}

	if (i >= valid_nursery_object_count || (char*)valid_nursery_objects [i] + safe_object_get_size (valid_nursery_objects [i]) < ptr) {
		SGEN_LOG (0, "nursery-ptr (unalloc'd-memory)");
		return NULL;
	} else {
		GCObject *obj = valid_nursery_objects [i];
		if ((char*)obj == ptr)
			SGEN_LOG (0, "nursery-ptr %p", obj);
		else
			SGEN_LOG (0, "nursery-ptr %p (interior-ptr offset %ld)", obj, (long)(ptr - (char*)obj));
		return (char*)obj;
	}
}

static gboolean
is_valid_object_pointer (char *object)
{
	if (sgen_ptr_in_nursery (object))
		return find_object_in_nursery_dump (object);
	
	if (sgen_los_is_valid_object (object))
		return TRUE;

	if (sgen_major_collector.is_valid_object (object))
		return TRUE;
	return FALSE;
}

#ifdef SGEN_HEAP_FORENSICS

/*
 * Windows only; reports nothing on other hosts, which have no implementation of
 * this walk rather than nothing to find.
 *
 * Where a stale address lives once the heap, the roots and the stacks have all
 * been ruled out. Walks the committed address space and names the region each
 * copy of the value sits in, so executable memory -- an address baked into
 * generated code, which nothing updates when the object moves -- is told apart
 * from ordinary data.
 */
static void
dbg_find_ptr_in_address_space (char *ptr)
{
#ifdef HOST_WIN32
	MEMORY_BASIC_INFORMATION mbi;
	char *addr = NULL;
	int reported = 0;
	int exec_hits = 0, image_hits = 0, nursery_hits = 0, other_hits = 0;
	char *nursery_lo = sgen_nursery_start, *nursery_hi = sgen_nursery_end;
	void *log_start, *log_end;

	sgen_dbg_move_log_range (&log_start, &log_end);

	while (VirtualQuery (addr, &mbi, sizeof (mbi)) == sizeof (mbi)) {
		DWORD prot = mbi.Protect & 0xff;
		gboolean readable = mbi.State == MEM_COMMIT &&
				(prot == PAGE_READONLY || prot == PAGE_READWRITE || prot == PAGE_WRITECOPY ||
				 prot == PAGE_EXECUTE_READ || prot == PAGE_EXECUTE_READWRITE || prot == PAGE_EXECUTE_WRITECOPY);

		if (readable && !(mbi.Protect & PAGE_GUARD)) {
			char **p = (char**)mbi.BaseAddress;
			char **e = (char**)((char*)mbi.BaseAddress + mbi.RegionSize);

			gboolean executable = prot == PAGE_EXECUTE_READ || prot == PAGE_EXECUTE_READWRITE ||
					prot == PAGE_EXECUTE_WRITECOPY;

			/*
			 * An address baked into generated code is an immediate inside an
			 * instruction, which is not aligned to anything. The word-stepping
			 * loop below cannot see one, so executable memory is searched a
			 * byte at a time instead.
			 */
			if (executable) {
				const char *b = (const char*)mbi.BaseAddress;
				const char *bend = b + mbi.RegionSize - sizeof (void*);

				for (; b <= bend; b++) {
					if (memcmp (b, &ptr, sizeof (void*)) != 0)
						continue;
					exec_hits++;
					reported++;
					if (exec_hits <= 16) {
						SGEN_LOG (0, "    [mem-code] %p as an immediate at %p  region %p+%x prot=%x type=%x",
								ptr, (void*)b, mbi.BaseAddress, (unsigned)mbi.RegionSize,
								(unsigned)mbi.Protect, (unsigned)mbi.Type);
						sgen_client_describe_code_address ((gpointer)b);
					}
				}
				addr = (char*)mbi.BaseAddress + mbi.RegionSize;
				if (addr < (char*)mbi.BaseAddress)
					break;
				continue;
			}

			for (; p < e; p++) {
				if (*p != ptr)
					continue;
				if ((void*)p >= log_start && (void*)p < log_end)
					continue;
				reported++;

				if (executable)
					exec_hits++;
				else if (mbi.Type == MEM_IMAGE)
					image_hits++;
				else if ((char*)p >= nursery_lo && (char*)p < nursery_hi)
					nursery_hits++;
				else
					other_hits++;

				/* Executable memory is the interesting one: generated code and
				 * the arena beside it hold an address nothing updates when the
				 * object moves. A mapped image is a global of the runtime's
				 * own. Neither is ever hidden behind the cap. */
				if (executable || mbi.Type == MEM_IMAGE) {
					char name [MAX_PATH];
					DWORD n = mbi.Type == MEM_IMAGE
							? GetModuleFileNameA ((HMODULE)mbi.AllocationBase, name, sizeof (name)) : 0;

					SGEN_LOG (0, "    [mem-%s] %p at %p  base %p  off 0x%x  prot=%x  %s",
							executable ? "exec" : "image",
							ptr, (void*)p, mbi.AllocationBase,
							(unsigned)((char*)p - (char*)mbi.AllocationBase),
							(unsigned)mbi.Protect, n ? name : "");
				} else if (other_hits + nursery_hits <= 6) {
					SGEN_LOG (0, "    [mem] %p at %p in region %p+%x prot=%x type=%x",
							ptr, (void*)p, mbi.BaseAddress, (unsigned)mbi.RegionSize,
							(unsigned)mbi.Protect, (unsigned)mbi.Type);
				}
			}
		}

		addr = (char*)mbi.BaseAddress + mbi.RegionSize;
		if (addr < (char*)mbi.BaseAddress)
			break;
	}
	SGEN_LOG (0, "    [mem] %d location(s) hold %p: %d executable, %d image, %d nursery, %d other",
			reported, ptr, exec_hits, image_hits, nursery_hits, other_hits);
#endif
}

/* Unlike find_pinning_ref_from_thread (), a thread the collector skips is
 * reported rather than passed over: a live reference parked on such a thread is
 * what a conservative scan would fail to pin. */
static void
dbg_find_ptr_on_threads (char *ptr)
{
#ifndef SGEN_WITHOUT_MONO
	FOREACH_THREAD_EXCLUDE (info, MONO_THREAD_INFO_FLAGS_NO_GC) {
		char **start = (char**)info->client_info.stack_start;
		char **end = (char**)info->client_info.info.stack_end;
		mword *ctxstart, *ctxcurrent, *ctxend;

		while (start < end) {
			if (*start == ptr)
				SGEN_LOG (0, "    [stk] %p on thread %p slot %p skip=%d stack %p-%p",
						ptr, info, (void*)start, info->client_info.skip,
						info->client_info.stack_start, info->client_info.info.stack_end);
			start++;
		}

		for (ctxstart = ctxcurrent = (mword*)&info->client_info.ctx, ctxend = (mword*)(&info->client_info.ctx + 1);
		     ctxcurrent < ctxend; ctxcurrent++) {
			if (*ctxcurrent == (mword)ptr)
				SGEN_LOG (0, "    [reg] %p in saved word %d of thread %p skip=%d",
						ptr, (int)(ctxcurrent - ctxstart), info, info->client_info.skip);
		}
	} FOREACH_THREAD_END
#endif
}

#endif /* SGEN_HEAP_FORENSICS */

static void
bad_pointer_spew (char *obj, char **slot)
{
	char *ptr = *slot;
	GCVTable vtable = LOAD_VTABLE ((GCObject*)obj);
	const char *fname = sgen_client_field_name_for_offset (vtable, (int)((char*)slot - obj));

	SGEN_LOG (0, "Invalid object pointer %p at offset %ld (field %s) in object %p (%s.%s) holder_in_nursery=%d holder_pinned=%d minor_gcs=%d:", ptr,
			(long)((char*)slot - obj), fname ? fname : "?",
			obj, sgen_client_vtable_get_namespace (vtable), sgen_client_vtable_get_name (vtable),
			(int)sgen_ptr_in_nursery (obj),
			(int)(SGEN_OBJECT_IS_PINNED ((GCObject*)obj) ? 1 : 0),
			(int)mono_atomic_load_i32 (&mono_gc_stats.minor_gc_count));
	describe_pointer (ptr, FALSE);

#ifdef SGEN_HEAP_FORENSICS
	/* Dumping the holder word by word beside its field names says whether the
	 * bad value is a stale reference in the right slot or the right value in
	 * the wrong slot. Everything below it reports where the value came from. */
	{
		static int dumped;

		if (dumped++ < 2) {
			size_t size = sgen_safe_object_get_size ((GCObject*)obj);
			size_t i;

			for (i = 0; i < size / sizeof (void*) && i < 24; ++i) {
				const char *n = sgen_client_field_name_for_offset (vtable, (int)(i * sizeof (void*)));
				SGEN_LOG (0, "    [%02d] off %3d %-28s = %p", (int)i, (int)(i * sizeof (void*)),
						n ? n : "-", ((void**)obj) [i]);
			}

			/* The first words at the bad pointer say whether it is an object
			 * start the nursery walk failed to find, or memory that holds no
			 * object at all. */
			SGEN_LOG (0, "    [tgt] %p = %p %p %p %p", ptr,
					((void**)ptr) [0], ((void**)ptr) [1], ((void**)ptr) [2], ((void**)ptr) [3]);

			/*
			 * Whether the target reads back as a live object. The verdict above
			 * rests on an exact match against a linear walk of the nursery, so a
			 * walk that has lost step calls every real object after it invalid.
			 * A readable class name here says the walk is what is wrong.
			 */
			{
				mword w = ((mword*)ptr) [0];
				gpointer vt = (gpointer)SGEN_POINTER_UNTAG_ALL (w);
				MEMORY_BASIC_INFORMATION mbi;

				if (w && !(w & 7) && VirtualQuery (vt, &mbi, sizeof (mbi)) == sizeof (mbi) &&
						mbi.State == MEM_COMMIT && !(mbi.Protect & PAGE_GUARD) &&
						(mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE))) {
					MonoClass *klass = ((MonoVTable*)vt)->klass;

					if (klass && VirtualQuery (klass, &mbi, sizeof (mbi)) == sizeof (mbi) &&
							mbi.State == MEM_COMMIT && !(mbi.Protect & PAGE_GUARD))
						SGEN_LOG (0, "    [asobj] %p reads as %s.%s (vtable %p)", ptr,
								m_class_get_name_space (klass), m_class_get_name (klass), vt);
					else
						SGEN_LOG (0, "    [asobj] %p vtable %p has no readable class", ptr, vt);
				} else {
					SGEN_LOG (0, "    [asobj] %p word %p is not a vtable", ptr, (void*)w);
				}
			}

			/* Whether a registered root -- static field storage among them --
			 * holds the same bad value. Scanned word by word rather than
			 * through each root's descriptor, so a slot the descriptor fails to
			 * mark is found too. */
			{
				int root_type;
				int hits = 0;

				for (root_type = 0; root_type < ROOT_TYPE_NUM; ++root_type) {
					void **start_root;
					RootRecord *root;

					SGEN_HASH_TABLE_FOREACH (&sgen_roots_hash [root_type], void **, start_root, RootRecord *, root) {
						void **p;

						for (p = start_root; p < (void**)root->end_root; ++p) {
							if (*p != ptr)
								continue;
							hits++;
							SGEN_LOG (0, "    [root] type=%d range %p-%p slot %p word %d desc %p",
									root_type, (void*)start_root, (void*)root->end_root,
									(void*)p, (int)(p - start_root), (void*)root->root_desc);
						}
					} SGEN_HASH_TABLE_FOREACH_END;
				}
				SGEN_LOG (0, "    [root] %d registered root slot(s) hold %p", hits, ptr);
			}

			sgen_client_report_static_source (vtable, (int)((char*)slot - obj), ptr);
			sgen_dbg_report_moves (ptr);
			sgen_dbg_find_gchandles_holding (ptr);
			dbg_find_ptr_on_threads (ptr);
			dbg_find_ptr_in_address_space (ptr);
		}
	}
#endif /* SGEN_HEAP_FORENSICS */

	broken_heap = TRUE;
}

static void
missing_remset_spew (char *obj, char **slot)
{
	char *ptr = *slot;
	GCVTable vtable = LOAD_VTABLE ((GCObject*)obj);

	SGEN_LOG (0, "Oldspace->newspace reference %p at offset %ld in object %p (%s.%s) not found in remsets.",
			ptr, (long)((char*)slot - obj), obj,
			sgen_client_vtable_get_namespace (vtable), sgen_client_vtable_get_name (vtable));

	broken_heap = TRUE;
}

/*
FIXME Flag missing remsets due to pinning as non fatal
*/
#undef HANDLE_PTR
#define HANDLE_PTR(ptr,obj)	do {					\
		if (*(char**)ptr) {					\
			if (!is_valid_object_pointer (*(char**)ptr)) {	\
				bad_pointer_spew ((char*)obj, (char**)ptr); \
			} else if (!sgen_ptr_in_nursery (obj) && sgen_ptr_in_nursery ((char*)*ptr)) { \
				if (!allow_missing_pinned && !SGEN_OBJECT_IS_PINNED (*(ptr)) && !sgen_get_remset ()->find_address ((char*)(ptr)) && !sgen_cement_lookup (*(ptr))) \
					missing_remset_spew ((char*)obj, (char**)ptr); \
			}						\
		}							\
	} while (0)

static void
verify_object_pointers_callback (GCObject *obj, size_t size, void *data)
{
	char *start = (char*)obj;
	gboolean allow_missing_pinned = (gboolean) (size_t) data;
	SgenDescriptor desc = sgen_obj_get_descriptor_safe (obj);

#include "sgen-scan-object.h"
}

/*
FIXME:
-This heap checker is racy regarding inlined write barriers and other JIT tricks that
depend on OP_DUMMY_USE.
*/
void
sgen_check_whole_heap (gboolean allow_missing_pinned)
{
	setup_valid_nursery_objects ();

	broken_heap = FALSE;
	sgen_scan_area_with_callback (sgen_nursery_section->data, sgen_nursery_section->end_data, verify_object_pointers_callback, (void*) (size_t) allow_missing_pinned, FALSE, TRUE);
	sgen_major_collector.iterate_objects (ITERATE_OBJECTS_SWEEP_ALL, verify_object_pointers_callback, (void*) (size_t) allow_missing_pinned);
	sgen_los_iterate_objects (verify_object_pointers_callback, (void*) (size_t) allow_missing_pinned);

	g_assert (!broken_heap);
}

static gboolean
ptr_in_heap (char *object)
{
	if (sgen_ptr_in_nursery (object))
		return TRUE;
	
	if (sgen_los_is_valid_object (object))
		return TRUE;

	if (sgen_major_collector.is_valid_object (object))
		return TRUE;
	return FALSE;
}

/*
 * sgen_check_objref:
 *   Do consistency checks on the object reference OBJ. Assert on failure.
 */
void
sgen_check_objref (char *obj)
{
	g_assert (ptr_in_heap (obj));
}

static void
find_pinning_ref_from_thread (char *obj, size_t size)
{
#ifndef SGEN_WITHOUT_MONO
	char *endobj = obj + size;

	FOREACH_THREAD_EXCLUDE (info, MONO_THREAD_INFO_FLAGS_NO_GC) {
		mword *ctxstart, *ctxcurrent, *ctxend;
		char **start = (char**)info->client_info.stack_start;
		if (info->client_info.skip)
			continue;
		while (start < (char**)info->client_info.info.stack_end) {
			if (*start >= obj && *start < endobj)
				SGEN_LOG (0, "Object %p referenced in thread %p (id %p) at %p, stack: %p-%p", obj, info, (gpointer)mono_thread_info_get_tid (info), start, info->client_info.stack_start, info->client_info.info.stack_end);
			start++;
		}

		for (ctxstart = ctxcurrent = (mword*) &info->client_info.ctx, ctxend = (mword*) (&info->client_info.ctx + 1); ctxcurrent < ctxend; ctxcurrent ++) {
			mword w = *ctxcurrent;

			if (w >= (mword)obj && w < (mword)obj + size)
				SGEN_LOG (0, "Object %p referenced in saved reg %d of thread %p (id %p)", obj, (int) (ctxcurrent - ctxstart), info, (gpointer)(gsize)mono_thread_info_get_tid (info));
		}
	} FOREACH_THREAD_END
#endif
}

/*
 * Debugging function: find in the conservative roots where @obj is being pinned.
 */
static G_GNUC_UNUSED void
find_pinning_reference (char *obj, size_t size)
{
	char **start;
	RootRecord *root;
	char *endobj = obj + size;

	SGEN_HASH_TABLE_FOREACH (&sgen_roots_hash [ROOT_TYPE_NORMAL], char **, start, RootRecord *, root) {
		/* if desc is non-null it has precise info */
		if (!root->root_desc) {
			while (start < (char**)root->end_root) {
				if (*start >= obj && *start < endobj) {
					SGEN_LOG (0, "Object %p referenced in pinned roots %p-%p\n", obj, start, root->end_root);
				}
				start++;
			}
		}
	} SGEN_HASH_TABLE_FOREACH_END;

	find_pinning_ref_from_thread (obj, size);
}

#undef HANDLE_PTR
#define HANDLE_PTR(ptr,obj)	do {					\
		char* __target = *(char**)ptr;				\
		if (__target) {						\
			if (sgen_ptr_in_nursery (__target)) {		\
				g_assert (!SGEN_OBJECT_IS_FORWARDED (__target)); \
			} else {					\
				mword __size = sgen_safe_object_get_size ((GCObject*)__target); \
				if (__size <= SGEN_MAX_SMALL_OBJ_SIZE)	\
					g_assert (sgen_major_collector.is_object_live ((GCObject*)__target)); \
				else					\
					g_assert (sgen_los_object_is_pinned ((GCObject*)__target)); \
			}						\
		}							\
	} while (0)

static void
check_marked_callback (GCObject *obj, size_t size, void *dummy)
{
	char *start = (char*)obj;
	gboolean flag = (gboolean) (size_t) dummy;
	SgenDescriptor desc;

	if (sgen_ptr_in_nursery (start)) {
		if (flag)
			SGEN_ASSERT (0, SGEN_OBJECT_IS_PINNED (obj), "All objects remaining in the nursery must be pinned");
	} else if (flag) {
		if (!sgen_los_object_is_pinned (obj))
			return;
	} else {
		if (!sgen_major_collector.is_object_live (obj))
			return;
	}

	desc = sgen_obj_get_descriptor_safe (obj);

#include "sgen-scan-object.h"
}

void
sgen_check_heap_marked (gboolean nursery_must_be_pinned)
{
	setup_valid_nursery_objects ();

	iterate_valid_nursery_objects (check_marked_callback, (void*)(size_t)nursery_must_be_pinned);
	sgen_major_collector.iterate_objects (ITERATE_OBJECTS_SWEEP_ALL, check_marked_callback, (void*)FALSE);
	sgen_los_iterate_objects (check_marked_callback, (void*)TRUE);
}

static void
check_nursery_objects_untag_callback (char *obj, size_t size, void *data)
{
	g_assert (!SGEN_OBJECT_IS_FORWARDED (obj));
	g_assert (!SGEN_OBJECT_IS_PINNED (obj));
}

void
sgen_check_nursery_objects_untag (void)
{
	sgen_clear_nursery_fragments ();
	sgen_scan_area_with_callback (sgen_nursery_section->data, sgen_nursery_section->end_data,
			(IterateObjectCallbackFunc)check_nursery_objects_untag_callback, NULL, FALSE, TRUE);
}

static void
verify_scan_starts (char *start, char *end)
{
	size_t i;

	for (i = 0; i < sgen_nursery_section->num_scan_start; ++i) {
		char *addr = sgen_nursery_section->scan_starts [i];
		if (addr > start && addr < end)
			SGEN_LOG (0, "NFC-BAD SCAN START [%lu] %p for obj [%p %p]", (unsigned long)i, addr, start, end);
	}
}

void
sgen_debug_verify_nursery (gboolean do_dump_nursery_content)
{
	char *start, *end, *cur, *hole_start;

	if (sgen_nursery_canaries_enabled ())
		SGEN_LOG (0, "Checking nursery canaries...");

	/*This cleans up unused fragments */
	sgen_nursery_allocator_prepare_for_pinning ();

	hole_start = start = cur = sgen_get_nursery_start ();
	end = sgen_get_nursery_end ();

	while (cur < end) {
		size_t ss, size;
		gboolean is_array_fill;

		if (!*(void**)cur) {
			cur += sizeof (void*);
			continue;
		}

		if (object_is_forwarded (cur))
			SGEN_LOG (0, "FORWARDED OBJ %p", cur);
		else if (object_is_pinned (cur))
			SGEN_LOG (0, "PINNED OBJ %p", cur);

		ss = safe_object_get_size ((GCObject*)cur);
		size = SGEN_ALIGN_UP (ss);
		verify_scan_starts (cur, cur + size);
		is_array_fill = sgen_client_object_is_array_fill ((GCObject*)cur);
		if (do_dump_nursery_content) {
			GCVTable vtable = SGEN_LOAD_VTABLE ((GCObject*)cur);
			if (cur > hole_start)
				SGEN_LOG (0, "HOLE [%p %p %d]", hole_start, cur, (int)(cur - hole_start));
			SGEN_LOG (0, "OBJ  [%p %p %d %d %s.%s %d]", cur, cur + size, (int)size, (int)ss,
					sgen_client_vtable_get_namespace (vtable), sgen_client_vtable_get_name (vtable),
					is_array_fill);
		}
		if (sgen_nursery_canaries_enabled () && !is_array_fill) {
			CHECK_CANARY_FOR_OBJECT ((GCObject*)cur, TRUE);
			CANARIFY_SIZE (size);
		}
		cur += size;
		hole_start = cur;
	}
}

/*
 * Checks that no objects in the nursery are fowarded or pinned.  This
 * is a precondition to restarting the mutator while doing a
 * concurrent collection.  Note that we don't clear fragments because
 * we depend on that having happened earlier.
 */
void
sgen_debug_check_nursery_is_clean (void)
{
	char *end, *cur;

	cur = sgen_get_nursery_start ();
	end = sgen_get_nursery_end ();

	while (cur < end) {
		size_t size;

		if (!*(void**)cur) {
			cur += sizeof (void*);
			continue;
		}

		g_assert (!object_is_forwarded (cur));
		g_assert (!object_is_pinned (cur));

		size = SGEN_ALIGN_UP (safe_object_get_size ((GCObject*)cur));
		verify_scan_starts (cur, cur + size);

		cur += size;
	}
}

static gboolean scan_object_for_specific_ref_precise = TRUE;

#undef HANDLE_PTR
#define HANDLE_PTR(ptr,obj) do {					\
		if ((GCObject*)*(ptr) == key) {				\
			GCVTable vtable = SGEN_LOAD_VTABLE (*(ptr));	\
			g_print ("found ref to %p in object %p (%s.%s) at offset %ld\n", \
					key, (obj), sgen_client_vtable_get_namespace (vtable), sgen_client_vtable_get_name (vtable), (long)(((char*)(ptr) - (char*)(obj)))); \
		}							\
	} while (0)

static void
scan_object_for_specific_ref (GCObject *obj, GCObject *key)
{
	GCObject *forwarded;

	if ((forwarded = SGEN_OBJECT_IS_FORWARDED (obj)))
		obj = forwarded;

	if (scan_object_for_specific_ref_precise) {
		char *start = (char*)obj;
		SgenDescriptor desc = sgen_obj_get_descriptor_safe (obj);
		#include "sgen-scan-object.h"
	} else {
		mword *words = (mword*)obj;
		size_t size = safe_object_get_size (obj);
		int i;
		for (i = 0; i < size / sizeof (mword); ++i) {
			if (words [i] == (mword)key) {
				GCVTable vtable = SGEN_LOAD_VTABLE (obj);
				g_print ("found possible ref to %p in object %p (%s.%s) at offset %ld\n",
						key, obj, sgen_client_vtable_get_namespace (vtable), sgen_client_vtable_get_name (vtable), (long)(i * sizeof (mword)));
			}
		}
	}
}

static void
scan_object_for_specific_ref_callback (GCObject *obj, size_t size, GCObject *key)
{
	scan_object_for_specific_ref (obj, key);
}

static void
check_root_obj_specific_ref (RootRecord *root, GCObject *key, GCObject *obj)
{
	if (key != obj)
		return;
	g_print ("found ref to %p in root record %p\n", key, root);
}

static GCObject *check_key = NULL;
static RootRecord *check_root = NULL;

static void
check_root_obj_specific_ref_from_marker (GCObject **obj, void *gc_data)
{
	check_root_obj_specific_ref (check_root, check_key, *obj);
}

static void
scan_roots_for_specific_ref (GCObject *key, int root_type)
{
	void **start_root;
	RootRecord *root;
	check_key = key;

	SGEN_HASH_TABLE_FOREACH (&sgen_roots_hash [root_type], void **, start_root, RootRecord *, root) {
		SgenDescriptor desc = root->root_desc;

		check_root = root;

		switch (desc & ROOT_DESC_TYPE_MASK) {
		case ROOT_DESC_BITMAP:
			desc >>= ROOT_DESC_TYPE_SHIFT;
			while (desc) {
				if (desc & 1)
					check_root_obj_specific_ref (root, key, (GCObject *)*start_root);
				desc >>= 1;
				start_root++;
			}
			return;
		case ROOT_DESC_COMPLEX: {
			gsize *bitmap_data = (gsize *)sgen_get_complex_descriptor_bitmap (desc);
			int bwords = (int) ((*bitmap_data) - 1);
			void **start_run = start_root;
			bitmap_data++;
			while (bwords-- > 0) {
				gsize bmap = *bitmap_data++;
				void **objptr = start_run;
				while (bmap) {
					if (bmap & 1)
						check_root_obj_specific_ref (root, key, (GCObject *)*objptr);
					bmap >>= 1;
					++objptr;
				}
				start_run += GC_BITS_PER_WORD;
			}
			break;
		}
		case ROOT_DESC_VECTOR: {
			void **p;

			for (p = start_root; p < (void**)root->end_root; p++) {
				if (*p)
					check_root_obj_specific_ref (root, key, (GCObject *)*p);
			}
			break;
		}
		case ROOT_DESC_USER: {
			SgenUserRootMarkFunc marker = sgen_get_user_descriptor_func (desc);
			marker (start_root, check_root_obj_specific_ref_from_marker, NULL);
			break;
		}
		case ROOT_DESC_RUN_LEN:
			g_assert_not_reached ();
		default:
			g_assert_not_reached ();
		}
	} SGEN_HASH_TABLE_FOREACH_END;

	check_key = NULL;
	check_root = NULL;
}

void
mono_gc_scan_for_specific_ref (GCObject *key, gboolean precise)
{
	void **ptr;
	RootRecord *root;

	scan_object_for_specific_ref_precise = precise;

	sgen_scan_area_with_callback (sgen_nursery_section->data, sgen_nursery_section->end_data,
			(IterateObjectCallbackFunc)scan_object_for_specific_ref_callback, key, TRUE, FALSE);

	sgen_major_collector.iterate_objects (ITERATE_OBJECTS_SWEEP_ALL, (IterateObjectCallbackFunc)scan_object_for_specific_ref_callback, key);

	sgen_los_iterate_objects ((IterateObjectCallbackFunc)scan_object_for_specific_ref_callback, key);

	scan_roots_for_specific_ref (key, ROOT_TYPE_NORMAL);
	scan_roots_for_specific_ref (key, ROOT_TYPE_WBARRIER);

	SGEN_HASH_TABLE_FOREACH (&sgen_roots_hash [ROOT_TYPE_PINNED], void **, ptr, RootRecord *, root) {
		while (ptr < (void**)root->end_root) {
			check_root_obj_specific_ref (root, (GCObject *)*ptr, key);
			++ptr;
		}
	} SGEN_HASH_TABLE_FOREACH_END;

	if (sgen_is_world_stopped ())
		find_pinning_ref_from_thread ((char*)key, sizeof (GCObject));
}

#ifndef SGEN_WITHOUT_MONO

static MonoDomain *check_domain = NULL;

static void
check_obj_not_in_domain (MonoObject **o)
{
	g_assert (((*o))->vtable->domain != check_domain);
}


static void
check_obj_not_in_domain_callback (GCObject **o, void *gc_data)
{
	g_assert ((*o)->vtable->domain != check_domain);
}

void
sgen_scan_for_registered_roots_in_domain (MonoDomain *domain, int root_type)
{
	void **start_root;
	RootRecord *root;
	check_domain = domain;
	SGEN_HASH_TABLE_FOREACH (&sgen_roots_hash [root_type], void **, start_root, RootRecord *, root) {
		SgenDescriptor desc = root->root_desc;

		/* The MonoDomain struct is allowed to hold
		   references to objects in its own domain. */
		if (start_root == (void**)domain)
			continue;

		switch (desc & ROOT_DESC_TYPE_MASK) {
		case ROOT_DESC_BITMAP:
			desc >>= ROOT_DESC_TYPE_SHIFT;
			while (desc) {
				if ((desc & 1) && *start_root)
					check_obj_not_in_domain ((MonoObject **)*start_root);
				desc >>= 1;
				start_root++;
			}
			break;
		case ROOT_DESC_COMPLEX: {
			gsize *bitmap_data = (gsize *)sgen_get_complex_descriptor_bitmap (desc);
			int bwords = (int)((*bitmap_data) - 1);
			void **start_run = start_root;
			bitmap_data++;
			while (bwords-- > 0) {
				gsize bmap = *bitmap_data++;
				void **objptr = start_run;
				while (bmap) {
					if ((bmap & 1) && *objptr)
						check_obj_not_in_domain ((MonoObject **)*objptr);
					bmap >>= 1;
					++objptr;
				}
				start_run += GC_BITS_PER_WORD;
			}
			break;
		}
		case ROOT_DESC_VECTOR: {
			void **p;

			for (p = start_root; p < (void**)root->end_root; p++) {
				if (*p)
					check_obj_not_in_domain ((MonoObject **)*p);
			}
			break;
		}
		case ROOT_DESC_USER: {
			SgenUserRootMarkFunc marker = sgen_get_user_descriptor_func (desc);
			marker (start_root, check_obj_not_in_domain_callback, NULL);
			break;
		}
		case ROOT_DESC_RUN_LEN:
			g_assert_not_reached ();
		default:
			g_assert_not_reached ();
		}
	} SGEN_HASH_TABLE_FOREACH_END;

	check_domain = NULL;
}

static gboolean
is_xdomain_ref_allowed (GCObject **ptr, GCObject *obj, MonoDomain *domain)
{
#ifndef ENABLE_NETCORE
	MonoObject *o = (MonoObject*)(obj);
	size_t offset = (char*)(ptr) - (char*)o;

	if (o->vtable->klass == mono_defaults.thread_class && offset == G_STRUCT_OFFSET (MonoThread, internal_thread))
		return TRUE;
	if (o->vtable->klass == mono_defaults.internal_thread_class && offset == G_STRUCT_OFFSET (MonoInternalThread, current_appcontext))
		return TRUE;

#ifndef DISABLE_REMOTING
	if (m_class_get_supertypes (mono_defaults.real_proxy_class) && mono_class_has_parent_fast (o->vtable->klass, mono_defaults.real_proxy_class) &&
			offset == G_STRUCT_OFFSET (MonoRealProxy, unwrapped_server))
		return TRUE;
#endif
#endif
	return FALSE;
}

static void
check_reference_for_xdomain (GCObject **ptr, GCObject *obj, MonoDomain *domain)
{
	MonoObject *ref = *ptr;
	size_t offset = (char*)(ptr) - (char*)obj;
	MonoClass *klass;
	MonoClassField *field;
	char *str;

	if (!ref || ref->vtable->domain == domain)
		return;
	if (is_xdomain_ref_allowed (ptr, obj, domain))
		return;

	field = NULL;
	for (klass = obj->vtable->klass; klass; klass = m_class_get_parent (klass)) {
		int i;

		int fcount = mono_class_get_field_count (klass);
		MonoClassField *klass_fields = m_class_get_fields (klass);
		for (i = 0; i < fcount; ++i) {
			if (klass_fields[i].offset == offset) {
				field = &klass_fields[i];
				break;
			}
		}
		if (field)
			break;
	}

	if (ref->vtable->klass == mono_defaults.string_class) {
		ERROR_DECL (error);
		str = mono_string_to_utf8_checked_internal ((MonoString*)ref, error);
		mono_error_cleanup (error);
	} else
		str = NULL;
	g_print ("xdomain reference in %p (%s.%s) at offset %d (%s) to %p (%s.%s) (%s)  -  pointed to by:\n",
			obj, m_class_get_name_space (obj->vtable->klass), m_class_get_name (obj->vtable->klass),
			offset, field ? field->name : "",
			ref, m_class_get_name_space (ref->vtable->klass), m_class_get_name (ref->vtable->klass), str ? str : "");
	mono_gc_scan_for_specific_ref (obj, TRUE);
	if (str)
		g_free (str);
}

#undef HANDLE_PTR
#define HANDLE_PTR(ptr,obj)	check_reference_for_xdomain ((ptr), (obj), domain)

static void
scan_object_for_xdomain_refs (GCObject *obj, mword size, void *data)
{
	char *start = (char*)obj;
	MonoVTable *vt = SGEN_LOAD_VTABLE (obj);
	MonoDomain *domain = vt->domain;
	SgenDescriptor desc = sgen_vtable_get_descriptor (vt);

	#include "sgen-scan-object.h"
}

void
sgen_check_for_xdomain_refs (void)
{
	sgen_scan_area_with_callback (sgen_nursery_section->data, sgen_nursery_section->end_data,
			(IterateObjectCallbackFunc)scan_object_for_xdomain_refs, NULL, FALSE, TRUE);

	sgen_major_collector.iterate_objects (ITERATE_OBJECTS_SWEEP_ALL, (IterateObjectCallbackFunc)scan_object_for_xdomain_refs, NULL);

	sgen_los_iterate_objects ((IterateObjectCallbackFunc)scan_object_for_xdomain_refs, NULL);
}

#endif

/* If not null, dump the heap after each collection into this file */
static FILE *heap_dump_file = NULL;

void
sgen_dump_occupied (char *start, char *end, char *section_start)
{
	fprintf (heap_dump_file, "<occupied offset=\"%ld\" size=\"%ld\"/>\n", (long)(start - section_start), (long)(end - start));
}

void
sgen_dump_section (GCMemSection *section, const char *type)
{
	char *start = section->data;
	char *end = section->end_data;
	char *occ_start = NULL;

	fprintf (heap_dump_file, "<section type=\"%s\" size=\"%lu\">\n", type, (unsigned long)(section->end_data - section->data));

	while (start < end) {
		guint size;
		//GCVTable vt;
		//MonoClass *class;

		if (!*(void**)start) {
			if (occ_start) {
				sgen_dump_occupied (occ_start, start, section->data);
				occ_start = NULL;
			}
			start += sizeof (void*); /* should be ALLOC_ALIGN, really */
			continue;
		}

		if (!occ_start)
			occ_start = start;

		//vt = SGEN_LOAD_VTABLE (start);
		//class = vt->klass;

		size = SGEN_ALIGN_UP (safe_object_get_size ((GCObject*) start));

		/*
		fprintf (heap_dump_file, "<object offset=\"%d\" class=\"%s.%s\" size=\"%d\"/>\n",
				start - section->data,
				vt->klass->name_space, vt->klass->name,
				size);
		*/

		start += size;
	}
	if (occ_start)
		sgen_dump_occupied (occ_start, start, section->data);

	fprintf (heap_dump_file, "</section>\n");
}

static void
dump_object (GCObject *obj, gboolean dump_location)
{
#ifndef SGEN_WITHOUT_MONO
	static char class_name [1024];

	MonoClass *klass = mono_object_class (obj);
	int i, j;

	/*
	 * Python's XML parser is too stupid to parse angle brackets
	 * in strings, so we just ignore them;
	 */
	i = j = 0;
	while (m_class_get_name (klass) [i] && j < sizeof (class_name) - 1) {
		if (!strchr ("<>\"", m_class_get_name (klass) [i]))
			class_name [j++] = m_class_get_name (klass) [i];
		++i;
	}
	g_assert (j < sizeof (class_name));
	class_name [j] = 0;

	fprintf (heap_dump_file, "<object class=\"%s.%s\" size=\"%ld\"",
			m_class_get_name_space (klass), class_name,
			(long)safe_object_get_size (obj));
	if (dump_location) {
		const char *location;
		if (sgen_ptr_in_nursery (obj))
			location = "nursery";
		else if (safe_object_get_size (obj) <= SGEN_MAX_SMALL_OBJ_SIZE)
			location = "major";
		else
			location = "LOS";
		fprintf (heap_dump_file, " location=\"%s\"", location);
	}
	fprintf (heap_dump_file, "/>\n");
#endif
}

static void
dump_object_callback (GCObject *obj, size_t size, gboolean dump_location)
{
	dump_object (obj, dump_location);
}

void
sgen_debug_enable_heap_dump (const char *filename)
{
	heap_dump_file = fopen (filename, "w");
	if (heap_dump_file) {
		fprintf (heap_dump_file, "<sgen-dump>\n");
		sgen_pin_stats_enable ();
	}
}

void
sgen_debug_dump_heap (const char *type, int num, const char *reason)
{
	SgenPointerQueue *pinned_objects;
	int i;

	if (!heap_dump_file)
		return;

	fprintf (heap_dump_file, "<collection type=\"%s\" num=\"%d\"", type, num);
	if (reason)
		fprintf (heap_dump_file, " reason=\"%s\"", reason);
	fprintf (heap_dump_file, ">\n");
#ifndef SGEN_WITHOUT_MONO
	fprintf (heap_dump_file, "<other-mem-usage type=\"mempools\" size=\"%ld\"/>\n", mono_mempool_get_bytes_allocated ());
#endif
	sgen_dump_internal_mem_usage (heap_dump_file);
	fprintf (heap_dump_file, "<pinned type=\"stack\" bytes=\"%lu\"/>\n", (unsigned long)sgen_pin_stats_get_pinned_byte_count (PIN_TYPE_STACK));
	/* fprintf (heap_dump_file, "<pinned type=\"static-data\" bytes=\"%d\"/>\n", pinned_byte_counts [PIN_TYPE_STATIC_DATA]); */
	fprintf (heap_dump_file, "<pinned type=\"other\" bytes=\"%lu\"/>\n", (unsigned long)sgen_pin_stats_get_pinned_byte_count (PIN_TYPE_OTHER));

	fprintf (heap_dump_file, "<pinned-objects>\n");
	pinned_objects = sgen_pin_stats_get_object_list ();
	for (i = 0; i < pinned_objects->next_slot; ++i)
		dump_object ((GCObject *)pinned_objects->data [i], TRUE);
	fprintf (heap_dump_file, "</pinned-objects>\n");

	sgen_dump_section (sgen_nursery_section, "nursery");

	sgen_major_collector.dump_heap (heap_dump_file);

	fprintf (heap_dump_file, "<los>\n");
	sgen_los_iterate_objects ((IterateObjectCallbackFunc)dump_object_callback, (void*)FALSE);
	fprintf (heap_dump_file, "</los>\n");

	fprintf (heap_dump_file, "</collection>\n");
}

static GCObject *found_obj;

static void
find_object_for_ptr_callback (GCObject *obj, size_t size, void *user_data)
{
	char *ptr = (char *)user_data;

	if (ptr >= (char*)obj && ptr < (char*)obj + size) {
		g_assert (!found_obj);
		found_obj = obj;
	}
}

/* for use in the debugger */
GCObject*
sgen_find_object_for_ptr (char *ptr)
{
	if (ptr >= sgen_nursery_section->data && ptr < sgen_nursery_section->end_data) {
		found_obj = NULL;
		sgen_scan_area_with_callback (sgen_nursery_section->data, sgen_nursery_section->end_data,
				find_object_for_ptr_callback, ptr, TRUE, FALSE);
		if (found_obj)
			return found_obj;
	}

	found_obj = NULL;
	sgen_los_iterate_objects (find_object_for_ptr_callback, ptr);
	if (found_obj)
		return found_obj;

	/*
	 * Very inefficient, but this is debugging code, supposed to
	 * be called from gdb, so we don't care.
	 */
	found_obj = NULL;
	sgen_major_collector.iterate_objects (ITERATE_OBJECTS_SWEEP_ALL, find_object_for_ptr_callback, ptr);
	return found_obj;
}

#else

void
sgen_check_for_xdomain_refs (void)
{
}

void
sgen_check_heap_marked (gboolean nursery_must_be_pinned)
{
}

void
sgen_check_major_refs (void)
{
}

void
sgen_check_mod_union_consistency (void)
{
}

void
sgen_check_nursery_objects_untag (void)
{
}

void
sgen_check_remset_consistency (void)
{
}

void
sgen_check_whole_heap (gboolean allow_missing_pinned)
{
}

void
sgen_debug_check_nursery_is_clean (void)
{
}

void
sgen_debug_dump_heap (const char *type, int num, const char *reason)
{
}

void
sgen_debug_enable_heap_dump (const char *filename)
{
}

void
sgen_debug_verify_nursery (gboolean do_dump_nursery_content)
{
}

void
sgen_dump_occupied (char *start, char *end, char *section_start)
{
}

void
sgen_scan_for_registered_roots_in_domain (MonoDomain *domain, int root_type)
{
}

#endif /*DISABLE_SGEN_DEBUG_HELPERS */
#endif /*HAVE_SGEN_GC*/
