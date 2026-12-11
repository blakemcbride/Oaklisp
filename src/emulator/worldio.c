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


/***********************************************************************
 * Copyright (c) by Barak A. Pearlmutter and Kevin J. Lang, 1987-2000. *
 * Copyright (c) by Alex Stuebinger, 1998-99.                          *
 * Distributed under the GNU General Public License v2 or later        *
 ***********************************************************************/

#define _REENTRANT

#include <stddef.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include <limits.h>
#include "config.h"
#include "data.h"
#include "xmalloc.h"
#include "worldio.h"
#include "stacks.h"
#include "gc.h"
#include "weak.h"
#include "oak-header.h"
#include "native.h"


void xfread(void *ptr, size_t size, size_t nmemb, FILE *stream)
{
  size_t r = fread(ptr, size, nmemb, stream);
  if (r != nmemb) 
    {
      fprintf(stderr,
	      "error: expected to read %lu elements of size %lu but received %lu\n",
	      (unsigned long)nmemb, (unsigned long)size, (unsigned long)r);
      exit(EXIT_FAILURE);
    }
}


/*
 * Format of Oaklisp world image:
 *
 * UNUSED: <size of value stack>
 * UNUSED: <size of context stack>
 * <reference to method for booting>
 * <number of words to load>
 *
 * <words to load>
 *
 * <size of weak pointer table>
 * <contents of weak pointer table>
 * <generations of its slots, as many, raw, if the header says
 *  weak-generations=1: a dumped world; a cold one has none, all 0>
 */


static bool input_is_binary;

/* World files begin with a header line (see oak-header.h),

     ;oaklisp-world format=... word-size=... instructions-per-ref=... [endian=...]

   identifying the architecture they are for.  The format is "binary"
   for raw refs in native byte order, "cold" for the hex text produced
   by the cold linkers (in which cells holding a pair of opcodes are
   marked with a ^ and are byte order independent, so the same file
   boots either way, but its tagged values are shifted by the target's
   ref shift, so the word size still has to match), or "hex" for a
   text dump of raw refs.  Worlds without a header are legacy: four
   bytes of \002 (32-bit) or \004 (64-bit) introduce a binary world,
   anything else is a cold world. */

static const char *
world_header(const char *format)
{
  static char buf[OAK_HEADER_MAX];
  snprintf(buf, sizeof(buf),
	   ";oaklisp-world format=%s endian=%s word-size=%d instructions-per-ref=%d chars-per-word=%d weak-generations=1\n",
	   format, OAK_ENDIAN_NAME, OAK_WORD_SIZE, INSTRS_PER_REF, CHARS_PER_WORD);
  return buf;
}

/* Whether a world header is this emulator's, saying why not on
   standard error.  A world of the wrong word size or byte order has to
   be refused rather than discovered by crashing. */
static bool
world_header_ok(const char *file, oak_header_t *h)
{
  if (strcmp(h->kind, "world") != 0)
    {
      fprintf(stderr, "error: \"%s\" is an oaklisp-%s file, not a world.\n",
	      file, h->kind);
      return false;
    }
  if (h->word_size != 0 && h->word_size != OAK_WORD_SIZE)
    {
      fprintf(stderr,
	      "error: world \"%s\" is for %d-bit refs but this emulator uses %d-bit refs.\n",
	      file, h->word_size, OAK_WORD_SIZE);
      return false;
    }
  if (h->instrs_per_ref != 0 && h->instrs_per_ref != INSTRS_PER_REF)
    {
      fprintf(stderr,
	      "error: world \"%s\" has %d instructions per ref but this emulator uses %d.\n",
	      file, h->instrs_per_ref, INSTRS_PER_REF);
      return false;
    }
  {
    /* Worlds from before the field packed three characters per word. */
    int cpw = h->chars_per_word ? h->chars_per_word : 3;
    if (cpw != CHARS_PER_WORD)
      {
	fprintf(stderr,
		"error: world \"%s\" packs %d characters per string word but this emulator packs %d.\n",
		file, cpw, CHARS_PER_WORD);
	return false;
      }
  }
  if (h->endian[0] != '\0' && strcmp(h->endian, OAK_ENDIAN_NAME) != 0)
    {
      fprintf(stderr,
	      "error: world \"%s\" is %s-endian but this emulator is %s-endian.\n",
	      file, h->endian, OAK_ENDIAN_NAME);
      return false;
    }
  return true;
}

