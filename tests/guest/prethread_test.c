/*
 * A thread that exists before the process's first trap (with the module
 * loaded).
 *
 * Translated code keeps state in a per-thread block behind %gs. A thread
 * created before the process's first trap, which never traps itself, can
 * still reach an AVX instruction another thread has patched: it needs a
 * block too (kmod/main.c, fa_setup_threads()), or it faults at %gs:0x30.
 * The same goes for a thread such a thread creates (fa_new_task()).
 *
 * Two threads are created first and wait; the main thread runs the AVX2
 * function (trap, translate, patch); then they run it, one of them from a
 * third thread as well.
 */
#include <pthread.h>
#include <stdio.h>

static volatile int go;

/*
 * 16 live ymm registers: no xmm register is free to borrow, so the
 * translation keeps upper halves in the state block. Returns the sum of
 * 136 * (a[i] + b[i]).
 */
__attribute__((noinline)) static unsigned sum8(const unsigned *a, const unsigned *b)
{
	unsigned t[8], s = 0;

	__asm__ volatile(
		"vmovdqu (%0), %%ymm0\n\t"
		"vpaddd (%1), %%ymm0, %%ymm0\n\t"
		"vpaddd %%ymm0, %%ymm0, %%ymm1\n\t"
		"vpaddd %%ymm1, %%ymm0, %%ymm2\n\t"
		"vpaddd %%ymm2, %%ymm0, %%ymm3\n\t"
		"vpaddd %%ymm3, %%ymm0, %%ymm4\n\t"
		"vpaddd %%ymm4, %%ymm0, %%ymm5\n\t"
		"vpaddd %%ymm5, %%ymm0, %%ymm6\n\t"
		"vpaddd %%ymm6, %%ymm0, %%ymm7\n\t"
		"vpaddd %%ymm7, %%ymm0, %%ymm8\n\t"
		"vpaddd %%ymm8, %%ymm0, %%ymm9\n\t"
		"vpaddd %%ymm9, %%ymm0, %%ymm10\n\t"
		"vpaddd %%ymm10, %%ymm0, %%ymm11\n\t"
		"vpaddd %%ymm11, %%ymm0, %%ymm12\n\t"
		"vpaddd %%ymm12, %%ymm0, %%ymm13\n\t"
		"vpaddd %%ymm13, %%ymm0, %%ymm14\n\t"
		"vpaddd %%ymm14, %%ymm0, %%ymm15\n\t"
		"vpaddd %%ymm1, %%ymm0, %%ymm0\n\t"
		"vpaddd %%ymm2, %%ymm3, %%ymm2\n\t"
		"vpaddd %%ymm4, %%ymm5, %%ymm4\n\t"
		"vpaddd %%ymm6, %%ymm7, %%ymm6\n\t"
		"vpaddd %%ymm8, %%ymm9, %%ymm8\n\t"
		"vpaddd %%ymm10, %%ymm11, %%ymm10\n\t"
		"vpaddd %%ymm12, %%ymm13, %%ymm12\n\t"
		"vpaddd %%ymm14, %%ymm15, %%ymm14\n\t"
		"vpaddd %%ymm2, %%ymm0, %%ymm0\n\t"
		"vpaddd %%ymm4, %%ymm6, %%ymm4\n\t"
		"vpaddd %%ymm8, %%ymm10, %%ymm8\n\t"
		"vpaddd %%ymm12, %%ymm14, %%ymm12\n\t"
		"vpaddd %%ymm4, %%ymm0, %%ymm0\n\t"
		"vpaddd %%ymm8, %%ymm12, %%ymm8\n\t"
		"vpaddd %%ymm8, %%ymm0, %%ymm0\n\t"
		"vmovdqu %%ymm0, (%2)\n\t"
		"vzeroupper"
		: : "r"(a), "r"(b), "r"(t)
		: "memory", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7",
		  "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15");
	for (int i = 0; i < 8; i++)
		s += t[i];
	return s;
}

static const unsigned A[8] = { 1, 2, 3, 4, 5, 6, 7, 8 }, B[8] = { 10, 20, 30, 40, 50, 60, 70, 80 };
enum { W = 136 * 396, CALLS = 1000 };

/* every call must give W; returns the number of wrong results */
static void *calls(void *arg)
{
	unsigned long bad = 0;

	(void)arg;
	for (int i = 0; i < CALLS; i++)
		bad += sum8(A, B) != W;
	return (void *)bad;
}

/* created before the first trap; then creates a thread of its own */
static void *early(void *arg)
{
	pthread_t t;
	void *r1, *r2;

	while (!__atomic_load_n(&go, __ATOMIC_ACQUIRE))
		;	/* spin: no system call, no trap */
	if (arg)
		pthread_create(&t, NULL, calls, NULL);
	r1 = calls(NULL);
	if (!arg)
		return r1;
	pthread_join(t, &r2);
	return (void *)((unsigned long)r1 + (unsigned long)r2);
}

int main(void)
{
	pthread_t t1, t2;
	void *r1, *r2;
	unsigned a;

	pthread_create(&t1, NULL, early, (void *)1);
	pthread_create(&t2, NULL, early, NULL);
	a = sum8(A, B);		/* first trap of the process: translated and patched */
	a = sum8(A, B);		/* through the patch */
	__atomic_store_n(&go, 1, __ATOMIC_RELEASE);
	pthread_join(t1, &r1);
	pthread_join(t2, &r2);
	printf("RESULT: %s (main %u; 2 threads created before the first trap and 1 created by one of them, "
	       "%d calls each: %lu wrong)\n", a == W && !r1 && !r2 ? "PASS" : "FAIL", a, CALLS,
	       (unsigned long)r1 + (unsigned long)r2);
	return a == W && !r1 && !r2 ? 0 : 1;
}
