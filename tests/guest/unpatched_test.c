/*
 * Provokes refused short patches: the stub window of a 4-byte AVX
 * instruction followed by "data16 fnop" (66 d9 d0, first byte 0x66) lies
 * ~1.6 GB above it. This program reserves that area first, so fakeavx
 * cannot place the stub. No decoder of fakeavx accepts that fnop, so
 * regions stop before it and it cannot be evicted either (kmod/main.c,
 * fa_ev_next(); an evictable neighbor like "paddd" would be, and nothing
 * would be left to test here).
 *
 *  - loop(): the instruction is a loop head, reached by a jump. It must
 *    still run correctly (trapping every time), and /proc/fakeavx/unpatched
 *    must name it, with the reason.
 *  - dv_func(): the instruction is reached by falling through from a 5-byte
 *    "mov", in a function laid out like LLVM's (int3 padding between
 *    functions). After a few traps fakeavx must patch the "mov" instead
 *    (fa_divert()), and the traps must stop.
 *  - gv_func(): the same, laid out like GCC's (the assembler's nop padding).
 *  - xt_func(): the instruction is only reached by a conditional jump, from
 *    a region that does not take it in (it is too far away), and nothing
 *    falls through to it, so it cannot be diverted. After a few traps the
 *    region's exit must jump to its translation (fa_retarget()), and the
 *    traps must stop.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdint.h>
#include <sys/mman.h>

/*
 * dv_func() again (gv_func()), after function starts with the assembler's nop
 * padding in front, as in GCC's output. It comes first, so that the
 * int3-padded ones below are not the function starts found before it.
 */
__asm__(
	".text\n"
	".p2align 4\n"
	"gv_f1:\n"
	"	xor %eax, %eax\n"
	"	ret\n"
	".p2align 4\n"
	"gv_f2:\n"
	"	mov $1, %eax\n"
	"	ret\n"
	".p2align 4\n"
	"gv_func:\n"
	"	mov $0x12345678, %eax\n"
	"	vpaddd %ymm1, %ymm2, %ymm0\n"
	"	.byte 0x66, 0xd9, 0xd0\n"
	"	paddd %xmm7, %xmm4\n"
	"	ret\n"
	".p2align 4\n");

/* Three function starts with int3 padding in front, as core/divert.c requires. */
__asm__(
	".text\n"
	".p2align 4, 0xcc\n"
	"int3\n"
	".p2align 4, 0xcc\n"
	"dv_f1:\n"
	"	xor %eax, %eax\n"
	"	ret\n"
	"int3\n"
	".p2align 4, 0xcc\n"
	"dv_f2:\n"
	"	mov $1, %eax\n"
	"	ret\n"
	"int3\n"
	".p2align 4, 0xcc\n"
	"dv_func:\n"
	"	mov $0x12345678, %eax\n"	/* b8 imm32: 5 bytes, gets the jump */
	"	vpaddd %ymm1, %ymm2, %ymm0\n"	/* c5 ed fe c1: window refused */
	"	.byte 0x66, 0xd9, 0xd0\n"	/* data16 fnop: not evictable */
	"	paddd %xmm7, %xmm4\n"		/* 66 0f fe e7 */
	"	ret\n"
	"int3\n"
	".p2align 4, 0xcc\n");

/* A tail reached only by a jump, beyond the region's reach (FA_RG_SPAN). */
__asm__(
	".text\n"
	".p2align 4, 0xcc\n"
	"xt_func:\n"
	"	.byte 0xc4, 0xe1, 0x6d, 0xfe, 0xc1\n"	/* vpaddd %ymm1, %ymm2, %ymm0: 5 bytes */
	"	xor %eax, %eax\n"
	"	jz xt_tail\n"
	"	ret\n"
	"	.skip 8192, 0xcc\n"
	".p2align 4, 0xcc\n"
	"xt_tail:\n"
	"	vpaddd %ymm1, %ymm2, %ymm0\n"	/* c5 ed fe c1: window refused */
	"	.byte 0x66, 0xd9, 0xd0\n"	/* data16 fnop: not evictable */
	"	paddd %xmm7, %xmm4\n"
	"	ret\n"
	"int3\n"
	".p2align 4, 0xcc\n");

static unsigned long stat(const char *name)
{
	char path[128];
	unsigned long v = 0;
	FILE *f;

	snprintf(path, sizeof(path), "/sys/module/fakeavx/parameters/%s", name);
	f = fopen(path, "r");
	if (f) {
		if (fscanf(f, "%lu", &v) != 1)
			v = 0;
		fclose(f);
	}
	return v;
}