/* The same, exiting on a mismatch. */
static void
check_world_header(const char *file, oak_header_t *h)
{
  if (!world_header_ok(file, h))
    exit(EXIT_FAILURE);
}


/* These are for making the world zero-based and contiguous in dumps. */

static ref_t
contig(ref_t r, bool just_new)
{
  ref_t *p = ANY_TO_PTR(r);

  /* A reference that points outside both spaces cannot be made
     relative, so the dump would be written with a wild pointer in it
     and the damage only found at the next boot.  The other failures in
     this file exit; so does this one. */

  if (just_new)
    {
      if (NEW_PTR(p))
	return ((ref_t) (p - new_space.start) << REF_SHIFT) | (r & TAG_MASK);
      fprintf(stderr,
	      "Error (dumping world): non-new pointer %zu found.\n",
	      (size_t)r);
    }
  else if (SPATIC_PTR(p))
    return ((ref_t) (p - spatic.start) << REF_SHIFT) | (r & TAG_MASK);
  else if (NEW_PTR(p))
    return ((ref_t) (p - new_space.start + spatic.size) << REF_SHIFT) | (r & TAG_MASK);
  else
    fprintf(stderr,
	    "Error (dumping world): non-new or spatic pointer %zu found.\n",
	    (size_t)r);
  fflush(stderr);
  exit(EXIT_FAILURE);
}

#define contigify(r) ((r)&PTR_MASK ? contig((r),just_new) : (r))
#define CONTIGIFY(v) { if ((v)&PTR_MASK) (v) = contig((v),just_new); }


static ref_t
read_ref(FILE * d)
{
  /* Read a reference from a file: */
  int c;

  /* It's easy to read a reference from a binary file. */
  if (input_is_binary)
    {
      ref_t a;
      xfread((void *)&a, sizeof(ref_t), 1, d);
      return a;
    }
  else
    {
      ref_t a;
      unsigned long long b;
      fscanf(d, " ");
      bool swapem = (c = getc(d)) == '^';
      if (!swapem) ungetc(c, d);
      if (fscanf(d, "%llx", &b) != 1)
	{
	  printf("Error reading cold load file, might be truncated.\n");
	  exit(EXIT_FAILURE);
	}
      a = (ref_t)b;
      /* A ^-marked cell holds INSTRS_PER_REF opcodes, written as one
	 number with the first opcode most significant.  Arrange them
	 so that the first opcode comes first in memory: on a
	 big-endian machine shift them to the top of the ref, on a
	 little-endian one reverse the 16-bit fields. */
      if (swapem)
	{
#ifdef WORDS_BIGENDIAN
	  a <<= (OAK_WORD_SIZE - 16 * INSTRS_PER_REF);
#else
	  {
	    ref_t r = 0;
	    int i;
	    for (i = 0; i < INSTRS_PER_REF; i++)
	      r |= ((a >> (16 * i)) & 0xFFFF) << (16 * (INSTRS_PER_REF - 1 - i));
	    a = r;
	  }
#endif
	}
      return a;
    }				/* input_is_binary */
}


#define REFBUFSIZ 256

static ref_t refbuf[REFBUFSIZ];

/* Close the world file, reporting anything that went wrong on the way
   out.  Unchecked writes turn a full disk into a silently truncated
   world image, which only fails at the next boot. */

static bool
finish_world_file(FILE *wfp, const char *name)
{
  int bad = ferror(wfp);

  if (fclose(wfp) != 0)
    bad = 1;
  if (bad)
    fprintf(stderr, "error: writing \"%s\" failed;"
	    " the world image is incomplete.\n", name);
  return !bad;
}

