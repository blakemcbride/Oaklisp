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


/*********************************************************************
 * Copyright (c) by Barak A. Pearlmutter and Kevin J. Lang, 1987-99. *
 * Copyright (c) by Alex Stuebinger, 1998-99.                        *
 * Distributed under the GNU General Public License v2 or later      *
 *********************************************************************/

#define _REENTRANT

#include <stddef.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#ifndef FAST
#undef NDEBUG
#endif
#include <assert.h>
#include <setjmp.h>

#include "config.h"
#include "oak-atomic.h"
#include "data.h"
#include "stacks.h"
#include "stacks-loop.h"

/* A call that may block, made as a parked thread (threads.h): a
   collection in another thread need not wait for it. */
#ifdef THREADS
#define BLOCKING(...)							\
  do {									\
    UNLOCALIZE_ALL();							\
    OAK_BLOCKING(__VA_ARGS__);						\
    LOCALIZE_ALL();							\
  } while (0)
#else
#define BLOCKING(...)	OAK_BLOCKING(__VA_ARGS__)
#endif

#include "gc.h"
#include "signals.h"
#include "timers.h"
#include "weak.h"
#include "worldio.h"
#include "loop.h"
#include "cmdline.h"
#include "xmalloc.h"
#include "lineedit.h"
#ifdef USE_MARK_SWEEP
#include "gc-ms.h"
#endif
#include "native.h"
#include "dispatch.h"
#include "native-ops.h"

#ifndef FAST
#include "instr.h"
#endif

#ifndef ENABLE_TIMER
#define ENABLE_TIMER	1
#endif

/* The alarm clock's locals and their per-thread home (stacks-loop.h). */
#if defined(THREADS) && ENABLE_TIMER
#define LOCALIZE_TIMER()				\
{	timer_counter = reg_set->timer_counter;		\
	timer_increment = reg_set->timer_increment;	\
}
#define UNLOCALIZE_TIMER()				\
{	reg_set->timer_counter = timer_counter;		\
	reg_set->timer_increment = timer_increment;	\
}
#else
#define LOCALIZE_TIMER()
#define UNLOCALIZE_TIMER()
#endif

/* How many instructions the interpreter has to execute after a crash
   recovery before the crash is no longer considered "consecutive". */
#define CRASH_PROGRESS_INSTRS 1024

/* The trace flags and dump switches live in data.c, and the world
   dump's lock in threads.c, so that an executable without the
   interpreter still links them. */

#ifdef FAST
#define maybe_put(x,s)
#else
static inline void
maybe_put(bool v, char *s)
{
  if (v)
    {
      printf("%s", s);
      fflush(stdout);
    }
}
#endif


/* Advance PC by i logical instructions, skipping gaps in 64-bit mode.
   On 32-bit, INSTR_STRIDE == INSTRS_PER_REF == 2 so this is a no-op. */
#if INSTR_STRIDE == INSTRS_PER_REF
#define INCREMENT_PC(pc,i) ((pc)+=(i))
#else
static inline instr_t* _advance_pc(instr_t* pc, int n) {
  unsigned sub = ((uintptr_t)pc / sizeof(instr_t)) % INSTR_STRIDE;
  int total = (int)sub + n;
  int ref_delta = (total >= 0)
    ? total / INSTRS_PER_REF
    : -((INSTRS_PER_REF - 1 - total) / INSTRS_PER_REF);
  int new_sub = total - ref_delta * INSTRS_PER_REF;
  return pc + ref_delta * INSTR_STRIDE + new_sub - (int)sub;
}
#define INCREMENT_PC(pc,i) ((pc) = _advance_pc((pc), (i)))
#endif


/* Advance PC over the padding before an inline ref: to the next ref
   boundary, if not on one.  The assembler pads with noops, which the
   emulator never executes because it skips them here. */
#define ALIGN_PC_TO_REF(pc) \
  ((pc) = (instr_t *)(((uintptr_t)(pc) + sizeof(ref_t) - 1) & ~(uintptr_t)(sizeof(ref_t) - 1)))

#define NEW_STORAGE e_uninitialized

#ifdef CHECK_STACK_BOUNDS
static inline void _check_val_bounds(ref_t *sp, int offset, ref_t *bp, int line) {
  if ((sp - offset) < bp) {
    fprintf(stderr, "STACK BOUNDS VIOLATION: sp=%p offset=%d bp=%p (sp-offset=%p) at line %d\n",
            (void*)sp, offset, (void*)bp, (void*)(sp-offset), line);
    abort();
  }
}
#endif

/* The operations' method caches are read here and filled through
   dispatch.h (oak_mcache_fill), which natively compiled code shares;
   with THREADS their sequence counts (mcache_seq) guard both. */

/* The OS threads running Oaklisp code (threads.c; 1 without threads). */
extern int oak_live_thread_count(void);

/* File handles are represented as Oaklisp fixnums. The three standard
   streams are hotwired to be 0, 1 and 2, so a world image dumped with
   the standard streams open (every one is) contains no host FILE *
   pointers, which vary by run. A FILE pointers are aligned, so its
   low bits are 0, so it looks like a fixnum anyway; and they're not
   at addresses 0,1,2. */

void
loop(ref_t initial_tos)
{
  instr_t instr;
  uint8_t op_field;
  uint8_t arg_field;

  /* trap_nargs is used by instructions when they trap, to tell the
     trap code about a property of the instruction.  (It might be
     better to instead the trap code look in a table.) */
  unsigned trap_nargs;

#ifdef THREADS
  int* my_index_p = oak_tls_get(index_key);
  int  my_index = *(my_index_p);
#endif

  ref_t x = INT_TO_REF(0);	/* x, y initialized for -Wall message */
  ref_t y = INT_TO_REF(0);

#if ENABLE_TIMER
#ifdef THREADS
  /* Alarms are per thread: each OS thread runs its own LOOP, and
     DISABLE-ALARMS in one thread's critical section must not be undone
     by another thread's ENABLE-ALARMS.  (Natively compiled code, which
     uses the globals, does not run with threads.) */
  unsigned timer_counter = 0;
  unsigned timer_increment = 0;
#else
#define timer_counter oak_timer_counter
#define timer_increment oak_timer_increment
#endif
#endif

  /* Instructions executed since the last crash recovery. */
  unsigned long crash_progress = 0;


  /* These are "local" versions of some globals, to make sure the C
     compiler can keep these in registers or on the stack instead of
     reloading from main memory. */

  instr_t *local_e_pc;

  ref_t *local_value_sp;
  ref_t *value_stack_bp = value_stack.bp;
  ref_t *value_stack_end = &value_stack.bp[value_stack.size];

  ref_t *local_context_sp;
  ref_t *context_stack_bp = context_stack.bp;
  ref_t *context_stack_end = &context_stack.bp[context_stack.size];

  LOCALIZE_ALL();

  /* This fixes a bug in which the initial CHECK-NARGS
     in the boot code tries to pop the operation and fails. */

  PUSHVAL_IMM(INT_TO_REF(4321));
  PUSHVAL(initial_tos);

  /* These TRAPx(n) macros jump to the trap code, notifying it that x
     arguments have been popped off the stack and need to be put back
     on (these are in the variables x, ...) and that the trap operation
     should be called with the top n guys on the stack as arguments. */


#define TRAP0(N) {trap_nargs=((N)); goto arg0_tt;}
#define TRAP1(N) {trap_nargs=((N)); goto arg1_tt;}

#define TRAP0_IF(C,N) {if ((C)) TRAP0((N));}
#define TRAP1_IF(C,N) {if ((C)) TRAP1((N));}

#define CHECKTAG0(X,TAG,N) TRAP0_IF(!TAG_IS((X),(TAG)),(N))
#define CHECKTAG1(X,TAG,N) TRAP1_IF(!TAG_IS((X),(TAG)),(N))

#define CHECKCHAR0(X,N) \
    TRAP0_IF(!SUBTAG_IS((X),CHAR_SUBTAG),(N))

#define CHECKCHAR1(X,N) \
    TRAP1_IF(!SUBTAG_IS((X),CHAR_SUBTAG),(N))

#define CHECKTAGS1(X0,T0,X1,T1,N) \
    TRAP1_IF( !TAG_IS((X0),(T0)) || !TAG_IS((X1),(T1)), (N))

#define CHECKTAGS_INT_1(X0,X1,N) \
    TRAP1_IF( (((X0)|(X1)) & TAG_MASK) != 0, (N))


#define POLL_USER_SIGNALS()	if ((signal_poll_flag)			\
					THREADY( && (my_index == 0)))   \
					{goto intr_trap;}

#if ENABLE_TIMER
#define TIMEOUT	1000
/* Only while alarms are enabled: the counter may have passed TIMEOUT
   just before DISABLE-ALARMS, and the trap must not fire after it. */
#define POLL_TIMER_SIGNALS()	if (timer_counter > TIMEOUT && timer_increment) {goto intr_trap;}
#else /* not ENABLE_TIMER */
#define POLL_TIMER_SIGNALS()
#endif

#ifdef THREADS
#define POLL_GC_SIGNALS()	if (OAK_LOAD_RELAXED(&gc_pending)) {     \
				    value_stack.sp = local_value_sp;	     \
				    context_stack.sp = local_context_sp;     \
				    e_pc = local_e_pc;			     \
				    wait_for_gc();			     \
				    local_e_pc = e_pc;			     \
				    local_context_sp = context_stack.sp;     \
				    local_value_sp = value_stack.sp;	     \
				}
#else
#define POLL_GC_SIGNALS()
#endif

#define POLL_SIGNALS()		POLL_USER_SIGNALS() ;		\
				POLL_TIMER_SIGNALS() ;

  /* This is the big instruction fetch/execute loop. */

  if (!batch_mode) {
    /* Signal dispositions are process wide and only thread 0 ever
       polls signal_poll_flag (see POLL_USER_SIGNALS), so arming this
       again from a newly started thread would accomplish nothing
       except discarding a SIGINT that thread 0 has not yet noticed. */
    if (1 THREADY(&& (my_index == 0)))
      enable_signal_polling();
    enable_crash_recovery();
  }

  /* Set up crash recovery point.  If a fatal signal (SIGSEGV, SIGBUS,
     SIGFPE) fires, oak_longjmp returns here with a non-zero value. */
  if (oak_setjmp(crash_jmpbuf) != 0) {
    /* Returned from a fatal signal -- recover to Oaklisp debugger.

       The globals were refreshed from the loop's locals at the top of
       the faulting instruction (see the UNLOCALIZE_ALL below), so
       LOCALIZE_ALL() restores the state as of just before the fault;
       without that they would be arbitrarily stale and we would resume
       at a random old PC and fault again forever.

       The other loop locals are only assigned before oak_setjmp, so
       siglongjmp leaves them either restored from the jmp_buf or intact
       on this (unwound-to) frame -- but the standard calls that
       indeterminate for non-volatile automatics, so recompute the ones
       that matter. */
    reinstall_crash_handler();
    LOCALIZE_ALL();
    value_stack_bp = value_stack.bp;
    value_stack_end = &value_stack.bp[value_stack.size];
    context_stack_bp = context_stack.bp;
    context_stack_end = &context_stack.bp[context_stack.size];
#if ENABLE_TIMER
    timer_counter = 0;
#endif
#ifdef THREADS
    my_index_p = oak_tls_get(index_key);
    my_index = *(my_index_p);
#endif
    crash_progress = 0;
    crash_signal = 0;
    /* The saved PC points at the faulting instruction, but the trap
       entry below backs up one instruction (its callers reach it after
       the PC has already been advanced), so step over it first. */
    INCREMENT_PC(local_e_pc, 1);
    /* Route through intr_trap using argless trap slot 126. */
    arg_field = 126;
    op_field = 0;
    instr = (126 << 8);
    goto crash_trap_entry;
  }

