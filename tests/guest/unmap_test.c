/*
 * Libraries loaded and unloaded over and over (with the module loaded).
 *
 *   unmap_test DIR [LOADS]     DIR holds unmap_add.so and unmap_sub.so
 *
 * The two libraries have the same layout and differ in one instruction per
 * function (vpaddd / vpsubd); they are loaded in turn, usually at the same
 * address. fakeavx must not run a translation of the library that was there
 * before (the first instruction of each function is the same in both), and
 * what it translated from an unloaded library must not pile up: the code
 * cache space goes back when the code is unmapped (kmod/main.c,
 * fa_mn_invalidate(), fa_reclaim()).
 */
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NF 32

static long rss_kb(void)
{
	char line[256];
	long kb = -1;
	FILE *f = fopen("/proc/self/status", "r");

	while (f && fgets(line, sizeof(line), f))
		if (!strncmp(line, "VmRSS:", 6))
			kb = atol(line + 6);
	if (f)
		fclose(f);
	return kb;
}

int main(int argc, char **argv)
{
	static const unsigned A[8] = { 1, 2, 3, 4, 5, 6, 7, 0x80000000u };
	static const unsigned B[8] = { 10, 20, 30, 40, 50, 60, 70, 1 };
	char add[4096], sub[4096];
	int loads = argc > 2 ? atoi(argv[2]) : 2000, same = 0, wrong = 0, i, k, j;
	long rss0 = 0, rss1;
	void *prev = NULL;

	if (argc < 2) {
		fprintf(stderr, "usage: %s DIR [LOADS]\n", argv[0]);
		return 2;
	}
	snprintf(add, sizeof(add), "%s/unmap_add.so", argv[1]);
	snprintf(sub, sizeof(sub), "%s/unmap_sub.so", argv[1]);
	for (i = 0; i < loads; i++) {
		int is_sub = i & 1;
		void *h = dlopen(is_sub ? sub : add, RTLD_NOW | RTLD_LOCAL);

		if (!h) {
			printf("RESULT: FAIL (dlopen: %s)\n", dlerror());
			return 1;
		}
		for (k = 0; k < NF; k++) {
			char name[8];
			void (*f)(const unsigned *, const unsigned *, unsigned *);
			unsigned c[8];

			snprintf(name, sizeof(name), "f%d", k);
			*(void **)&f = dlsym(h, name);
			if (!k) {
				same += (void *)f == prev;
				prev = (void *)f;
			}
			for (int rep = 0; rep < 3; rep++) {	/* trap, then through the patch */
				f(A, B, c);
				for (j = 0; j < 8; j++)
					if (c[j] != (is_sub ? A[j] - B[j] : A[j] + B[j]) << k) {
						if (wrong++ < 5)
							printf("load %d (%s) f%d: c[%d] = %#x, expected %#x\n",
							       i, is_sub ? "sub" : "add", k, j, c[j],
							       (is_sub ? A[j] - B[j] : A[j] + B[j]) << k);
						break;
					}
			}
		}
		dlclose(h);
		if (i == 99)
			rss0 = rss_kb();
	}
	rss1 = rss_kb();
	/* the previous module kept ~11 KB per load of these */
	printf("RESULT: %s (%d loads, %d at the previous one's address, %d wrong results; "
	       "RSS %+ld KB over the last %d loads)\n",
	       !wrong && rss1 - rss0 < 2048 ? "PASS" : "FAIL", loads, same, wrong,
	       rss1 - rss0, loads - 100);
	return !wrong && rss1 - rss0 < 2048 ? 0 : 1;
}