static void
dump_binary_world(FILE *wfp, bool just_new)
{
  ref_t *memptr;
  ref_t theref;

  /* CAUTION: STACK SPACE!!! */

  int imod = 0;
  ref_t worlsiz = free_point - new_space.start;
  ref_t DUMMY = 0;

  fprintf(stderr, "Dumping in binary.\n");

  if (!just_new)
    worlsiz += spatic.size;

  fputs(world_header("binary"), wfp);

  /* Header information. */
  fwrite((const void *)&DUMMY, sizeof(ref_t), 1, wfp);
  fwrite((const void *)&DUMMY, sizeof(ref_t), 1, wfp);
  theref = contigify(e_boot_code);
  fwrite((const void *)&theref, sizeof(ref_t), 1, wfp);
  fwrite((const void *)&worlsiz, sizeof(ref_t), 1, wfp);

  /* Dump the heap. */
  /* Maybe dump spatic space. */
  if (!just_new)
    for (memptr = spatic.start; memptr < spatic.end; memptr++)
      {
	theref = *memptr;
	CONTIGIFY(theref);
	refbuf[imod++] = theref;
	if (imod == REFBUFSIZ)
	  {
	    fwrite((const void *)refbuf, sizeof(ref_t), imod, wfp);
	    imod = 0;
	  }
      }
  /* Dump new space. */
  for (memptr = new_space.start; memptr < free_point; memptr++)
    {
      theref = *memptr;
      CONTIGIFY(theref);
      refbuf[imod++] = theref;
      if (imod == REFBUFSIZ)
	{
	  fwrite((const void *)refbuf, sizeof(ref_t), imod, wfp);
	  imod = 0;
	}
    }
  if (imod != 0)
    fwrite((const void *)refbuf, sizeof(ref_t), imod, wfp);


  /* Weak pointer table. */
  theref = (ref_t) wp_index;
  fwrite((const void *)&theref, sizeof(ref_t), 1, wfp);

  for (imod = 0; imod < wp_index; imod++)
    {
      theref = wp_table[1 + imod];
      CONTIGIFY(theref);
      fwrite((const void *)&theref, sizeof(ref_t), 1, wfp);
    }

  /* Their generations (weak.c), which the numbers OBJECT-HASH gave
     out hold. */
  for (imod = 0; imod < wp_index; imod++)
    {
      theref = (ref_t) wp_gens[imod];
      fwrite((const void *)&theref, sizeof(ref_t), 1, wfp);
    }
}


static void
dump_ascii_world(FILE *wfp, bool just_new)
{
  ref_t *memptr, theref;
  long i;
  int eighter = 0;
  /* Always hexadecimal: read_ref() parses ascii worlds with "%llx",
     so a decimal dump could never be read back. */
  char *control_string = "%zx ";

  fprintf(stderr, "Dumping in ascii.\n");

  fputs(world_header("hex"), wfp);

  fprintf(wfp, control_string, (size_t)0 /*val_stk_size */ );
  fprintf(wfp, control_string, (size_t)0 /*cxt_stk_size */ );
  fprintf(wfp, control_string, (size_t)contigify(e_boot_code));
  fprintf(wfp, control_string,
	  (size_t)(free_point - new_space.start + (just_new ? 0 : spatic.size)));

  /* Maybe dump spatic space. */
  if (!just_new)
    for (memptr = spatic.start; memptr < spatic.end; memptr++)
      {
	if (eighter == 0)
	  fprintf(wfp, "\n");
	theref = *memptr;
	CONTIGIFY(theref);
	fprintf(wfp, control_string, (size_t)theref);
	eighter = (eighter + 1) % 8;
      }
  eighter = 0;
  for (memptr = new_space.start; memptr < free_point; memptr++)
    {
      if (eighter == 0)
	fprintf(wfp, "\n");
      theref = *memptr;
      CONTIGIFY(theref);
      fprintf(wfp, control_string, (size_t)theref);
      eighter = (eighter + 1) % 8;
    }
  fprintf(wfp, "\n");

  /* Write the weak pointer table. */

  fprintf(wfp, control_string, (size_t)wp_index);

  eighter = 0;

  for (i = 0; i < wp_index; i++)
    {
      if (eighter == 0)
	fprintf(wfp, "\n");
      theref = wp_table[1 + i];
      CONTIGIFY(theref);
      fprintf(wfp, control_string, (size_t)theref);
      eighter = (eighter + 1) % 8;
    }

  /* And their generations. */
  eighter = 0;
  for (i = 0; i < wp_index; i++)
    {
      if (eighter == 0)
	fprintf(wfp, "\n");
      fprintf(wfp, control_string, (size_t)wp_gens[i]);
      eighter = (eighter + 1) % 8;
    }
}