#define GOTO_TOP	goto top_of_loop;

 top_of_loop:
  while (1)			/* forever */
    {
      /* Keep the globals tracking the interpreter's live state so that
         crash recovery above has something accurate to resume from.
         Skipped in batch mode, where fatal signals just terminate. */
      if (crash_recovery_installed)
	{
	  UNLOCALIZE_ALL();
	  /* A crash is "consecutive" only while the recovery keeps
	     faulting without getting anywhere; once the VM has made
	     real progress, forget it. */
	  if (crash_count != 0 && ++crash_progress > CRASH_PROGRESS_INSTRS)
	    {
	      crash_count = 0;
	      crash_progress = 0;
	    }
	}
#ifndef FAST
      if (trace_valcon) DUMP_VALUE_STACK();
      if (trace_cxtcon) DUMP_CONTEXT_STACK();
      if (trace_stks)
	{
	  printf("heights val: %ld = %ld + %d, cxt: %ld = %ld + %d\n",
		 (long)VALUE_STACK_HEIGHT(),
		 (long)(local_value_sp - value_stack_bp + 1),
		 value_stack.pushed_count,
		 (long)CONTEXT_STACK_HEIGHT(),
		 (long)(local_context_sp - context_stack_bp + 1),
		 context_stack.pushed_count);
	}

      /* Unlike the other checks that used to live behind FAST, this one
	 runs on every instruction dispatch: measured at about 30% of
	 the interpreter's running time on the tak benchmark, so it
	 stays a debug-build check. */
      {
	long val_buffer_count = local_value_sp - value_stack_bp + 1;
	long cxt_buffer_count = local_context_sp - context_stack_bp + 1;
	if (val_buffer_count < 1 || val_buffer_count > value_stack.size) {
	  fprintf(stderr, "vm error: val_buffer_count = %ld\n",
		  val_buffer_count);
	  oak_exit(EXIT_FAILURE);
	}
	/* Should this be a zero ??? */
	if (cxt_buffer_count < 0 || cxt_buffer_count > context_stack.size) {
	  fprintf(stderr, "vm error: cxt_buffer_count = %ld\n",
		  cxt_buffer_count);
	  oak_exit(1);
	}
      }
#endif

      POLL_GC_SIGNALS();

#if ENABLE_TIMER
      timer_counter += timer_increment;
#endif

      instr = *local_e_pc;

      op_field = (instr >> 2) & 0x3F;
      arg_field = instr >> 8;
#define signed_arg_field ((int8_t)arg_field)

#ifndef FAST
      if (trace_insts)
	print_instr(op_field, arg_field, local_e_pc);
#endif

      INCREMENT_PC(local_e_pc,1);

      /*
	fprintf(stdout, "Asserting...\n");
	assert(value_stack_bp[-1] == PATTERN);
	assert(value_stack_bp[value_stack.size] == PATTERN);
	assert(context_stack_bp[-1] == PATTERN);
	assert(context_stack_bp[context_stack.size] == PATTERN);
      */

      if (op_field == 0)
	{
	  switch (arg_field)
	    {

	    case 0:		/* NOOP */
	      GOTO_TOP;

	    case 1:		/* PLUS */
	      POPVAL(x);
	      y = PEEKVAL();
	      CHECKTAGS_INT_1(x, y, 2);
	      {
		ssize_t a = REF_TO_INT(x) + REF_TO_INT(y);
		OVERFLOWN_INT(a, TRAP1(2));
		PEEKVAL() = INT_TO_REF(a);
	      }
	      GOTO_TOP;

	    case 2:		/* NEGATE */
	      x = PEEKVAL();
	      CHECKTAG0(x, INT_TAG, 1);
	      /* The most negative fixnum's negation isn't a fixnum. */
	      if (x == MIN_REF)
		TRAP0(1);
	      /* Tag trickery: */
	      PEEKVAL() = (ref_t)(-((ssize_t)x));
	      GOTO_TOP;

	    case 3:		/* EQ? */
	      POPVAL(x);
	      y = PEEKVAL();
	      PEEKVAL() = BOOL_TO_REF(x == y);
	      GOTO_TOP;

	    case 4:		/* NOT */
	      PEEKVAL() = BOOL_TO_REF(PEEKVAL() == e_false);
	      GOTO_TOP;

	    case 5:		/* TIMES */
	      POPVAL(x);
	      y = PEEKVAL();
	      CHECKTAGS_INT_1(x, y, 2);
#if OAK_WORD_SIZE == 64 && defined(HAVE___INT128)
	      /* Multiply integer values, check if product fits in fixnum range. */
	      {
		__int128 a = (__int128)REF_TO_INT(x) * (__int128)REF_TO_INT(y);
		ssize_t highcrap = (ssize_t)(a >> (OAK_WORD_SIZE - (TAGSIZE + 1)));
		if ((highcrap != 0) && (highcrap != -1))
		  TRAP1(2);
		PEEKVAL() = INT_TO_REF((ssize_t)a);
	      }
#elif OAK_WORD_SIZE == 64
	      /* No 128-bit type: the product of two 62-bit fixnums can
		 overflow 64 bits, so it is formed unsigned (wrapping is
		 defined there) and checked by dividing back (IN-7).
		 Neither operand is INT64_MIN, so the division cannot
		 overflow. */
	      {
		int64_t ia = (int64_t)REF_TO_INT(x), ib = (int64_t)REF_TO_INT(y);
		int64_t a = (int64_t)((uint64_t)ia * (uint64_t)ib);
		int64_t highcrap = a >> (OAK_WORD_SIZE - (TAGSIZE + 1));
		if ((ib != 0 && a / ib != ia) || (highcrap != 0 && highcrap != -1))
		  TRAP1(2);
		PEEKVAL() = INT_TO_REF(a);
	      }
#elif defined(HAVE_LONG_LONG)
	      /* "long long" here means int64; two 30-bit fixnums' product
		 fits in it. */
	      {
		int64_t a = (int64_t)REF_TO_INT(x) * (int64_t)REF_TO_INT(y);
		int highcrap = a >> (OAK_WORD_SIZE - (TAGSIZE+1));
		if (highcrap && highcrap+1)
		  TRAP1(2);
		PEEKVAL() = INT_TO_REF(a);
	      }
#else
#ifdef DOUBLES_FOR_OVERFLOW
	      {
		double a = (double)REF_TO_INT(x) * (double)REF_TO_INT(y);
		if (a < (double)((ssize_t)MIN_REF / 4)
		    || a > (double)((ssize_t)MAX_REF / 4))
		  TRAP1(2);
		PEEKVAL() = INT_TO_REF((ssize_t)a);
	      }
#else
	      {
		ssize_t a = REF_TO_INT(x), b = REF_TO_INT(y);
		size_t al, ah, bl, bh, hh, hllh, ll;
		ssize_t answer;
		bool neg = false;
		/* MNF check */
		if (a < 0)
		  {
		    a = -a;
		    neg = true;
		  }
		if (b < 0)
		  {
		    b = -b;
		    neg = !neg;
		  }
		al = a & 0x7FFF;
		bl = b & 0x7FFF;
		ah = (size_t)a >> 15;
		bh = (size_t)b >> 15;
		ll = al * bl;
		hllh = al * bh + ah * bl;
		hh = ah * bh;
		if (hh || hllh >> 15)
		  TRAP1(2);
		answer = (ssize_t)((hllh << 15) + ll);
		if (neg) answer = -answer;
		OVERFLOWN_INT(answer, TRAP1(2));
		PEEKVAL() = INT_TO_REF(answer);
	      }
#endif
#endif
	      GOTO_TOP;

	    case 6:		/* LOAD-IMM ; INLINE-REF */
	      /* align pc to next ref_t boundary: */
	      ALIGN_PC_TO_REF(local_e_pc);

	      /*NOSTRICT */
	      x = *(ref_t *)local_e_pc;
	      PUSHVAL(x);

	      /* skip pc over inline reference */
	      INCREMENT_PC(local_e_pc, INSTRS_PER_REF);
	      GOTO_TOP;

	    case 7:		/* DIV */
	      /* Sign of product of args. */
	      /* Round towards 0.  Obeys identity w/ REMAINDER. */
	      POPVAL(x);
	      y = PEEKVAL();
	      CHECKTAGS_INT_1(x, y, 2);
	      /* Can't divide by 0, or the most negative fixnum by -1. */
	      if (y == INT_TO_REF(0) ||
		  (y == INT_TO_REF(-1) && x == MIN_REF))
		TRAP1(2);
	      /* Tag trickery: */
	      PEEKVAL() = INT_TO_REF((ssize_t)x / (ssize_t)y);
	      GOTO_TOP;

	    case 8:		/* =0? */
	      x = PEEKVAL();
	      CHECKTAG0(x, INT_TAG, 1);
	      PEEKVAL() = BOOL_TO_REF(x == INT_TO_REF(0));
	      GOTO_TOP;

	    case 9:		/* GET-TAG */
	      PEEKVAL() = INT_TO_REF(PEEKVAL() & TAG_MASK);
	      GOTO_TOP;

	    case 10:		/* GET-DATA */

	      /* With the moving gc, this should *NEVER* be used.

	         For ease of debugging with the multiple spaces, this
	         makes it seem like spatic and _new spaces are contiguous,
	         is compatible with print_ref, and also with CRUNCH. */
	      x = PEEKVAL();
	      if (x & PTR_MASK)
		{
		  ref_t *p = (x & 1) ? REF_TO_PTR(x) : LOC_TO_PTR(x);
#ifdef USE_MARK_SWEEP
		  /* A heap address counts on from spatic by its
		     region's slots (gc-ms.h). */
		  ssize_t d = SPATIC_PTR(p) ? -1 : ms_get_data(p);

		  PEEKVAL() =
		    INT_TO_REF(
			       SPATIC_PTR(p) ?
			       p - spatic.start :
			       d >= 0 ?
			       d + (ssize_t)spatic.size :
			       (	/* This is one weird reference: */
				printf("GET-DATA of "),
				printref(stdout, x),
				printf("\n"),
				-(ssize_t)p - 1)
			       );
#else
		  PEEKVAL() =
		    INT_TO_REF(
			       SPATIC_PTR(p) ?
			       p - spatic.start :
			       NEW_PTR(p) ?
			       (p - new_space.start) + spatic.size :
			       (	/* This is one weird reference: */
				printf("GET-DATA of "),
				printref(stdout, x),
				printf("\n"),
				-(ssize_t)p - 1)
			       );
#endif
		}
	      else
		PEEKVAL() = (x & ~TAG_MASKL) | INT_TAG;
	      GOTO_TOP;

	    case 11:		/* CRUNCH */
	      POPVAL(x);	/* data */
	      y = PEEKVAL();	/* tag */
	      CHECKTAGS_INT_1(x, y, 2);
	      {
		int tag = (REF_TO_INT(y) & TAG_MASK);
		ref_t z;

		if (tag & PTR_MASK)
		  {
		    ssize_t i = REF_TO_INT(x);

		    /* Preclude creation of very odd references. */
		    TRAP1_IF(i < 0, 2);
		    if (i < (ssize_t)spatic.size)
		      z = PTR_TO_LOC(spatic.start + i);
#ifdef USE_MARK_SWEEP
		    else
		      {
			ref_t *hp = ms_crunch((size_t)(i - (ssize_t)spatic.size));

			TRAP1_IF(hp == NULL, 2);
			z = PTR_TO_LOC(hp);
		      }
#else
		    else if (i < (ssize_t)(spatic.size + new_space.size))
		      z = PTR_TO_LOC(new_space.start + (i - spatic.size));
		    else
		      {
			TRAP1(2);
		      }
#endif
		  }
		else
		  z = x;

		PEEKVAL() = z | tag;
	      }
	      GOTO_TOP;

	    case 12:		/* GETC */
	      /* Used in emergency cold load standard-input stream. */
	      {
		int c;

		BLOCKING(c = oak_getc(stdin));

		/* At end of file answer NIL, the way STREAM-PRIMITIVE
		   getc does; CHAR_TO_REF(EOF) would build a "character"
		   whose code is -1, which is not a character at all. */
		PUSHVAL_IMM(c == EOF ? e_nil : CHAR_TO_REF(c));
	      }
	      GOTO_TOP;

	    case 13:		/* PUTC */
	      /* Used in emergency cold load standard-output stream and
	         for the warm boot message. */
	      x = PEEKVAL();

	      CHECKCHAR0(x, 1);
	      {
		int c = REF_TO_CHAR(x);

		oak_note_putc(c, stdout);
		BLOCKING(putc(c, stdout); fflush(stdout));
	      }
#ifndef FAST
	      if (trace_insts || trace_valcon || trace_cxtcon)
		printf("\n");
#endif
	      GOTO_TOP;

	    case 14:		/* CONTENTS */
	      x = PEEKVAL();
	      CHECKTAG0(x, LOC_TAG, 1);
	      PEEKVAL() = *LOC_TO_PTR(x);
	      GOTO_TOP;

	    case 15:		/* SET-CONTENTS */
	      POPVAL(x);
	      CHECKTAG1(x, LOC_TAG, 2);
	      SATB_STORE(LOC_TO_PTR(x), PEEKVAL());
	      GOTO_TOP;

	    case 16:		/* LOAD-TYPE */
	      PEEKVAL() = get_type(PEEKVAL());
	      GOTO_TOP;

	    case 17:		/* CONS */
	      {
		ref_t *p;

		ALLOCATE_SS(p, 3, "space crunch in CONS instruction");

		POPVAL(x);
		p[CONS_PAIR_CAR_OFF] = x;
		p[CONS_PAIR_CDR_OFF] = PEEKVAL();
		p[0] = e_cons_type;
		PEEKVAL() = PTR_TO_REF(p);

		GOTO_TOP;
	      }

	    case 18:		/* <0? */
	      x = PEEKVAL();
	      CHECKTAG0(x, INT_TAG, 1);
	      /* Tag trickery: */

	      PEEKVAL() = BOOL_TO_REF((ssize_t)x < 0);
	      GOTO_TOP;

	    case 19:		/* MODULO */
	      /* Sign of divisor (thing being divided by). */
	      POPVAL(x);
	      y = PEEKVAL();
	      CHECKTAGS_INT_1(x, y, 2);
	      if (y == INT_TO_REF(0))
		TRAP1(2);
	      {
		ssize_t a = REF_TO_INT(x) % REF_TO_INT(y);
		if ((a < 0 && (ssize_t)y > 0) ||
		    ((ssize_t)y < 0 && (ssize_t)x > 0 && a > 0))
		  a += REF_TO_INT(y);
		PEEKVAL() = INT_TO_REF(a);
	      }
	      GOTO_TOP;

	    case 20:		/* ASH */
	      POPVAL(x);
	      y = PEEKVAL();
	      CHECKTAGS_INT_1(x, y, 2);
	      {
		/* Number of bits in a fixnum, sign bit included. */
		const unsigned fixnum_width = OAK_WORD_SIZE - TAGSIZE;
		ssize_t a = REF_TO_INT(x);
		ssize_t b = REF_TO_INT(y);

		if (b < 0)
		  {
		    /* Arithmetic right shift.  Shifting by the word size
		       or more is undefined in C, so saturate instead: the
		       answer is 0 or -1 depending on the sign. */
		    size_t count = (size_t)(-b);

		    PEEKVAL() = (count >= fixnum_width)
		      ? INT_TO_REF(a < 0 ? -1 : 0)
		      : INT_TO_REF(a >> count);
		    GOTO_TOP;
		  }
		else if (a == 0 || b == 0)
		  {
		    PEEKVAL() = INT_TO_REF(a);
		    GOTO_TOP;
		  }
		else
		  {
		    /* Left shift.  Trap (which promotes to a bignum, just
		       like PLUS and TIMES do) whenever the mathematical
		       result would not fit in a fixnum. */
		    ssize_t r;

		    if ((size_t)b >= fixnum_width)
		      TRAP1(2);
		    r = (ssize_t)((size_t)a << b);
		    if ((r >> b) != a)
		      TRAP1(2);
		    OVERFLOWN_INT(r, TRAP1(2));
		    PEEKVAL() = INT_TO_REF(r);
		    GOTO_TOP;
		  }
	      }

	    case 21:		/* ROT */
	      POPVAL(x);
	      y = PEEKVAL();
	      CHECKTAGS_INT_1(x, y, 2);
	      /* Rotations cannot overflow, but are not meaningful
		 with an infinite-precision integer language model.
		 This instr is used for computing string hashes. */
	      {
		const ssize_t width = OAK_WORD_SIZE - TAGSIZE;
		size_t a = (size_t)x;
		ssize_t b = REF_TO_INT(y);

		/* Reduce the rotation count into [0,width).  Shifting by
		   the word size or more is undefined in C, and rotating
		   by a multiple of the field width is the identity, so
		   this both removes the undefined behavior and gives the
		   mathematically right answer for any count. */
		b %= width;
		if (b < 0)
		  b += width;

		PEEKVAL() = (b == 0)
		  ? (ref_t)(a & ~TAG_MASKL)
		  : (ref_t)((a << b | a >> (width - b)) & ~TAG_MASKL);
		GOTO_TOP;
	      }

	    case 22:		/* STORE-BP-I */
	      POPVAL(x);
	      CHECKTAG1(x, INT_TAG, 2);
	      SATB_STORE(e_bp + REF_TO_INT(x), PEEKVAL());
	      GOTO_TOP;

	    case 23:		/* LOAD-BP-I */
	      x = PEEKVAL();
	      CHECKTAG0(x, INT_TAG, 1);
	      PEEKVAL() = *(e_bp + REF_TO_INT(x));
	      GOTO_TOP;

	    case 24:		/* RETURN */
	      POP_CONTEXT();
	      GOTO_TOP;

#ifndef FAST
#define BC_LOG(what)							\
	      do { if (getenv("OAK_RT_TRACE"))				\
		     { UNLOCALIZE_STKS();				\
		       fprintf(stderr, "%s [v %ld+%d c %ld+%d]\n", (what), \
			       (long)(value_stack.sp - value_stack.bp + 1), \
			       value_stack.pushed_count,		\
			       (long)(context_stack.sp - context_stack.bp + 1), \
			       context_stack.pushed_count); } } while (0)
#else
#define BC_LOG(what)
#endif

	    case 25:		/* ALLOCATE */
	      {
		ref_t *p;
		size_t alloc_len;

		POPVAL(x);
		y = PEEKVAL();
		CHECKTAG1(y, INT_TAG, 2);
		/* Every object needs room for at least its type slot.  A
		   zero length would write one word past the allocation and
		   a negative one would rewind the allocation pointer, so
		   both have to trap instead. */
		TRAP1_IF(REF_TO_INT(y) < 1
			 || REF_TO_INT(y) > OAK_MAX_ALLOC_WORDS, 2);
		alloc_len = (size_t)REF_TO_INT(y);

		ALLOCATE1(p, alloc_len,
			  "space crunch in ALLOCATE instruction", x);

		*p = x;

		PEEKVAL() = PTR_TO_REF(p);

		{ ref_t *fill = p + 1;
		  ref_t *end = p + alloc_len;
		  while (fill < end)
		    *fill++ = NEW_STORAGE;
		}
		GOTO_TOP;
	      }

	    case 26:		/* ASSQ */
	      POPVAL(x);
	      {
		ref_t result;

		/* TRAP1 pushes X back, so the handler sees both
		   arguments where it expects them.  The trap table entry
		   for this slot must not be %ASSQ itself, whose method
		   is this very instruction; see tag-trap.oak. */
		if (!assq_checked(x, PEEKVAL(), e_false, &result))
		  TRAP1(2);
		PEEKVAL() = result;
	      }
	      GOTO_TOP;

	    case 27:		/* LOAD-LENGTH */
	      x = PEEKVAL();
	      PEEKVAL() =
		(TAG_IS(x, PTR_TAG) ?
		 (REF_SLOT(REF_SLOT(x, 0), TYPE_VAR_LEN_P_OFF) == e_false ?
		  REF_SLOT(REF_SLOT(x, 0), TYPE_LEN_OFF) :
		  REF_SLOT(x, 1)) :
		 INT_TO_REF(0));
	      GOTO_TOP;

	    case 28:		/* PEEK */
	      PEEKVAL() = INT_TO_REF(*(uint16_t *) PEEKVAL());
	      GOTO_TOP;

	    case 29:		/* POKE */
	      POPVAL(x);
	      *(uint16_t *) x = (uint16_t) REF_TO_INT(PEEKVAL());
	      GOTO_TOP;

	    case 30:		/* MAKE-CELL */
	      {
		ref_t *p;

		ALLOCATE_SS(p, 1, "space crunch in MAKE-CELL instruction");

		*p = PEEKVAL();
		PEEKVAL() = PTR_TO_LOC(p);
		GOTO_TOP;
	      }

	    case 31:		/* SUBTRACT */
	      POPVAL(x);
	      y = PEEKVAL();
#ifdef DEBUG_SUBTRACT
	      if (((x|y) & TAG_MASK) != 0) {
		fprintf(stderr, "DEBUG SUBTRACT trap: x=%#zx y=%#zx tags x=%zd y=%zd\n",
			(size_t)x, (size_t)y, (size_t)(x & TAG_MASK), (size_t)(y & TAG_MASK));
		fprintf(stderr, "  PC offset from code_seg: %zd\n",
			(size_t)((uintptr_t)local_e_pc - (uintptr_t)e_code_segment));
		fprintf(stderr, "  e_current_method: %#zx\n", (size_t)e_current_method);
		/* Print a few more stack values */
		if (local_value_sp > value_stack_bp + 2) {
		  fprintf(stderr, "  stack[-2]: %#zx stack[-3]: %#zx stack[-4]: %#zx\n",
			  (size_t)local_value_sp[-1], (size_t)local_value_sp[-2], (size_t)local_value_sp[-3]);
		}
	      }
#endif
	      CHECKTAGS_INT_1(x, y, 2);

	      {
		ssize_t a = REF_TO_INT(x) - REF_TO_INT(y);
		OVERFLOWN_INT(a, TRAP1(2));
		PEEKVAL() = INT_TO_REF(a);
		GOTO_TOP;
	      }


	    case 32:		/* = */
	      POPVAL(x);
	      y = PEEKVAL();
	      CHECKTAGS_INT_1(x, y, 2);
	      /* Tag trickery: */
	      PEEKVAL() = BOOL_TO_REF(x == y);
	      GOTO_TOP;

	    case 33:		/* < */
	      POPVAL(x);
	      y = PEEKVAL();
	      CHECKTAGS_INT_1(x, y, 2);
	      /* Tag trickery: */
	      PEEKVAL() = BOOL_TO_REF((ssize_t)x < (ssize_t)y);
	      GOTO_TOP;

	    case 34:		/* LOG-NOT */
	      x = PEEKVAL();
	      CHECKTAG0(x, INT_TAG, 1);
	      /* Tag trickery: */
	      PEEKVAL() = ~x - (TAG_MASK - INT_TAG);
	      GOTO_TOP;

	    case 35:		/* LONG-BRANCH distance (signed) */
	      POLL_SIGNALS();
	      INCREMENT_PC(local_e_pc, ASHR2(SIGN_16BIT_ARG(*local_e_pc)) + 1);
	      GOTO_TOP;

	    case 36:		/* LONG-BRANCH-NIL distance (signed) */
	      POLL_SIGNALS();
	      POPVAL(x);
	      if (x != e_nil)
		INCREMENT_PC(local_e_pc,1);
	      else
		INCREMENT_PC(local_e_pc, ASHR2(SIGN_16BIT_ARG(*local_e_pc)) + 1);
	      GOTO_TOP;

	    case 37:		/* LONG-BRANCH-T distance (signed) */
	      POLL_SIGNALS();
	      POPVAL(x);
	      if (x == e_nil)
		INCREMENT_PC(local_e_pc,1);
	      else
		INCREMENT_PC(local_e_pc, ASHR2(SIGN_16BIT_ARG(*local_e_pc)) + 1);
	      GOTO_TOP;

	    case 38:		/* LOCATE-BP-I */
	      x = PEEKVAL();
	      CHECKTAG0(x, INT_TAG, 1);
	      PEEKVAL() = PTR_TO_LOC(e_bp + REF_TO_INT(x));
	      GOTO_TOP;

	    case 39:		/* LOAD-IMM-CON ; INLINE-REF */
	      /* This is like a LOAD-IMM followed by a CONTENTS. */
	      /* align pc to next ref_t boundary: */

	      ALIGN_PC_TO_REF(local_e_pc);

	      /* NOSTRICT */
	      x = *(ref_t *) local_e_pc;
	      INCREMENT_PC(local_e_pc, INSTRS_PER_REF);

	      /* This checktag looks buggy, since it's hard to back over
	         the instruction normally ... need to expand this out */
	      CHECKTAG1(x, LOC_TAG, 1);
	      x = *LOC_TO_PTR(x);
	      PUSHVAL(x);
	      GOTO_TOP;

	      /* Cons access instructions. */

#define CONSINSTR(a)						\
		{ x = PEEKVAL();				\
		  CHECKTAG0(x, PTR_TAG, a);			\
		  if (REF_SLOT(x,0) != e_cons_type) { TRAP0(a); } }

	    case 40:		/* CAR */
	      CONSINSTR(1);
	      PEEKVAL() = car(x);
	      GOTO_TOP;

	    case 41:		/* CDR */
	      CONSINSTR(1);
	      PEEKVAL() = cdr(x);
	      GOTO_TOP;

	    case 42:		/* SET-CAR */
	      CONSINSTR(2);
	      POPVALS(1);
	      SATB_STORE(pcar(x), PEEKVAL());
	      GOTO_TOP;

	    case 43:		/* SET-CDR */
	      CONSINSTR(2);
	      POPVALS(1);
	      SATB_STORE(pcdr(x), PEEKVAL());
	      GOTO_TOP;

	    case 44:		/* LOCATE-CAR */
	      CONSINSTR(1);
	      PEEKVAL() = PTR_TO_LOC(pcar(x));
	      GOTO_TOP;

	    case 45:		/* LOCATE-CDR */
	      CONSINSTR(1);
	      PEEKVAL() = PTR_TO_LOC(pcdr(x));
	      GOTO_TOP;

	      /* Done with cons access instructions. */

	    case 46:		/* PUSH-CXT-LONG rel */
	      PUSH_CONTEXT(ASHR2(SIGN_16BIT_ARG(*local_e_pc)) + 1);
	      INCREMENT_PC(local_e_pc,1);
	      GOTO_TOP;

	    case 47:		/* Call a primitive routine. */
	      fprintf(stderr, "Not configured for CALL-PRIMITIVE.\n");
	      GOTO_TOP;

	    case 48:		/* THROW */
	      BC_LOG("throw");
	      POPVAL(x);
	      CHECKTAG1(x, PTR_TAG, 2);
	      y = PEEKVAL();
	      {
		/* The two heights come out of slots of the escape
		   object, which is ordinary heap data: an escape used
		   after its extent has ended, or one whose slots have
		   been written, names a height the stacks no longer
		   have.  BASH_*_HEIGHT would then pop a negative count,
		   which moves the stack pointer *up* -- past the live
		   top and possibly past the end of the buffer -- rather
		   than reporting anything.  A code vector is untrusted
		   input to the interpreter and so is this. */
		long val_height =
		  (long) REF_TO_INT(REF_SLOT(x, ESCAPE_OBJECT_VAL_OFF));
		long cxt_height =
		  (long) REF_TO_INT(REF_SLOT(x, ESCAPE_OBJECT_CXT_OFF));

		if (val_height < 0
		    || val_height > (long) VALUE_STACK_HEIGHT()
		    || cxt_height < 0
		    || cxt_height > (long) CONTEXT_STACK_HEIGHT())
		  TRAP1(2);

		BASH_VAL_HEIGHT(val_height);
		BASH_CXT_HEIGHT(cxt_height);
	      }
	      PUSHVAL(y);
	      POP_CONTEXT();
	      GOTO_TOP;

	    case 49:		/* GET-WP */
	      PEEKVAL() = ref_to_wp(PEEKVAL());
	      GOTO_TOP;

	    case 50:		/* WP-CONTENTS */
	      x = PEEKVAL();
	      CHECKTAG0(x, INT_TAG, 1);
	      PEEKVAL() = wp_to_ref(x);
	      GOTO_TOP;

	    case 51:		/* GC */
	      UNLOCALIZE_ALL();
#ifdef USE_MARK_SWEEP
	      ms_collect_explicit("explicit call");
#else
	      gc(false, false, "explicit call", 0);
#endif
	      LOCALIZE_ALL();
	      PUSHVAL(e_false);
	      GOTO_TOP;

	    case 52:		/* BIG-ENDIAN? */
#ifdef WORDS_BIGENDIAN
	      PUSHVAL(e_t);
#else
	      PUSHVAL(e_false);
#endif
	      GOTO_TOP;

	    case 53:		/* VLEN-ALLOCATE */
	      POPVAL(x);
	      y = PEEKVAL();
	      CHECKTAG1(y, INT_TAG, 2);
	      /* A variable length object needs room for its type slot and
		 its length slot, so lengths below 2 have to trap. */
	      TRAP1_IF(REF_TO_INT(y) < 2
		       || REF_TO_INT(y) > OAK_MAX_ALLOC_WORDS, 2);
	      {
		ref_t *p;
		size_t alloc_len = (size_t)REF_TO_INT(y);

		ALLOCATE1(p, alloc_len,
			  "space crunch in VARLEN-ALLOCATE instruction", x);

		PEEKVAL() = PTR_TO_REF(p);

		p[0] = x;
		p[1] = y;

		{ ref_t *fill = p + 2;
		  ref_t *end = p + alloc_len;
		  while (fill < end)
		    *fill++ = NEW_STORAGE;
		}
	      }
	      GOTO_TOP;

	    case 54:		/* INC-LOC */
	      /* Increment a locative by an amount.  This is an instruction
	         rather than (%crunch (+ (%pointer loc) index) %locative-tag)
	         to avoid a window of gc vulnerability.  All such windows
	         must be fully closed before engines come up. */
	      POPVAL(x);
	      y = PEEKVAL();
	      CHECKTAGS1(x, LOC_TAG, y, INT_TAG, 2);
	      PEEKVAL() = PTR_TO_LOC(LOC_TO_PTR(x) + REF_TO_INT(y));
	      GOTO_TOP;

	    case 55:		/* FILL-CONTINUATION */
	      BC_LOG("fill-continuation");
	      /* This instruction fills a continuation object with
	         the appropriate values. */
	      CHECKVAL_POP(1);
	      VALUE_FLUSH(2);
	      CONTEXT_FLUSH(0);
#ifndef FAST
	      /* debugging check: */
	      if (local_value_sp != &value_stack_bp[1])
		printf("Value stack flushing error.\n");
	      if (local_context_sp != &context_stack_bp[-1])
		printf("Context stack flushing error.\n");
#endif
	      x = PEEKVAL();
	      /* CHECKTAG0(x,PTR_TAG,1); */
	      SATB_STORE(&REF_SLOT(x, CONTINUATION_VAL_SEGS),
			 value_stack.segment);
	      SATB_STORE(&REF_SLOT(x, CONTINUATION_VAL_OFF),
			 INT_TO_REF(value_stack.pushed_count));
	      SATB_STORE(&REF_SLOT(x, CONTINUATION_CXT_SEGS),
			 context_stack.segment);
	      SATB_STORE(&REF_SLOT(x, CONTINUATION_CXT_OFF),
			 INT_TO_REF(context_stack.pushed_count));
	      /* Maybe it's a good idea to reload the buffer, but I'm
	         not bothering and things seem to work. */
	      /* CHECKCXT_POP(0); */
	      GOTO_TOP;

	    case 56:		/* CONTINUE */
	      BC_LOG("continue");
	      /* Continue a continuation. */
	      /* Grab the continuation. */

	      POPVAL(x);
	      /* %CONTINUE's method is declared on (CONTINUATION), but the
		 operation is open coded, so a compiled call site reaches
		 this instruction with whatever it was handed.  Without
		 this check the REF_SLOT reads below run off it. */
	      CHECKTAG1(x, PTR_TAG, 2);
	      y = PEEKVAL();
	      /* Pull the crap out of it. */

	      value_stack.segment
		= REF_SLOT(x, CONTINUATION_VAL_SEGS);
	      value_stack.pushed_count
		= REF_TO_INT(REF_SLOT(x, CONTINUATION_VAL_OFF));

	      local_value_sp = &value_stack_bp[-1];
	      PUSHVAL_NOCHECK(y);

	      context_stack.segment
		= REF_SLOT(x, CONTINUATION_CXT_SEGS);
	      context_stack.pushed_count
		= REF_TO_INT(REF_SLOT(x, CONTINUATION_CXT_OFF));
	      local_context_sp = &context_stack_bp[-1];
	      POP_CONTEXT();
	      GOTO_TOP;

	    case 57:		/* REVERSE-CONS */
	      /* This is just like CONS except that it takes its args
	         in the other order.  Makes open coded LIST better. */

	      {
		ref_t *p;

		ALLOCATE_SS(p, 3, "space crunch in REVERSE-CONS instruction");

		POPVAL(x);
		p[CONS_PAIR_CDR_OFF] = x;
		p[CONS_PAIR_CAR_OFF] = PEEKVAL();
		p[0] = e_cons_type;
		PEEKVAL() = PTR_TO_REF(p);

		GOTO_TOP;
	      }


	    case 58:		/* MOST-NEGATIVE-FIXNUM? */
	      PEEKVAL() = BOOL_TO_REF( PEEKVAL() == MIN_REF );
	      GOTO_TOP;

	    case 59:		/* FX-PLUS */
	      POPVAL(x);
	      y = PEEKVAL();
	      CHECKTAGS_INT_1(x, y, 2);
	      /* Tag trickery: */
	      PEEKVAL() = x + y;
	      GOTO_TOP;

	    case 60:		/* FX-TIMES */
	      POPVAL(x);
	      y = PEEKVAL();
	      CHECKTAGS_INT_1(x, y, 2);
	      /* Tag trickery: */
	      PEEKVAL() = REF_TO_INT(x) * y;
	      GOTO_TOP;

	    case 61:		/* GET-TIME */
	      /* Return CPU time */
	      PUSHVAL_IMM(INT_TO_REF(get_user_time()));
	      GOTO_TOP;

	    case 62:		/* REMAINDER */
	      /* Sign of dividend (thing being divided.) */
	      POPVAL(x);
	      y = PEEKVAL();
	      CHECKTAGS_INT_1(x, y, 2);
	      if (y == INT_TO_REF(0))
		TRAP1(2);
	      PEEKVAL() = INT_TO_REF(REF_TO_INT(x) % REF_TO_INT(y));
	      GOTO_TOP;

	    case 63:		/* QUOTIENTM */
	      /* Round towards -inf.  Obeys identity w/ MODULO. */
	      POPVAL(x);
	      y = PEEKVAL();
	      CHECKTAGS_INT_1(x, y, 2);
	      /* Can't divide by 0, or the most negative fixnum by -1. */
	      if (y == INT_TO_REF(0) ||
		  (y == INT_TO_REF(-1) && x == MIN_REF))
		TRAP1(2);
	      {
		ssize_t a = (ssize_t)x / (ssize_t)y;
		if (((ssize_t)x < 0 && (ssize_t)y > 0 && a * (ssize_t)y > (ssize_t)x) ||
		    ((ssize_t)y < 0 && (ssize_t)x > 0 && a * (ssize_t)y < (ssize_t)x))
		  a -= 1;
		PEEKVAL() = INT_TO_REF(a);
	      }
	      GOTO_TOP;

	    case 64:		/* FULL-GC */
	      UNLOCALIZE_ALL();
#ifdef USE_MARK_SWEEP
	      /* The mark-sweep collector never merges the heap into
		 spatic; a full collection is an ordinary cycle. */
	      ms_collect_explicit("explicit call");
#else
	      gc(false, true, "explicit call", 0);
#endif
	      LOCALIZE_ALL();
	      PUSHVAL(e_false);
	      GOTO_TOP;

	    case 65:		/* MAKE-LAMBDA */
	      {
		ref_t *p;

		ALLOCATE_SS(p, 8, "space crunch in MAKE-LAMBDA instruction");


		p[0] = e_operation_type;
		p[OPERATION_LAMBDA_OFF] = PTR_TO_REF(p + OPERATION_LENGTH);
		p[OPERATION_CACHE_TYPE_OFF] = NEW_STORAGE;
		p[OPERATION_CACHE_METH_OFF] = NEW_STORAGE;
		p[OPERATION_CACHE_TYPE_OFF_OFF] = NEW_STORAGE;

		POPVAL(x);
		p[OPERATION_LENGTH + METHOD_CODE_OFF] = x;
		p[OPERATION_LENGTH + METHOD_ENV_OFF] = PEEKVAL();
		p[OPERATION_LENGTH] = e_method_type;
		PEEKVAL() = PTR_TO_REF(p);
		GOTO_TOP;
	      }

	    case 66:		/* GET-ARGLINE-CHAR */
	      /* takes two args on stack, index into argv and index into
	         that argument.  Return a character (perhaps nul), or
	         #f if out of bounds */
	      POPVAL(x);
	      y = PEEKVAL();
	      CHECKTAGS_INT_1(x, y, 2);
	      {
		int c = program_arg_char(REF_TO_INT(x), REF_TO_INT(y));
		PEEKVAL() = (c == -1) ? e_false : CHAR_TO_REF(c);
	      }
	      GOTO_TOP;

	    case 67:		/* ENABLE-ALARMS */
	      timer_increment = 1;
	      PUSHVAL(e_nil);
	      GOTO_TOP;

	    case 68:		/* DISABLE-ALARMS */
	      timer_increment = 0;
	      timer_counter = 0;
	      PUSHVAL(e_nil);
	      GOTO_TOP;

	    case 69:		/* RESET-ALARM-COUNTER */
	      timer_counter = 0;
	      PUSHVAL(e_nil);
	      GOTO_TOP;

	    case 70:		/* HEAVYWEIGHT-THREAD */
#ifdef THREADS
	      PEEKVAL() = BOOL_TO_REF( create_thread(PEEKVAL()) );
#else
	      PEEKVAL() = e_nil;
#endif
	      GOTO_TOP;

	    case 71:		/* TEST-AND-SET-LOCATIVE */
	      POPVAL(x);
	      /* Three arguments, not two: the new value is still on the
		 value stack under the locative and the old value, so the
		 trap handler has to be given all three. */
	      CHECKTAG1(x, LOC_TAG, 3);
	      POPVAL(y);
#ifdef THREADS
	      /* One compare-and-swap (the barrier logs the old value
		 first, whether or not the swap then happens). */
	      SATB_BARRIER(LOC_TO_PTR(x), PEEKVAL());
	      PEEKVAL() = OAK_ATOMIC_CAS_SIZE(LOC_TO_PTR(x), &y, PEEKVAL())
		? e_t : e_false;
	      /* End Critical Section. */
	      GOTO_TOP;
#else
	      if (*LOC_TO_PTR(x) != y) {
		PEEKVAL() = e_false;
		GOTO_TOP;
	      }
	      SATB_STORE(LOC_TO_PTR(x), PEEKVAL());
	      PEEKVAL() = e_t;
	      GOTO_TOP;
#endif


	    case 72:		/* THREAD-YIELD */
#ifdef THREADS
	      oak_thread_yield();
#endif
	      PUSHVAL(e_nil);
	      GOTO_TOP;

	    case 73:		/* DUMP-WORLD */
	      POPVAL(x);	/* locative to string data */
	      /* %DUMP-WORLD is an ordinary binding, so a caller that
		 hands it something other than a locative gets here with
		 it; without this the fixnum would be dereferenced as a
		 pointer.  TRAP1 pushes X back for the handler. */
	      CHECKTAG1(x, LOC_TAG, 2);
	      y = PEEKVAL();	/* string length */
	      THREADY(oak_mutex_lock(&dump_lock));
	      {
		char *s = oak_c_string((ref_t *) LOC_TO_PTR(x),
				       REF_TO_INT(y));
		char *old_dump_file_name = dump_file_name;
		bool dumped;

		dump_file_name = s;
		UNLOCALIZE_ALL();
		gc(false, false, "impending world dump", 0);
		dumped = dump_world(false);
		LOCALIZE_ALL();
		dump_file_name = old_dump_file_name;
		free(s);
		/* False when it was not written (IO-5): the reason is on
		   standard error, and DUMP-WORLD signals an error. */
		PEEKVAL() = dumped ? e_t : e_false;
	      }
	      THREADY(oak_mutex_unlock(&dump_lock));
	      GOTO_TOP;

	    case 74:		/* LOAD-WORLD */
	      POPVAL(x);	/* locative to string data */
	      CHECKTAG1(x, LOC_TAG, 2);
	      y = PEEKVAL();	/* string length */
	      {
		char *s = oak_c_string((ref_t *) LOC_TO_PTR(x),
				       REF_TO_INT(y));
		bool loaded;

		UNLOCALIZE_ALL();
		loaded = oak_reload_world(s);	/* native-ops.c */
		free(s);
		LOCALIZE_ALL();
		/* Refused before anything was freed, the reason on
		   standard error: the instruction ends, #f in place of
		   its arguments, and LOAD-WORLD signals an error (IO-5).
		   One value, which the code after it pops: none, and
		   it popped LOAD-WORLD's argument (IO-14). */
		if (!loaded)
		  PEEKVAL() = e_false;
	      }
	      GOTO_TOP;

	      /* An unassigned opcode means a corrupt world or a
		 miscompiled instruction.  Without this label it falls
		 out of the switch and runs as a no-op, with the PC
		 already advanced, so the damage surfaces somewhere
		 else entirely; a jump table costs nothing to give it a
		 default, so the fast build keeps it too. */
	    default:
	      printf("\nError (vm interpreter): "
		     "Illegal argless instruction %d.\n", arg_field);
	      UNLOCALIZE_ALL();
	      maybe_dump_world(333);
	      oak_exit(EXIT_FAILURE);
	    }

	}
      else
	{			/* parametric instructions */

	  switch (op_field)
	    {
#ifndef FAST
	    case 0:		/*  PARAMETERLESS-INSTRUCTION xxxx */
	      fprintf(stderr,
		      "Error (vm interpreter): Internal error "
		      "file: %s line: %d\n", __FILE__, __LINE__);
	      oak_exit(EXIT_FAILURE);
#endif
	    case 1:		/* HALT n */
	      {
		int halt_code = arg_field;

		UNLOCALIZE_ALL();
		maybe_dump_world(halt_code);
		oak_exit(halt_code);
	      }

	    case 2:		/* LOG-OP log-spec */
	      POPVAL(x);
	      y = PEEKVAL();
	      CHECKTAGS_INT_1(x, y, 2);
	      /* Tag trickery: */
	      PEEKVAL() = ((instr & (1 << 8) ? x & y : 0)
			   | (instr & (1 << 9) ? ~x & y : 0)
			   | (instr & (1 << 10) ? x & ~y : 0)
			   | (instr & (1 << 11) ? ~x & ~y : 0)) & ~TAG_MASKL;
	      GOTO_TOP;

	    case 3:		/* BLT-STACK stuff,trash */
	      {
		unsigned int stuff = arg_field & 0xf;
		unsigned int trash_m1 = arg_field >> 4;

		CHECKVAL_POP(stuff + trash_m1);

		{
		  ref_t *src = local_value_sp - stuff;
		  ref_t *dest = src - (trash_m1 + 1);

		  while (src < local_value_sp)
		    *++dest = *++src;

		  local_value_sp = dest;
		}
	      }
	      GOTO_TOP;

	    case 4:		/* BRANCH-NIL distance (signed) */

	      POLL_SIGNALS();

	      POPVAL(x);
	      if (x == e_nil)
		INCREMENT_PC(local_e_pc, signed_arg_field);
	      GOTO_TOP;

	    case 5:		/* BRANCH-T distance (signed) */

	      POLL_SIGNALS();

	      POPVAL(x);
	      if (x != e_nil)
		INCREMENT_PC(local_e_pc, signed_arg_field);
	      GOTO_TOP;

	    case 6:		/* BRANCH distance (signed) */

	      POLL_SIGNALS();

	      INCREMENT_PC(local_e_pc, signed_arg_field);
	      GOTO_TOP;

	    case 7:		/* POP n */
	      POPVALS(arg_field);
	      GOTO_TOP;

	    case 8:		/* SWAP n */
	      x = PEEKVAL();
	      {
		ref_t *other;
		MAKE_BACK_VAL_PTR(other, arg_field);
		PEEKVAL() = *other;
		*other = x;
	      }
	      GOTO_TOP;

	    case 9:		/* BLAST n */
	      CHECKVAL_POP(arg_field);
	      {
		ref_t *other = local_value_sp - arg_field;
		*other = POPVAL_NOCHECK();
	      }
	      GOTO_TOP;

	    case 10:		/* LOAD-IMM-FIX signed-arg */
	      /* Tag trickery and opcode knowledge changes this
	         PUSHVAL_IMM(INT_TO_REF(signed_arg_field));
	         to this: */
	      PUSHVAL_IMM((ref_t) ((ssize_t)((int16_t) instr) >> 6));
	      GOTO_TOP;

	    case 11:		/* STORE-STK n */
	      {
		ref_t *other;

		MAKE_BACK_VAL_PTR(other, arg_field);
		*other = PEEKVAL();
	      }
	      GOTO_TOP;


	    case 12:		/* LOAD-BP n */
	      x = *(e_bp + arg_field);
	      PUSHVAL(x);
	      GOTO_TOP;

	    case 13:		/* STORE-BP n */
	      SATB_STORE(e_bp + arg_field, PEEKVAL());
	      GOTO_TOP;

	    case 14:		/* LOAD-ENV n */
	      x = *(e_env + arg_field);
	      PUSHVAL(x);
	      GOTO_TOP;

	    case 15:		/* STORE-ENV n */
	      SATB_STORE(e_env + arg_field, PEEKVAL());
	      GOTO_TOP;

	    case 16:		/* LOAD-STK n */
	      /* All attempts to start this with if (arg_field == 0)
	         for speed have failed, so benchmark carefully before
	         trying it. */
	      {
		ref_t *other;
		MAKE_BACK_VAL_PTR(other, arg_field);
		x = *other;
	      }
	      PUSHVAL(x);
	      GOTO_TOP;


	    case 17:		/* MAKE-BP-LOC n */
	      PUSHVAL(PTR_TO_LOC(e_bp + arg_field));
	      GOTO_TOP;

	    case 18:		/* MAKE-ENV-LOC n */
	      PUSHVAL(PTR_TO_LOC(e_env + arg_field));
	      GOTO_TOP;

	    case 19:		/* STORE-REG reg */
	      /* X stays on the stack, so a bad tag traps with TRAP0: TRAP1
		 would push it a second time. */
	      x = PEEKVAL();
	      switch (arg_field)
		{
		case 0:
		  e_t = x;
		  GOTO_TOP;
		case 1:
		  e_nil = x;
		  wp_table[0] = e_nil;
		  rebuild_wp_hashtable();
		  GOTO_TOP;
		case 2:
		  e_fixnum_type = x;
		  GOTO_TOP;
		case 3:
		  e_loc_type = x;
		  GOTO_TOP;
		case 4:
		  e_cons_type = x;
		  GOTO_TOP;
		case 5:
		  CHECKTAG0(x, PTR_TAG, 1);
		  e_subtype_table = REF_TO_PTR(x) + 2;
		  GOTO_TOP;
		case 6:
		  CHECKTAG0(x, LOC_TAG, 1);
		  e_bp = LOC_TO_PTR(x);
		  GOTO_TOP;
		case 7:
		  CHECKTAG0(x, PTR_TAG, 1);
		  e_env = REF_TO_PTR(x);
		  GOTO_TOP;
		case 8:
		  CHECKTAG0(x, INT_TAG, 1);
		  e_nargs = REF_TO_INT(x);
		  GOTO_TOP;
		case 9:
		  e_env_type = x;
		  GOTO_TOP;
		case 10:
		  CHECKTAG0(x, PTR_TAG, 1);
		  e_argless_tag_trap_table = REF_TO_PTR(x) + 2;
		  GOTO_TOP;
		case 11:
		  CHECKTAG0(x, PTR_TAG, 1);
		  e_arged_tag_trap_table = REF_TO_PTR(x) + 2;
		  GOTO_TOP;
		case 12:
		  e_object_type = x;
		  GOTO_TOP;
		case 13:
		  e_boot_code = x;
		  GOTO_TOP;
		case 14:
		  CHECKTAG0(x, LOC_TAG, 1);
		  THREADY(oak_mutex_lock(&alloc_lock));
		  free_point = LOC_TO_PTR(x);
		  THREADY(oak_mutex_unlock(&alloc_lock));
		  GOTO_TOP;
		case 15:
		  CHECKTAG0(x, LOC_TAG, 1);
		  THREADY(oak_mutex_lock(&alloc_lock));
		  new_space.end = LOC_TO_PTR(x);
		  THREADY(oak_mutex_unlock(&alloc_lock));
		  GOTO_TOP;
		case 16:
		  e_segment_type = x;
		  BASH_SEGMENT_TYPE();
		  GOTO_TOP;
		case 17:
		  e_uninitialized = x;
		  GOTO_TOP;
		case 18:
		  CHECKTAG0(x, INT_TAG, 1);
		  e_next_newspace_size = REF_TO_INT(x);
#ifdef MAX_NEW_SPACE_SIZE
		  if (e_next_newspace_size > MAX_NEW_SPACE_SIZE)
		    e_next_newspace_size = MAX_NEW_SPACE_SIZE;
#endif
		  GOTO_TOP;
		case 19:
		  e_method_type = x;
		  GOTO_TOP;
		case 20:
		  e_operation_type = x;
		  GOTO_TOP;
		case 21:
		  /* e_false is e_nil (see data.h), so this is register 1
		     under another name and needs the same bookkeeping. */
		  e_false = x;
		  wp_table[0] = e_false;
		  rebuild_wp_hashtable();
		  GOTO_TOP;
		case 22:
		  e_process = x;
		  GOTO_TOP;
		default:
		  printf("STORE-REG %d, unknown .\n", arg_field);
		  GOTO_TOP;
		}

	    case 20:		/* LOAD-REG reg */
	      switch (arg_field)
		{
		case 0:
		  PUSHVAL(e_t);
		  GOTO_TOP;
		case 1:
		  PUSHVAL(e_nil);
		  GOTO_TOP;
		case 2:
		  PUSHVAL(e_fixnum_type);
		  GOTO_TOP;
		case 3:
		  PUSHVAL(e_loc_type);
		  GOTO_TOP;
		case 4:
		  PUSHVAL(e_cons_type);
		  GOTO_TOP;
		case 5:
		  PUSHVAL(PTR_TO_REF(e_subtype_table - 2));
		  GOTO_TOP;
		case 6:
		  PUSHVAL(PTR_TO_LOC(e_bp))
		    GOTO_TOP;
		case 7:
		  PUSHVAL(PTR_TO_REF(e_env));
		  GOTO_TOP;
		case 8:
		  PUSHVAL(INT_TO_REF((ssize_t)e_nargs));
		  GOTO_TOP;
		case 9:
		  PUSHVAL(e_env_type);
		  GOTO_TOP;
		case 10:
		  PUSHVAL(PTR_TO_REF(e_argless_tag_trap_table - 2));
		  GOTO_TOP;
		case 11:
		  PUSHVAL(PTR_TO_REF(e_arged_tag_trap_table - 2));
		  GOTO_TOP;
		case 12:
		  PUSHVAL(e_object_type);
		  GOTO_TOP;
		case 13:
		  PUSHVAL(e_boot_code);
		  GOTO_TOP;
		case 14:
		  PUSHVAL(PTR_TO_LOC(free_point));
		  GOTO_TOP;
		case 15:
		  PUSHVAL(PTR_TO_LOC(new_space.end));
		  GOTO_TOP;
		case 16:
		  PUSHVAL(e_segment_type);
		  GOTO_TOP;
		case 17:
		  PUSHVAL(e_uninitialized);
		  GOTO_TOP;
		case 18:
		  PUSHVAL(INT_TO_REF(e_next_newspace_size));
		  GOTO_TOP;
		case 19:
		  PUSHVAL(e_method_type);
		  GOTO_TOP;
		case 20:
		  PUSHVAL(e_operation_type);
		  GOTO_TOP;
		case 21:
		  PUSHVAL(e_false);
		  GOTO_TOP;
		case 22:
		  PUSHVAL(e_process);
		  GOTO_TOP;
		case 23:	/* THREADS-ENABLED? */
#ifdef THREADS
		  PUSHVAL(e_t);
#else
		  PUSHVAL(e_nil);
#endif
		  GOTO_TOP;
		case 24:	/* THREAD-INDEX */
#ifdef THREADS
		  PUSHVAL(INT_TO_REF(my_index));
#else
		  PUSHVAL(INT_TO_REF(0));
#endif
		  GOTO_TOP;
		case 25:	/* THREAD-COUNT */
		  PUSHVAL(INT_TO_REF(oak_live_thread_count()));
		  GOTO_TOP;
		default:
		  fprintf(stderr, "Error (vm interpreter): "
			  "LOAD-REG %d, unknown .\n", arg_field);
		  PUSHVAL(e_false);
		  GOTO_TOP;
		}

	    case 21:		/* FUNCALL-CXT, FUNCALL-CXT-BR distance */
	      /* NOTE: (FUNCALL-CXT) == (FUNCALL-CXT-BR 0) */

	      POLL_SIGNALS();
	      PUSH_CONTEXT(signed_arg_field);

	      /* Fall through to tail recursive case: */
	      goto funcall_tail;

	    case 22:		/* FUNCALL-TAIL */

	      /* This polling should not be moved below the trap
	         label, since the interrupt code will fail on a fake
	         instruction failure. */

	      POLL_SIGNALS();

	      /* This label allows us to branch back up from a trap. */

	      /***********/
	    funcall_tail:
	      /***********/

	      x = PEEKVAL();
	      CHECKTAG0(x, PTR_TAG, e_nargs + 1);
	      CHECKVAL_POP(1);
	      y = PEEKVAL_UP(1);

	      e_current_method = REF_SLOT(x, OPERATION_LAMBDA_OFF);

	      if (e_current_method == e_false && !oak_operation_p(x))
		{
		  /* Not an operation: its words are no cache. */
		  if (trace_traps)
		    printf("Call of a non-operation.\n");
		  TRAP0(e_nargs + 1);
		}
	      if (e_current_method == e_false)
		{		/* SEARCH */
		  ref_t y_type = (e_nargs == 0) ? e_object_type : get_type(y);

#ifdef OP_TYPE_METH_CACHE
		  /* Check for cache hit: */
#ifdef THREADS
		  /* A seqlock: the operation's three cache slots go together
		     only if the stripe's sequence count (mcache_seq, by
		     operation address) is the same even number before and
		     after reading them.  The type slot alone cannot guard
		     them: a fill for another type writes the method and
		     offset before the type, so a reader can see the old type
		     on both sides of the new method and offset, and run
		     another type's method with its bp offset. */
		  {
		    size_t *seqp = MCACHE_SEQ(x);
		    size_t seq1 = OAK_ATOMIC_LOAD_REF(seqp);
		    ref_t cached_type = OAK_ATOMIC_LOAD_REF(
		      &REF_SLOT(x, OPERATION_CACHE_TYPE_OFF));
		    if (!(seq1 & 1) && y_type == cached_type)
		      {
			ref_t cached_meth = OAK_ATOMIC_LOAD_REF(
			  &REF_SLOT(x, OPERATION_CACHE_METH_OFF));
			ref_t cached_off = OAK_ATOMIC_LOAD_REF(
			  &REF_SLOT(x, OPERATION_CACHE_TYPE_OFF_OFF));
			OAK_ATOMIC_FENCE_ACQUIRE();
			if (OAK_ATOMIC_LOAD_REF(seqp) == seq1
			    && y_type == OAK_ATOMIC_LOAD_REF(
			      &REF_SLOT(x, OPERATION_CACHE_TYPE_OFF)))
			  {
			    maybe_put(trace_mcache, "H");
			    e_current_method = cached_meth;
			    SET_RECEIVER_BP(y, cached_off);
			  }
			else goto cache_miss;
		      }
		    else goto cache_miss;
		  }
		  if (0) { cache_miss:
		    {
#else
		  if (y_type == REF_SLOT(x, OPERATION_CACHE_TYPE_OFF))
		    {
		      maybe_put(trace_mcache, "H");
		      e_current_method = REF_SLOT(x, OPERATION_CACHE_METH_OFF);
		      SET_RECEIVER_BP(y, REF_SLOT(x, OPERATION_CACHE_TYPE_OFF_OFF));
		    }
		  else
		    {
#endif
#endif
		      /* Search the type hierarchy. */
		      ref_t meth_type, offset = INT_TO_REF(0);
		      oak_mcache_ticket ticket;
		      bool gmc_hit =
			oak_find_method(x, y_type,
					&e_current_method, &meth_type,
					&ticket);

		      if (e_current_method == e_nil)
			{
			  if (trace_traps) {
			    printf("No handler for operation ");
			    printref(stdout, x);
			    printf(" type ");
			    printref(stdout, y_type);
			    printf("\n");
			  }
			  TRAP0(e_nargs + 1);
			}

		      /* This could be dispensed with if meth_type has no
		         ivars and isn't variable-length-mixin. */
		      offset = lookup_bp_offset(y_type, meth_type);
		      SET_RECEIVER_BP(y, offset);

#ifdef OP_TYPE_METH_CACHE
		      maybe_put(trace_mcache, "M");
		      /* Cache the results of this search (dispatch.c),
			 unless the global cache had them. */
		      if (!gmc_hit)
			oak_mcache_fill(x, y_type, e_current_method, offset,
					&ticket);
#else
		      (void)gmc_hit;
#endif
		    }
#if defined(OP_TYPE_METH_CACHE) && defined(THREADS)
		  }
#endif
		}
	      else if (!TAG_IS(e_current_method, PTR_TAG)
		       || REF_SLOT(e_current_method, 0) != e_method_type)
		{
		  /* TAG TRAP */
		  if (trace_traps)
		    printf("Bogus or never defined operation.\n");
		  TRAP0(e_nargs + 1);
		}
	      /* else it's a LAMBDA. */

	      x = e_current_method;

	      e_env = REF_TO_PTR(REF_SLOT(x, METHOD_ENV_OFF));
	      local_e_pc = CODE_SEG_FIRST_INSTR(e_code_segment =
					       REF_SLOT(x, METHOD_CODE_OFF));
	      GOTO_TOP;

	    case 23:		/* STORE-NARGS n */
	      e_nargs = arg_field;
	      GOTO_TOP;

	    case 24:		/* CHECK-NARGS n */
	      if (e_nargs == arg_field)
		{
		  POPVALS(1);
		}
	      else
		{
		  if (trace_traps)
		    printf("\n%d args passed; %d expected.\n",
			   e_nargs, arg_field);
		  TRAP0(e_nargs + 1);
		}
	      GOTO_TOP;

	    case 25:		/* CHECK-NARGS-GTE n */
	      if (e_nargs >= arg_field)
		{
		  POPVALS(1);
		}
	      else
		{
		  if (trace_traps)
		    printf("\n%d args passed; %d or more expected.\n",
			   e_nargs, arg_field);
		  TRAP0(e_nargs + 1);
		}
	      GOTO_TOP;

	    case 26:		/* STORE-SLOT n */
	      POPVAL(x);
	      CHECKTAG1(x, PTR_TAG, 2);
	      SATB_STORE(&REF_SLOT(x, arg_field), PEEKVAL());
	      GOTO_TOP;

	    case 27:		/* LOAD-SLOT n */
	      CHECKTAG0(PEEKVAL(), PTR_TAG, 1);
	      PEEKVAL() = REF_SLOT(PEEKVAL(), arg_field);
	      GOTO_TOP;

	    case 28:		/* MAKE-CLOSED-ENVIRONMENT n */
	      {
		ref_t *p;
		ref_t z;

#ifndef FAST
		if (arg_field == 0)
		  {
		    fprintf(stderr, "MAKE-CLOSED-ENVIRONMENT 0.\n");
		    fflush(stderr);
		  }
#endif

		/* The net stack effect is 1 - ARG_FIELD, so every value
		   the compiler generates is a pop and the CHECKVAL_POP
		   below covers it.  Zero is the one value that is a
		   push, and CHECKVAL_POP(-1) reserves nothing for it.  A
		   code vector is heap data like any other, so make the
		   room here rather than trusting the compiler never to
		   emit it -- the warning above that would have noticed
		   is compiled out of the shipped build.  This has to
		   happen before the allocation, since flushing the stack
		   can cons and would leave P stale. */
		if (arg_field == 0)
		  CHECKVAL_PUSH(1);

		ALLOCATE_SS(p, (size_t)(arg_field + 2),
			    "space crunch in MAKE-CLOSED-ENVIRONMENT");

		z = PTR_TO_REF(p);
		CHECKVAL_POP(arg_field - 1);

		*p++ = e_env_type;
		*p++ = INT_TO_REF(arg_field + 2);

		while (arg_field--)
		  *p++ = POPVAL_NOCHECK();

		PUSHVAL_NOCHECK(z);
	      }
	      GOTO_TOP;

	    case 29:		/* PUSH-CXT rel */

	      PUSH_CONTEXT(signed_arg_field);
	      GOTO_TOP;


	    case 30:		/* LOCATE-SLOT n */
	      /* Like LOAD-SLOT and STORE-SLOT, refuse to build a locative
		 out of something that is not a pointer. */
	      CHECKTAG0(PEEKVAL(), PTR_TAG, 1);
	      PEEKVAL()
		= PTR_TO_LOC(REF_TO_PTR(PEEKVAL()) + arg_field);
	      GOTO_TOP;

	    case 31:		/* STREAM-PRIMITIVE n */
	      switch (arg_field)
		{
		case 0:	/* get standard input stream. */
		  PUSHVAL(file_to_ref(stdin));
		  GOTO_TOP;

		case 1:	/* get standard output stream. */
		  PUSHVAL(file_to_ref(stdout));
		  GOTO_TOP;

		case 2:	/* get standard error output stream. */
		  PUSHVAL(file_to_ref(stderr));
		  GOTO_TOP;

		case 3:	/* fopen, mode READ */
		case 4:	/* fopen, mode WRITE */
		case 5:	/* fopen, mode APPEND */
		  POPVAL(x);
		  /* The file name arrives as a locative into a string's
		     data and a length.  Compiled code can reach this
		     instruction with anything at all in the first
		     position, so check it before dereferencing; TRAP1
		     pushes X back for the handler.  The length needs no
		     check of its own: oak_c_string clamps it. */
		  CHECKTAG1(x, LOC_TAG, 2);
		  {
		    char *s = (char *)oak_c_string((ref_t *) LOC_TO_PTR(x),
						   REF_TO_INT(PEEKVAL()));

		    FILE *fd;
		    if (trace_files)
		      printf("About to open '%s'.\n", s);
		    /* A FIFO's open waits for the other end. */
		    BLOCKING(fd = fopen(s,
					arg_field == 3 ? READ_MODE :
					arg_field == 4 ? WRITE_MODE :
					APPEND_MODE);
			     oak_stream_opened(fd, arg_field != 3));
		    free(s);
		    PEEKVAL() = ((fd == NULL) ? e_false : file_to_ref(fd));
		  }
		  GOTO_TOP;

		case 6:	/* fclose */
		  {
		    FILE *fd = ref_to_file(PEEKVAL());
		    int r;

		    BLOCKING(oak_stream_closing(fd); r = fclose(fd));
		    PEEKVAL() = BOOL_TO_REF(r != EOF);
		  }
		  GOTO_TOP;

		case 7:	/* fflush */
		  {
		    FILE *fd = ref_to_file(PEEKVAL());
		    int r;

		    BLOCKING(r = fflush(fd));
		    PEEKVAL() = BOOL_TO_REF(r != EOF);
		  }
		  GOTO_TOP;

		case 8:	/* putc */
		  POPVAL(x);
		  y = PEEKVAL();
		  CHECKCHAR1(y, 2);
		  {
		    FILE *fd = ref_to_file(x);
		    int c = REF_TO_CHAR(y), r;

		    BLOCKING(r = putc(c, fd));
		    oak_note_putc(c, fd);
		    PEEKVAL() = BOOL_TO_REF(r != EOF);
		  }
		  GOTO_TOP;

		case 9:	/* getc */
		  {
		    FILE *fd = ref_to_file(PEEKVAL());
		    int c;

		    BLOCKING(c = oak_getc(fd));
		    /* When possible, if an EOF is read from an interactive
		       stream, the eof should be cleared so regular stuff
		       can be read thereafter.  A read that failed, of a
		       directory say, answers #T, for Oaklisp to tell it
		       from end of file; but not on standard input, where
		       a prompt whose terminal has gone has ended. */
		    if (c == EOF)
		      {
			PEEKVAL() = e_nil;
			if (ISATTY(fd))
			  {
			    if (trace_files)
			      printf("Clearing EOF.\n");

			    clearerr(fd);
			  }
			else if (fd != stdin && ferror(fd))
			  {
			    clearerr(fd);
			    PEEKVAL() = e_t;
			  }
		      }
		    else
		      PEEKVAL() = CHAR_TO_REF(c);
		  }
		  GOTO_TOP;

		case 10:	/* check for interactiveness */
		  PEEKVAL() = ISATTY(ref_to_file(PEEKVAL()))? e_t : e_nil;
		  GOTO_TOP;

		case 11:	/* tell where we are */
		  {
		    /* ftell answers -1 on an unseekable or closed
		       stream, which is indistinguishable from a real
		       position once it is handed back as a fixnum.
		       Every other stream primitive reports failure as
		       NIL, so this one does too. */
		    long pos = ftell(ref_to_file(PEEKVAL()));

		    PEEKVAL() = (pos < 0) ? e_nil : INT_TO_REF(pos);
		  }
		  GOTO_TOP;

		case 12:	/* set where we are */
		  POPVAL(x);
		  {
		    FILE *fd = ref_to_file(x);
		    long i = (long)REF_TO_INT(PEEKVAL());

		    PEEKVAL() = fseek(fd, i, 0) == 0 ? e_t : e_nil;
		  }
		  GOTO_TOP;

		case 13:	/* change working directory */
		  POPVAL(x);
		  CHECKTAG1(x, LOC_TAG, 2);
		  {
		    char *s = oak_c_string((ref_t *) LOC_TO_PTR(x),
					   REF_TO_INT(PEEKVAL()));

		    PEEKVAL() = chdir(s) == 0 ? e_t : e_nil;
		    free(s);
		  }
		  /* if there is no chdir() then use this: */
		  /* PEEKVAL() = e_nil; */
		  GOTO_TOP;

		case 14:	/* rename a file */
		  {
		    /* Arguments are pushed last first, so the top of the
		       stack is the first one: old-loc, old-len, new-loc,
		       new-len, reading down. */
		    ref_t z;
		    char *from, *to;

		    /* Both name locatives are checked while all four
		       arguments are still on the stack, so a trap finds
		       them where the handler expects them; the deeper of
		       the two is reached through MAKE_BACK_VAL_PTR,
		       which makes sure the buffer holds it. */
		    {
		      ref_t *new_name_loc;

		      MAKE_BACK_VAL_PTR(new_name_loc, 2);
		      if (!TAG_IS(PEEKVAL(), LOC_TAG)
			  || !TAG_IS(*new_name_loc, LOC_TAG))
			TRAP0(4);
		    }

		    POPVAL(x);	/* locative to the old name */
		    POPVAL(y);	/* length of the old name */
		    POPVAL(z);	/* locative to the new name */
		    from = oak_c_string((ref_t *) LOC_TO_PTR(x),
					REF_TO_INT(y));
		    to = oak_c_string((ref_t *) LOC_TO_PTR(z),
				      REF_TO_INT(PEEKVAL()));

		    if (trace_files)
		      printf("About to rename '%s' to '%s'.\n", from, to);
		    PEEKVAL() = rename(from, to) == 0 ? e_t : e_nil;
		    free(from);
		    free(to);
		  }
		  GOTO_TOP;

		case 15:	/* load a native code module */
		  POPVAL(x);
		  CHECKTAG1(x, LOC_TAG, 2);
		  {
		    char *s = oak_c_string((ref_t *) LOC_TO_PTR(x),
					   REF_TO_INT(PEEKVAL()));

		    PEEKVAL() = oak_native_load(s) ? e_t : e_nil;
		    free(s);
		  }
		  GOTO_TOP;

		case 17:	/* embedded program character */
		  /* Index -1 answers whether there is an embedded
		     program at all; warm boot keeps quiet in one.  An
		     index off either end answers #f, like GETC at end
		     of file. */
		  x = PEEKVAL();
		  CHECKTAG0(x, INT_TAG, 1);
		  {
		    ssize_t i = REF_TO_INT(x);

		    if (oak_embedded_program == NULL)
		      PEEKVAL() = e_nil;
		    else if (i == -1)
		      PEEKVAL() = e_t;
		    else if (i < 0 || (size_t)i >= oak_embedded_program_size)
		      PEEKVAL() = e_nil;
		    else
		      PEEKVAL() = CHAR_TO_REF((unsigned char)
					      oak_embedded_program[i]);
		  }
		  GOTO_TOP;

		case 16:	/* compile a C file into a native module */
		  {
		    /* Arguments as for rename: c-loc, c-len, so-loc,
		       so-len, reading down from the top. */
		    ref_t z;
		    char *c_file, *so_file;

		    {
		      ref_t *so_name_loc;

		      MAKE_BACK_VAL_PTR(so_name_loc, 2);
		      if (!TAG_IS(PEEKVAL(), LOC_TAG)
			  || !TAG_IS(*so_name_loc, LOC_TAG))
			TRAP0(4);
		    }

		    POPVAL(x);
		    POPVAL(y);
		    POPVAL(z);
		    c_file = oak_c_string((ref_t *) LOC_TO_PTR(x),
					  REF_TO_INT(y));
		    so_file = oak_c_string((ref_t *) LOC_TO_PTR(z),
					   REF_TO_INT(PEEKVAL()));
		    /* The C compiler takes a while: with THREADS this
		       thread counts as parked meanwhile, so a collection
		       in another thread need not wait for it. */
		    {
		      bool built;

		      BLOCKING(built = oak_native_cc(c_file, so_file));
		      PEEKVAL() = built ? e_t : e_nil;
		    }
		    free(c_file);
		    free(so_file);
		  }
		  GOTO_TOP;

		case 18:	/* file-newer? loc1 len1 loc2 len2 */
		  {
		    /* Answer #t only if both files exist and the first
		       has a strictly later modification time.  The
		       loader uses this to prefer a .oak source that is
		       newer than its .oa object.  Arguments as for
		       rename. */
		    ref_t z;
		    char *first, *second;

		    {
		      ref_t *second_loc;

		      MAKE_BACK_VAL_PTR(second_loc, 2);
		      if (!TAG_IS(PEEKVAL(), LOC_TAG)
			  || !TAG_IS(*second_loc, LOC_TAG))
			TRAP0(4);
		    }

		    POPVAL(x);
		    POPVAL(y);
		    POPVAL(z);
		    first = oak_c_string((ref_t *) LOC_TO_PTR(x),
					 REF_TO_INT(y));
		    second = oak_c_string((ref_t *) LOC_TO_PTR(z),
					  REF_TO_INT(PEEKVAL()));
		    PEEKVAL() = oak_file_newer(first, second) ? e_t : e_nil;
		    free(first);
		    free(second);
		  }
		  GOTO_TOP;

		case 19:	/* thread-park ms-or-nil: nil timed out, else
				   what is left of the ms, or #t for nil */
		  x = PEEKVAL();
		  if (x != e_nil)
		    CHECKTAG0(x, INT_TAG, 1);
		  UNLOCALIZE_ALL();
		  {
		    long left
		      = oak_thread_park(x == e_nil ? -1L : (long)REF_TO_INT(x));

		    y = left < 0 ? e_nil : x == e_nil ? e_t : INT_TO_REF(left);
		  }
		  LOCALIZE_ALL();
		  PEEKVAL() = y;
		  GOTO_TOP;

		case 20:	/* thread-unpark index */
		  x = PEEKVAL();
		  CHECKTAG0(x, INT_TAG, 1);
		  PEEKVAL() = BOOL_TO_REF(oak_thread_unpark((int)REF_TO_INT(x)));
		  GOTO_TOP;

		case 21:	/* thread-sleep ms */
		  x = PEEKVAL();
		  CHECKTAG0(x, INT_TAG, 1);
		  UNLOCALIZE_ALL();
		  {
		    long left = oak_thread_sleep_ms((long)REF_TO_INT(x));

		    LOCALIZE_ALL();
		    PEEKVAL() = left > 0 ? INT_TO_REF(left) : e_t;
		  }
		  GOTO_TOP;

		case 22:	/* is this escape object's catch running? */
		  UNLOCALIZE_ALL();
		  PEEKVAL() = BOOL_TO_REF(oak_catch_live(PEEKVAL()));
		  GOTO_TOP;

		case 23:	/* character K of the working directory's
				   name, () past its end */
		  x = PEEKVAL();
		  CHECKTAG0(x, INT_TAG, 1);
		  PEEKVAL() = oak_cwd_char(REF_TO_INT(x));
		  GOTO_TOP;

		default:
		  printf("\nError (vm interpreter): "
			 "bad stream primitive %d.\n",
			 arg_field);
		  UNLOCALIZE_ALL();
		  maybe_dump_world(333);
		  oak_exit(EXIT_FAILURE);
		  GOTO_TOP;
		}

	    case 32:		/* FILLTAG n */
	      /* This implements CATCH/THROW */
	      x = PEEKVAL();
	      CHECKTAG0(x, PTR_TAG, 1);
	      UNLOCALIZE_ALL();
	      oak_rt_filltag(arg_field);
	      LOCALIZE_ALL();
	      GOTO_TOP;

	    case 33:		/* ^SUPER-CXT, ^SUPER-CXT-BR distance */
	      /* Analogous to FUNCALL-CXT[-BR]. */

	      POLL_SIGNALS();

	      PUSH_CONTEXT(signed_arg_field);

	      /* Fall through to tail recursive case: */
	      goto super_tail;


	    case 34:		/* ^SUPER-TAIL */

	      /* Do not move this below the label! */

	      POLL_SIGNALS();

	      /******************/
	    super_tail:
	      /******************/
	      /* No cache, no LAMBDA hack, things are easy.
	         Maybe not looking at the lambda hack is a bug?

	         On stack: type, operation, self, args... */
	      {
		ref_t the_type;
		ref_t y_type;
		ref_t meth_type;
		ref_t saved_method;

		POPVAL(the_type);
		x = PEEKVAL();	/* The operation. */
		/* Trapping with the type back where it was, as when no
		   method is found (TRAP1 pushed X, the operation or
		   whatever X held before). */
		if (!oak_type_p(the_type)
		    || !TAG_IS(x, PTR_TAG) || !oak_operation_p(x))
		  {
		    PUSHVAL(the_type);
		    TRAP0(e_nargs + 2);
		  }

		CHECKVAL_POP(1);

		y = PEEKVAL_UP(1);	/* Self. */

		y_type = get_type(y);

		saved_method = e_current_method;
		e_current_method = e_nil;

		oak_find_super_method(x, the_type,
				      &e_current_method, &meth_type);

		if (e_current_method == e_nil)
		  {
		    /* The trap may push a context frame (after
		       ^SUPER-CXT), which records the current method:
		       the caller's, not the nil the search left. */
		    e_current_method = saved_method;
		    if (trace_traps)
		      printf("No handler for ^super operation.\n");
		    PUSHVAL(the_type);
		    TRAP0(e_nargs + 2);
		  }
		/* This could be dispensed with if meth_type has no
		   ivars and isn't variable-length-mixin. */
		{
		  ref_t offset = lookup_bp_offset(y_type, meth_type);
		  SET_RECEIVER_BP(y, offset);
		}
	      }

	      x = e_current_method;

	      e_env = REF_TO_PTR(REF_SLOT(x, METHOD_ENV_OFF));
	      local_e_pc = CODE_SEG_FIRST_INSTR(e_code_segment =
					       REF_SLOT(x, METHOD_CODE_OFF));
	      GOTO_TOP;

	    case 35: case 36: case 37: case 38:	/* NATIVE k */
	    case 39: case 40: case 41: case 42:
	      /* Run natively compiled code from resume point K, the
		 argument plus 256 times the opcode's distance from 35;
		 see oak-native.h.  Signals are polled first, so a trap
		 here comes back to this same instruction.  (With
		 THREADS the code finds this thread's registers through
		 oak_thread_index_var, and UNLOCALIZE_ALL hands it the
		 alarm clock.) */
	      POLL_SIGNALS();
	      {
		oak_native_fn fn = oak_native_lookup(e_code_segment);

		if (fn == NULL)
		  {
		    /* Booting a world whose own code is native, without
		       its modules: there is no error system to trap to
		       yet, so say what is wrong and stop. */
		    if (e_argless_tag_trap_table == NULL)
		      {
			fprintf(stderr, "Fatal error (vm): this world needs "
				"its native modules (--native-module).\n");
			oak_exit(EXIT_FAILURE);
		      }
		    TRAP0(0);
		  }
		UNLOCALIZE_ALL();
		if (fn(((unsigned)(op_field - 35) << 8) | arg_field)
		    == OAK_NATIVE_FUNCALL)
		  {
		    LOCALIZE_ALL();
		    /* As if a FUNCALL-TAIL were failing, should it. */
		    instr = (22 << 2);
		    op_field = 22;
		    arg_field = e_nargs;
		    goto funcall_tail;
		  }
		LOCALIZE_ALL();
	      }
	      GOTO_TOP;

	    default:
	      printf("\nError (vm interpreter): "
		     "Illegal parametric instruction %d\n", op_field);
	      UNLOCALIZE_ALL();
	      maybe_dump_world(333);
	      oak_exit(EXIT_FAILURE);
	    }
	}
    }

  /* The above loop is infinite.  We branch down to here when instructions
     fail, normally from tag traps, and then branch back. */
  /*************/
 intr_trap:
  /*************/

  /* clear signal */
  /*signal_poll_flag = 0;*/
  /* Thread 0's only, as POLL_USER_SIGNALS has it: another thread here
     for its alarm took the user's interrupt as its own (IN-5). */
  if (signal_poll_flag THREADY(&& my_index == 0)) {
    /* We notify Oaklisp of the user trap by telling it that a noop
       instruction failed.  The Oaklisp trap code must be careful to
       return nothing extra on the stack, and to restore NARGS
       properly.  It is passed the old NARGS. */

    /* the NOOP instruction. */
    arg_field = op_field = instr = 0;
    signal_poll_flag = 0;
#if ENABLE_TIMER
  } else if (timer_counter > TIMEOUT) {
    /* We notify Oaklisp of a timeout trap by telling it that an
       "alarm" instruction failed.  This instruction, bound to
       arg_field 127, does not really exist.  There is, however,
       a handler function bound to that trap. */
    arg_field = 127;
    op_field = 0;
    instr = (127 << 8);
    timer_counter = 0;
#endif
  } else {
    /* How did we get here?  Just do a user trap to get to the debugger. */
    arg_field = op_field = instr = 0;
  }

  /******************/
 crash_trap_entry:
  /******************/

#ifndef FAST
  if (trace_traps)
    printf("\nINTR: opcode %d, argfield %d.",
	   op_field, arg_field);
#endif

  /* Back off of the current intruction so it will get executed
     when we get back from the trap code. */
  INCREMENT_PC(local_e_pc, -1);

  /* Pass the trap code the current NARGS. */
  x = INT_TO_REF(e_nargs);
  trap_nargs = 1;

  /**************/
 arg1_tt:
  /**************/

  /* X, the operand every TRAP1 site has popped, is in no root until it
     is pushed, and the flush allocates, which can be a safepoint: a
     bignum operand trapping at a buffer's edge as a collection began
     was freed (mark-sweep) or left stale (copying) (IN-3). */
  GC_MEMORY(x);
  CHECKVAL_PUSH(3);
  GC_RECALL(x);
  PUSHVAL_NOCHECK(x);

  /*************/
 arg0_tt:
  /*************/

  /* Reserve room for the pushes below: one ref for an argless
     instruction, two for a parametric one.  TRAP0 jumps straight here
     without reserving anything, so this cannot be left to the caller. */
  CHECKVAL_PUSH(2);

#ifndef FAST
  if (trace_traps)
    {
      printf("\nTag trap: ");
      print_instr(op_field, arg_field, local_e_pc);
      printf("Top of stack: ");
      printref(stdout, PEEKVAL());
      printf("\n");
    }
#endif

  /* Trick: to preserve tail recursiveness, push context only if next
     instruction isn't a RETURN and current instruction wasn't a FUNCALL
     (21, 22) or a CHECK-NARGS[-GTE] (24, 25).  LOAD-REG (20) and
     STORE-SLOT (26) get one like any other instruction: without it a
     STORE-SLOT trap's handler returned past the rest of the method. */

  if ((op_field < 21 || op_field > 25 || op_field == 23)
      && local_e_pc[0] != (24 << 8))
    PUSH_CONTEXT(0);

  /* Trapping instructions stash their argument counts here: */
  /* see below */

  if (op_field == 0)
    {
      /* argless instruction. */
      PUSHVAL_NOCHECK(e_argless_tag_trap_table[arg_field]);
      e_nargs = trap_nargs;
      /* Set the instruction dispatch in case the FUNCALL fails. */
      instr = (22 << 2);
      op_field = 22;
      arg_field = e_nargs;
      goto funcall_tail;
    }
  else
    {
      /* arg'ed instruction, so push arg field as extra argument */

      PUSHVAL_NOCHECK(INT_TO_REF(arg_field));
      PUSHVAL_NOCHECK(e_arged_tag_trap_table[op_field]);
      e_nargs = trap_nargs + 1;
      /* Set the instruction dispatch  in case the FUNCALL fails. */
      instr = (22 << 2);
      op_field = 22;
      arg_field = e_nargs;
      goto funcall_tail;
    }
}
