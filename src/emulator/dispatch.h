// This file is part of Oaklisp.
//
// This program is free software; you can redistribute it and/or
// modify it under the terms of the GNU General Public License as
// published by the Free Software Foundation; either version 2 of the
// License, or (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// The GNU GPL is available at http://www.gnu.org/licenses/gpl.html
// or from the Free Software Foundation, 59 Temple Place - Suite 330,
// Boston, MA 02111-1307, USA


/* Method search and the little accessors it is built on, shared by the
   interpreter (loop.c) and natively compiled code (native-ops.c), so
   that a stand-alone executable can link without the interpreter. */

#ifndef _DISPATCH_H_INCLUDED
#define _DISPATCH_H_INCLUDED

#include "config.h"
#include "data.h"

static inline ref_t
get_type(ref_t x)
{
  if (x & 0x1)
    {
      if (x & 0x2)
	return REF_SLOT(x, 0);
      else
	return *(e_subtype_table + ((x & SUBTAG_MASK) / 4));
    }
  else
    {
      if (x & 0x2)
	return e_loc_type;
      else
	return e_fixnum_type;
    }
}

static inline ref_t *
pcar(ref_t x)
{
  return &REF_SLOT(x, CONS_PAIR_CAR_OFF);
}

static inline ref_t *
pcdr(ref_t x)
{
  return &REF_SLOT(x, CONS_PAIR_CDR_OFF);
}

static inline ref_t
car(ref_t x)
{
  return *pcar(x);
}

static inline ref_t
cdr(ref_t x)
{
  return *pcdr(x);
}

/* ASSQ, refusing to run off a malformed list: false means ELT was not
   found and the list was malformed; otherwise *RESULT is the pair or
   NOTFOUND. */
extern bool assq_checked(ref_t elt, ref_t lis, ref_t notfound,
			 ref_t * result);

static inline ref_t
assqcdr(ref_t elt, ref_t lis, ref_t notfound)
{
  ref_t this;

  while (lis != e_nil)
    {
      this = car(lis);
      if (car(this) == elt)
	return cdr(this);
      lis = cdr(lis);
    }
  return notfound;
}

static inline int
lookup_bp_offset(ref_t y_type, ref_t meth_type)
{
  return assqcdr(meth_type,
		 REF_SLOT(y_type, TYPE_TYPE_BP_ALIST_OFF),
		 INT_TO_REF(0));
}

extern void find_method_type_pair(ref_t op, ref_t obj_type,
				  ref_t * method_ptr, ref_t * type_ptr);

/* Whether the type TYPE is TARGET or inherits from it.  FUNCALL reads
   an operation's cache slots, and ^SUPER searches a type's method
   alists, only for an object that passes this: a pair or a symbol in
   their place had its words past its end read as cache slots or alists
   (IN-4). */
extern bool oak_type_inherits(ref_t type, ref_t target);

/* An operation: of type OPERATION, the common case, or of a subtype. */
static inline bool
oak_operation_p(ref_t x)
{
  return REF_SLOT(x, 0) == e_operation_type
    || oak_type_inherits(REF_SLOT(x, 0), e_operation_type);
}

/* A type: an instance of TYPE (the type of OBJECT) or of a subtype. */
static inline bool
oak_type_p(ref_t x)
{
  ref_t type_type = REF_SLOT(e_object_type, 0);

  return TAG_IS(x, PTR_TAG)
    && (REF_SLOT(x, 0) == type_type
	|| oak_type_inherits(REF_SLOT(x, 0), type_type));
}

/* What a search for an operation's method saw as it began
   (oak_find_method), which a fill with its result must still find to
   commit (oak_mcache_fill): the one-entry cache's type slot, its
   stripe's sequence count, and the global cache's epoch.  A search
   that read the method alists while %INSTALL-METHOD-WITH-ENV was
   changing them would otherwise fill the caches with the old method
   after the change finished, for good (dispatch.c). */
typedef struct
{
  ref_t slot;
#ifdef THREADS
  size_t seq;
#endif
  size_t epoch;
} oak_mcache_ticket;

/* find_method_type_pair through the global method cache (dispatch.c),
   which every search on a miss of an operation's own cache goes
   through; oak_gmc_flush empties it, as every collection that frees or
   moves objects and every world load must.  *TICKET is for the fill
   that follows. */
extern bool oak_find_method(ref_t op, ref_t obj_type,
			    ref_t * method_ptr, ref_t * type_ptr,
			    oak_mcache_ticket * ticket);
extern void oak_gmc_flush(void);
extern void oak_find_super_method(ref_t op, ref_t type,
				  ref_t * method_ptr, ref_t * type_ptr);

/* An operation's one-entry method cache (OP_TYPE_METH_CACHE): the
   method and bp offset for the type of its last argument.  With
   THREADS a fill is guarded by a sequence count striped by operation
   address: a reader trusts the three slots only if the count is the
   same even number before and after reading them (the type slot alone
   cannot guard them: a fill for another type writes the method and
   offset before the type).  oak_mcache_read is the read: true with
   *METHOD and *OFFSET when the cache is aimed at Y_TYPE, consistently;
   oak_mcache_fill records a search's result, leaving the cache alone
   when another fill has it or has had it since the search began, or
   when the type slot has changed since then. */
#ifdef THREADS
#include "oak-atomic.h"
#define MCACHE_STRIPES 1024
extern size_t mcache_seq[MCACHE_STRIPES];
#define MCACHE_SEQ(op) \
  (&mcache_seq[((unsigned long)(op) >> 4) & (MCACHE_STRIPES - 1)])
#endif

static inline bool
oak_mcache_read(ref_t op, ref_t y_type, ref_t * method, ref_t * offset)
{
#ifdef THREADS
  size_t *seqp = MCACHE_SEQ(op);
  size_t seq1 = OAK_ATOMIC_LOAD_REF(seqp);
  ref_t cached_type = OAK_ATOMIC_LOAD_REF(&REF_SLOT(op, OPERATION_CACHE_TYPE_OFF));

  if ((seq1 & 1) || y_type != cached_type)
    return false;
  *method = OAK_ATOMIC_LOAD_REF(&REF_SLOT(op, OPERATION_CACHE_METH_OFF));
  *offset = OAK_ATOMIC_LOAD_REF(&REF_SLOT(op, OPERATION_CACHE_TYPE_OFF_OFF));
  OAK_ATOMIC_FENCE_ACQUIRE();
  return OAK_ATOMIC_LOAD_REF(seqp) == seq1
    && y_type == OAK_ATOMIC_LOAD_REF(&REF_SLOT(op, OPERATION_CACHE_TYPE_OFF));
#else
  if (y_type != REF_SLOT(op, OPERATION_CACHE_TYPE_OFF))
    return false;
  *method = REF_SLOT(op, OPERATION_CACHE_METH_OFF);
  *offset = REF_SLOT(op, OPERATION_CACHE_TYPE_OFF_OFF);
  return true;
#endif
}

extern void oak_mcache_fill(ref_t op, ref_t y_type, ref_t method,
			    ref_t offset, const oak_mcache_ticket * ticket);

/* For natively compiled code (oak-native.h): the method as FUNCALL
   finds it, filling the cache; e_nil when there is none. */
extern ref_t oak_native_find_method(ref_t op, ref_t y_type, ref_t * offset);

#endif