/* Dump the world to DUMP_FILE_NAME, answering whether it was written;
   the reason it was not is on standard error.  The image goes to a
   temporary file beside it, renamed over it once complete: a dump that
   failed part way -- a full disk, a file that cannot be made -- left a
   partial file in its place, so --world w.bin --dump w.bin destroyed
   w.bin (IO-4), and every failure exited, a DUMP-WORLD from a running
   session too (IO-5). */
bool
dump_world(bool just_new)
{
  size_t n = strlen(dump_file_name) + 8;
  char *tmp = (char *)xmalloc(n);
  FILE *wfp;
  bool ok;

  fprintf(stderr, "About to dump the oaklisp world.\n");
  snprintf(tmp, n, "%s.tmp", dump_file_name);
  wfp = fopen(tmp, dump_base == 2 ? WRITE_BINARY_MODE : WRITE_MODE);
  if (!wfp)
    {
      fprintf(stderr, "error: cannot open \"%s\" to dump the world.\n", tmp);
      free(tmp);
      return false;
    }
  if (dump_base == 2)
    dump_binary_world(wfp, just_new);
  else
    dump_ascii_world(wfp, just_new);
  ok = finish_world_file(wfp, tmp);
#ifdef _WIN32
  /* Windows' rename does not replace a file. */
  if (ok)
    (void)remove(dump_file_name);
#endif
  if (ok && rename(tmp, dump_file_name) != 0)
    {
      fprintf(stderr, "error: cannot rename \"%s\" to \"%s\".\n",
	      tmp, dump_file_name);
      ok = false;
    }
  if (!ok)
    (void)remove(tmp);
  free(tmp);
  return ok;
}

static void
reoffset(ref_t baseAddr,
	 ref_t * start,
	 long count)
{
  long index;
  ref_t *next;

  next = start;
  for (index = 0; index < count; index++)
    {
      if (*next & 2)
	*next += baseAddr;
      next++;
    }
}

static void read_world_stream(FILE * d, const char *str);
static bool scan_ref(FILE *d, bool binary, ref_t *r);
static bool skip_refs(FILE *d, bool binary, size_t n);

/* How many bytes are left in D from here, or -1 if it cannot be told
   (a pipe). */
#define REFS_IN(left) \
  (input_is_binary ? (size_t)(left) / sizeof(ref_t) : ((size_t)(left) + 1) / 2)
static long
bytes_left(FILE * d)
{
  long here = ftell(d), end;

  if (here < 0 || fseek(d, 0L, SEEK_END) != 0)
    return -1;
  end = ftell(d);
  if (fseek(d, here, SEEK_SET) != 0 || end < here)
    return -1;
  return end - here;
}

