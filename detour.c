/*-------------------------------------------------------------------------
 *
 * detour.c
 *	  Runtime detour of clauselist_selectivity_ext() in a server binary that
 *	  cannot be rebuilt.  FOR TEST STANDS ONLY: it rewrites machine code of
 *	  the running server.
 *
 * Taken from pg_clsel_detour.  x86-64 only.  The first 14 bytes of the
 * target are compared with the prologue GCC emits at -O2
 * -fno-omit-frame-pointer with CET enabled, copied into an executable
 * trampoline followed by a jump back to target + 14, and overwritten with
 * "jmp *0(%rip); .quad detour", which clobbers no registers.  On any
 * mismatch or refusal nothing is patched and the server keeps its own
 * estimates.
 *
 * Why the _ext function: with -flto every caller calls
 * clauselist_selectivity_ext() directly, so a detour on the wrapper
 * clauselist_selectivity() would catch nothing.
 *
 * The trampoline jumps back into the middle of the original function, to
 * an instruction without endbr64.  That is fine only because Linux does not
 * enforce indirect branch tracking (IBT) for user space; with user IBT on,
 * this jump would fault.  The trampoline itself starts with the copied
 * endbr64, so calling it through a pointer is fine either way.
 *
 * Loaded through shared_preload_libraries, the module patches the
 * postmaster once and every backend inherits the patched code via fork().
 * There is no unpatch: pg_1cref.enabled = off makes the detour pass every
 * list through unchanged.
 *
 * Copyright (c) 2026, Andrei Lepikhov
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "miscadmin.h"
#include "optimizer/optimizer.h"

#include "pg_1cref.h"

clauselist_selectivity_fn p1c_orig_clauselist = NULL;
const char *p1c_detour_status = "not installed";

#if defined(__x86_64__) && defined(__linux__)

#include <dlfcn.h>
#include <sys/mman.h>
#include <unistd.h>

/* endbr64; push %rbp; mov %rsp,%rbp; push %r15; push %r14; push %r13 */
static const unsigned char expected_prologue[] = {
	0xf3, 0x0f, 0x1e, 0xfa, 0x55, 0x48, 0x89, 0xe5,
	0x41, 0x57, 0x41, 0x56, 0x41, 0x55
};

#define STOLEN_BYTES	14		/* == sizeof(expected_prologue) == abs jmp */

/* jmp *0(%rip); .quad dest -- 14 bytes */
static void
write_abs_jmp(unsigned char *at, const void *dest)
{
	at[0] = 0xff;
	at[1] = 0x25;
	at[2] = at[3] = at[4] = at[5] = 0;
	memcpy(at + 6, &dest, sizeof(dest));
}

void
p1c_install_detour(void)
{
	unsigned char *target;
	unsigned char *tramp;
	unsigned char patch[STOLEN_BYTES];
	long		pg = sysconf(_SC_PAGESIZE);
	uintptr_t	start;
	uintptr_t	end;

	if (p1c_orig_clauselist != NULL)
		return;					/* already patched in this process */

	target = (unsigned char *) dlsym(RTLD_DEFAULT, "clauselist_selectivity_ext");
	if (target == NULL)
		target = (unsigned char *) &clauselist_selectivity_ext;

	if (target[0] == 0xff && target[1] == 0x25)
	{
		/* someone (pg_clsel_detour?) has patched it already */
		p1c_detour_status = "clauselist_selectivity_ext is already patched by another module";
		ereport(WARNING,
				(errmsg("%s: %s, not patching", MODULE_NAME, p1c_detour_status)));
		return;
	}

	if (memcmp(target, expected_prologue, STOLEN_BYTES) != 0)
	{
		p1c_detour_status = "unexpected prologue of clauselist_selectivity_ext";
		ereport(WARNING,
				(errmsg("%s: %s at %p, not patching",
						MODULE_NAME, p1c_detour_status, target),
				 errdetail("First bytes: %02x %02x %02x %02x %02x %02x %02x %02x.",
						   target[0], target[1], target[2], target[3],
						   target[4], target[5], target[6], target[7])));
		return;
	}

	/* trampoline: the stolen instructions, then a jump back past them */
	tramp = mmap(NULL, pg, PROT_READ | PROT_WRITE,
				 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (tramp == MAP_FAILED)
	{
		p1c_detour_status = "mmap of the trampoline failed";
		ereport(WARNING, (errmsg("%s: %s: %m", MODULE_NAME, p1c_detour_status)));
		return;
	}
	memcpy(tramp, target, STOLEN_BYTES);
	write_abs_jmp(tramp + STOLEN_BYTES, target + STOLEN_BYTES);
	if (mprotect(tramp, pg, PROT_READ | PROT_EXEC) != 0)
	{
		p1c_detour_status = "mprotect of the trampoline failed";
		ereport(WARNING, (errmsg("%s: %s: %m", MODULE_NAME, p1c_detour_status)));
		munmap(tramp, pg);
		return;
	}

	/* make the target's page(s) writable, patch, restore */
	start = (uintptr_t) target & ~((uintptr_t) pg - 1);
	end = ((uintptr_t) target + STOLEN_BYTES + pg - 1) & ~((uintptr_t) pg - 1);
	if (mprotect((void *) start, end - start,
				 PROT_READ | PROT_WRITE | PROT_EXEC) != 0)
	{
		p1c_detour_status = "cannot make the server's code writable";
		ereport(WARNING,
				(errmsg("%s: %s: %m", MODULE_NAME, p1c_detour_status),
				 errhint("A W^X policy (SELinux execmod, MemoryDenyWriteExecute, a hardened kernel) forbids it.")));
		munmap(tramp, pg);
		return;
	}
	write_abs_jmp(patch, (const void *) p1c_clauselist);
	p1c_orig_clauselist = (clauselist_selectivity_fn) tramp;
	memcpy(target, patch, STOLEN_BYTES);
	(void) mprotect((void *) start, end - start, PROT_READ | PROT_EXEC);
	__builtin___clear_cache((char *) target, (char *) target + STOLEN_BYTES);

	p1c_detour_status = "active";
	elog(LOG, "%s: clauselist_selectivity_ext at %p patched, trampoline at %p, pid %d",
		 MODULE_NAME, target, tramp, MyProcPid);
}

#else							/* not x86-64 Linux */

void
p1c_install_detour(void)
{
	p1c_detour_status = "the detour is implemented for x86-64 Linux only";
	ereport(WARNING, (errmsg("%s: %s", MODULE_NAME, p1c_detour_status)));
}

#endif