__attribute__((noinline)) static void loop(int n, int *out)
{
	int a[8] = { 1, 2, 3, 4, 5, 6, 7, 8 }, b[4] = { 10, 20, 30, 40 };

	__asm__ volatile(
		"vmovdqu (%1), %%ymm1\n\t"
		"vmovdqu (%1), %%ymm2\n\t"
		"movdqu (%2), %%xmm4\n\t"
		"movdqu (%2), %%xmm7\n\t"
		"1:\n\t"
		"vpaddd %%ymm1, %%ymm2, %%ymm0\n\t"	/* c5 ed fe c1: 4 bytes */
		".byte 0x66, 0xd9, 0xd0\n\t"		/* data16 fnop: not evictable */
		"paddd %%xmm7, %%xmm4\n\t"		/* 66 0f fe e7 */
		"dec %0\n\t"
		"jnz 1b\n\t"
		"vmovdqu %%ymm0, (%3)\n\t"
		"movdqu %%xmm4, 32(%3)\n\t"
		"vzeroupper"
		: "+r"(n) : "r"(a), "r"(b), "r"(out) : "xmm0", "xmm1", "xmm2", "xmm4", "xmm7", "memory");
}

#define CALLS(name, fn)								\
__attribute__((noinline)) static void name(int n, int *out)			\
{										\
	int a[8] = { 1, 2, 3, 4, 5, 6, 7, 8 }, b[4] = { 10, 20, 30, 40 };	\
										\
	__asm__ volatile(							\
		"vmovdqu (%1), %%ymm1\n\t"					\
		"vmovdqu (%1), %%ymm2\n\t"					\
		"movdqu (%2), %%xmm4\n\t"					\
		"movdqu (%2), %%xmm7\n\t"					\
		"1:\n\t"							\
		"call " fn "\n\t"						\
		"dec %0\n\t"							\
		"jnz 1b\n\t"							\
		"vmovdqu %%ymm0, (%3)\n\t"					\
		"movdqu %%xmm4, 32(%3)\n\t"					\
		"vzeroupper"							\
		: "+r"(n) : "r"(a), "r"(b), "r"(out)				\
		: "rax", "xmm0", "xmm1", "xmm2", "xmm4", "xmm7", "memory");	\
}
CALLS(calls, "dv_func")
CALLS(gcalls, "gv_func")
CALLS(xcalls, "xt_func")

static int check(const int *out, int n)
{
	int ok = 1;

	for (int i = 0; i < 8; i++)
		ok &= out[i] == 2 * (i + 1);
	for (int i = 0; i < 4; i++)
		ok &= out[8 + i] == 10 * (i + 1) * (n + 1);
	return ok;
}

int main(void)
{
	uintptr_t text = (uintptr_t)loop & ~(uintptr_t)0xfffff;
	int out[12], n = 0, ok;
	unsigned long fast, dv, rt;
	char line[1024];
	FILE *f;

	/* reserve [text + 1 GB, text + 2.25 GB) in 16 MB pieces, around anything already there */
	for (uintptr_t a = text + (1ul << 30); a < text + (9ul << 28); a += 16ul << 20)
		n += mmap((void *)a, 16ul << 20, PROT_NONE,
			  MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE | MAP_NORESERVE,
			  -1, 0) != MAP_FAILED;
	printf("reserved %d x 16 MB above the program\n", n);

	loop(1000, out);
	ok = check(out, 1000);
	printf("loop head: %s\n", ok ? "correct" : "WRONG");

	fast = stat("stat_fast");
	dv = stat("stat_diverted");
	calls(100000, out);
	ok &= check(out, 100000);
	fast = stat("stat_fast") - fast;
	dv = stat("stat_diverted") - dv;
	printf("fall-through: %s, %lu traps in 100000 calls, %lu diverted\n",
	       check(out, 100000) ? "correct" : "WRONG", fast, dv);
	ok &= dv == 1 && fast < 100;

	fast = stat("stat_fast");
	dv = stat("stat_diverted");
	gcalls(100000, out);
	ok &= check(out, 100000);
	fast = stat("stat_fast") - fast;
	dv = stat("stat_diverted") - dv;
	printf("fall-through, GCC layout: %s, %lu traps in 100000 calls, %lu diverted\n",
	       check(out, 100000) ? "correct" : "WRONG", fast, dv);
	ok &= dv == 1 && fast < 100;

	fast = stat("stat_fast");
	dv = stat("stat_diverted");
	rt = stat("stat_retargeted");
	xcalls(100000, out);
	ok &= check(out, 100000);
	fast = stat("stat_fast") - fast;
	dv = stat("stat_diverted") - dv;
	rt = stat("stat_retargeted") - rt;
	printf("reached by a jump: %s, %lu traps in 100000 calls, %lu diverted, %lu exits retargeted\n",
	       check(out, 100000) ? "correct" : "WRONG", fast, dv, rt);
	ok &= dv == 0 && rt == 1 && fast < 100;

	f = fopen("/proc/fakeavx/unpatched", "r");
	while (f && fgets(line, sizeof(line), f))
		fputs(line, stdout);
	if (f)
		fclose(f);
	printf(ok ? "RESULT: PASS\n" : "RESULT: FAIL\n");
	return !ok;
}