void
maybe_dump_world(int dumpstackp)
{
#ifdef THREADS
  int *my_index_p;
  int  my_index;
  my_index_p = oak_tls_get(index_key);
  my_index = *(my_index_p);
#endif
  /* Dump the stacks only for an internal abort.  EXIT passes a user's
     status straight through to HALT and accepts 0 through 10, so a
     script returning a conventional exit code must not get several
     hundred bytes of raw stack contents on its standard output; the
     codes the system raises itself (69 from a cold boot failure, 333
     from the interpreter) are all well above that range. */
  if (dumpstackp > 10)
    {
      dump_stack(&value_stack);
      dump_stack(&context_stack);
    }
  if (dump_flag)
    {
      /* The other threads are stopped before the image is written, by
	 the collection or in its place, and not let go again: they went
	 on with stacks that had been no roots, changing the heap that
	 was being written (TH-11). */
#ifdef USE_MARK_SWEEP
      /* The image dump_world writes holds spatic and new space, not the
	 mark-sweep collector's regions: without the compaction into new
	 space it was cut off at the first pointer into a region, the
	 status lost (IO-3).  So a dump always compacts first, whatever
	 the exit status or --predump-gc; after an internal error, when
	 the heap may not be in a state to compact, there is no dump. */
      if (dumpstackp > 10)
	fprintf(stderr, "World not dumped: the system stopped on an "
		"internal error (%d).\n", dumpstackp);
      else
	{
	  gc(true, true, "impending world dump", 0);
	  if (!dump_world(true))
	    exit(EXIT_FAILURE);
	}
#else
      bool ok;

      if (gc_before_dump && dumpstackp == 0)
	{
	  gc(true, true, "impending world dump", 0);
	  ok = dump_world(true);
	}
      else
	{
	  THREADY(oak_threads_stop());
	  ok = dump_world(false);
	}
      if (!ok)
	exit(EXIT_FAILURE);
#endif
    }
}

/* Whether the file STR can be loaded as a world, without loading it:
   it opens, it has a world header for this emulator (or a legacy
   binary world's), and a binary world holds the words it claims.  The
   reason it cannot is on standard error.  LOAD-WORLD asks first: the
   load frees the running world before it reads a word, and every
   failure of the load itself exits (IO-5). */
bool
world_file_loadable(const char *str)
{
  FILE *d = fopen(str, READ_BINARY_MODE);
  bool ok = true, binary = false, gens = false;
  int c;

  if (d == NULL)
    {
      fprintf(stderr, "error: cannot open \"%s\".\n", str);
      return false;
    }
  c = getc(d);
  if (c == (int)';')
    {
      oak_header_t h;

      if (!oak_read_header(d, &h))
	{
	  fprintf(stderr, "error: \"%s\" does not start with an Oaklisp"
		  " header.\n", str);
	  ok = false;
	}
      else if (!world_header_ok(str, &h))
	ok = false;
      else if (!strcmp(h.format, "binary"))
	binary = true;
      else if (strcmp(h.format, "cold") && strcmp(h.format, "hex"))
	{
	  fprintf(stderr, "error: world \"%s\" has unknown format \"%s\".\n",
		  str, h.format);
	  ok = false;
	}
      gens = h.weak_generations == 1;
    }
  else if (c == (int)'\002' || c == (int)'\004')
    {
      if ((c == (int)'\004' ? 64 : 32) != OAK_WORD_SIZE)
	{
	  fprintf(stderr, "error: \"%s\" is a %d-bit world.\n", str,
		  c == (int)'\004' ? 64 : 32);
	  ok = false;
	}
      else
	{
	  getc(d);
	  getc(d);
	  getc(d);
	  binary = true;
	}
    }
  else
    {
      fprintf(stderr, "error: \"%s\" is not an Oaklisp world.\n", str);
      ok = false;
    }
  /* All of it is there, the weak pointer table too: read_world exits
     on what is not (IO-14), after the running world is freed. */
  if (ok)
    {
      ref_t head[4], n;
      size_t i;

      for (i = 0; ok && i < 4; i++)
	ok = scan_ref(d, binary, &head[i]);
      if (ok && ((ssize_t)head[3] < 0
		 || !skip_refs(d, binary, (size_t)head[3])))
	ok = false;
      if (ok && (!scan_ref(d, binary, &n) || (ssize_t)n < 0
		 || n >= (ref_t)INT_MAX || (intptr_t)n > WP_SLOT_LIMIT
		 || !skip_refs(d, binary, gens ? 2 * (size_t)n : (size_t)n)))
	ok = false;
      if (!ok)
	fprintf(stderr, "error: \"%s\" is truncated or damaged.\n", str);
    }
  fclose(d);
  return ok;
}

/* For world_file_loadable: read one ref of a world file, BINARY or
   text, into *R, answering whether there was one. */
static bool
scan_ref(FILE *d, bool binary, ref_t *r)
{
  unsigned long long b;
  int c;

  if (binary)
    return fread(r, sizeof(ref_t), 1, d) == 1;
  if (fscanf(d, " ") < 0)
    return false;
  if ((c = getc(d)) != '^')
    ungetc(c, d);
  if (fscanf(d, "%llx", &b) != 1)
    return false;
  *r = (ref_t)b;
  return true;
}

/* Skip N refs, answering whether there were as many. */
static bool
skip_refs(FILE *d, bool binary, size_t n)
{
  ref_t r;

  if (binary)
    {
      long left = bytes_left(d);

      if (left < 0)		/* not seekable: read them */
	{
	  while (n-- > 0)
	    if (!scan_ref(d, true, &r))
	      return false;
	  return true;
	}
      if (n > (size_t)left / sizeof(ref_t))
	return false;
      return fseek(d, (long)(n * sizeof(ref_t)), SEEK_CUR) == 0;
    }
  while (n-- > 0)
    if (!scan_ref(d, false, &r))
      return false;
  return true;
}



void
read_world(char *str)
{
  FILE *d;

  if ((d = fopen(str, READ_BINARY_MODE)) == 0)
    {
      printf("Can't open \"%s\".\n", str);
      exit(EXIT_FAILURE);
    }
  read_world_stream(d, str);
}

/* Load a world image from memory: an executable built by oakc carries
   its world as an array (see oak-embed.h). */

void
read_world_mem(const unsigned char *bytes, size_t size)
{
  FILE *d;

#ifdef HAVE_FMEMOPEN
  d = fmemopen((void *)bytes, size, "r");
#else
  d = tmpfile();
  if (d != NULL
      && (fwrite(bytes, 1, size, d) != size || fseek(d, 0L, SEEK_SET) != 0))
    {
      fclose(d);
      d = NULL;
    }
#endif
  if (d == NULL)
    {
      fprintf(stderr, "Error: unable to set up the embedded world.\n");
      exit(EXIT_FAILURE);
    }
  read_world_stream(d, "<embedded world>");
}

static void
read_world_stream(FILE * d, const char *str)
{
  int magichar;
  bool has_gens = false;

  magichar = getc(d);
  input_is_binary = 0;
  if (magichar == (int)';')
    {
      oak_header_t h;
      if (!oak_read_header(d, &h))
	{
	  printf("Error: \"%s\" does not start with an Oaklisp header.\n", str);
	  exit(EXIT_FAILURE);
	}
      check_world_header(str, &h);
      has_gens = h.weak_generations == 1;
      if (!strcmp(h.format, "binary"))
	input_is_binary = 1;
      else if (strcmp(h.format, "cold") && strcmp(h.format, "hex"))
	{
	  printf("Error: world \"%s\" has unknown format \"%s\".\n", str, h.format);
	  exit(EXIT_FAILURE);
	}
    }
  else if (magichar == (int)'\002' || magichar == (int)'\004')
    {
      /* Legacy binary world; the magic byte encodes the ref size. */
      int world_bits = (magichar == (int)'\004') ? 64 : 32;
      if (world_bits != OAK_WORD_SIZE)
	{
	  printf("Error: %d-bit world loaded into %d-bit emulator.\n",
		 world_bits, OAK_WORD_SIZE);
	  exit(EXIT_FAILURE);
	}
      getc(d);
      getc(d);
      getc(d);
      input_is_binary = 1;
    }
  else
    {
      /* Legacy cold world, no header. */
      ungetc(magichar, d);
      printf("%s-endian %d-bit.\n",
	     OAK_ENDIAN_NAME[0] == 'b' ? "Big" : "Little", OAK_WORD_SIZE);
    }

  /* Obsolescent: read val_space_size and cxt_space_size: */
  (void)read_ref(d);
  (void)read_ref(d);

  e_boot_code = read_ref(d);

  /* The word count comes out of the file and goes straight into
     xmalloc(sizeof(ref_t) * count), so a count near SIZE_MAX/8 would
     wrap to a small allocation that the read below then overruns.  The
     weak pointer count further down is range checked the same way. */
  {
    ref_t world_size = read_ref(d);

    if ((ssize_t)world_size < 0
	|| (size_t)world_size > SIZE_MAX / sizeof(ref_t))
      {
	fprintf(stderr,
		"Error (loading world): bogus world size %zu.\n",
		(size_t)world_size);
	exit(EXIT_FAILURE);
      }
    /* The rest of the file bounds it too: a binary ref takes
       sizeof(ref_t) bytes and a text one at least two characters (the
       last, at the end of the file, may lack its separator), so
       a damaged size is refused here rather than allocated (a few
       damaged bytes could ask for gigabytes). */
    {
      long left = bytes_left(d);

      if (left >= 0
	  && (size_t)world_size > REFS_IN(left))
	{
	  fprintf(stderr,
		  "Error (loading world): \"%s\" claims %zu words but holds"
		  " at most %zu; truncated or damaged.\n", str,
		  (size_t)world_size, REFS_IN(left));
	  exit(EXIT_FAILURE);
	}
    }
    spatic.size = (size_t) world_size;
  }
  alloc_space(&spatic, spatic.size);

  e_boot_code += (ref_t) spatic.start;

  {
    long load_count;
    ref_t *mptr, next;

    load_count = spatic.size;
    mptr = spatic.start;

    if (input_is_binary)
      {
	xfread((void *)spatic.start, sizeof(ref_t), load_count, d);
	reoffset((ref_t) spatic.start, spatic.start, load_count);
      }
    else
      while (load_count != 0)
	{
	  next = read_ref(d);
	  if (next & 2)
	    next += (ref_t) spatic.start;
	  *mptr++ = next;
	  --load_count;
	}

    /* Load the weak pointer table.  The count comes out of the world
       file, so it has to be checked before it is narrowed to the int
       wp_index is: a truncated or corrupt world naming a count above
       INT_MAX would wrap to a negative and slip past the test. */
    {
      ref_t wp_count = read_ref(d);

      long left = bytes_left(d);

      if ((ssize_t)wp_count < 0 || wp_count >= (ref_t)INT_MAX
	  || (intptr_t)wp_count > WP_SLOT_LIMIT
	  || (left >= 0 && (size_t)wp_count > REFS_IN(left)))
	{
	  fprintf(stderr,
		  "Error (loading world): bogus weak pointer count %zu.\n",
		  (size_t)wp_count);
	  exit(EXIT_FAILURE);
	}
      wp_index = (int)wp_count;
    }

    /* The tables grow on demand, so a world with more weak pointers
       than the current capacity is fine; just make room for them. */
    ensure_wp_capacity(wp_index + 1);

    load_count = wp_index;
    mptr = &wp_table[1];

    if (input_is_binary)
      {
	xfread((void *)&wp_table[1], sizeof(ref_t), (long)wp_index, d);
	reoffset((ref_t) spatic.start, &wp_table[1], wp_index);
      }
    else
      while (load_count != 0)
	{
	  next = read_ref(d);
	  if (next & 2)
	    next += (ref_t) spatic.start;
	  *mptr++ = next;
	  --load_count;
	}

    /* The slots' generations (weak.c): those the world was dumped
       with, or 0 in a cold world and one from before them. */
    memset(wp_gens, 0, (size_t)wp_table_size * sizeof(uint32_t));
    if (has_gens)
      {
	int k;

	for (k = 0; k < wp_index; k++)
	  {
	    ref_t g = read_ref(d);

	    if (g > (ref_t)WP_GEN_MAX)
	      {
		fprintf(stderr, "Error (loading world): bogus weak pointer"
			" generation %zu.\n", (size_t)g);
		exit(EXIT_FAILURE);
	      }
	    wp_gens[k] = (uint32_t)g;
	  }
      }
  }

  /* The weak pointer hash table is rebuilt when e_nil is set. */
  fclose(d);

  /* Everything the native direct-call sites cached went with the old
     heap. */
  oak_native_flush_sites();
  oak_gmc_flush();
}
