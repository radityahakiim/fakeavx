/*
 * Library for unmap_test, built twice with the same layout: unmap_add.so
 * (OP vpaddd) and unmap_sub.so (OP vpsubd, the same length). Each fK computes
 * c = (a OP b) << K for 8 dwords; the first instruction of every function is
 * the same in both.
 */
#ifndef OP
#error "build with -DOP=vpaddd or -DOP=vpsubd"
#endif
#define S(x) #x
#define STR(x) S(x)

#define F(k)									\
__attribute__((visibility("default"), noinline))				\
void f##k(const unsigned *a, const unsigned *b, unsigned *c)			\
{										\
	__asm__ volatile("vmovdqu (%0), %%ymm0\n\t"				\
			 STR(OP) " (%1), %%ymm0, %%ymm0\n\t"			\
			 "vpslld $" #k ", %%ymm0, %%ymm0\n\t"			\
			 "vmovdqu %%ymm0, (%2)\n\t"				\
			 "vzeroupper"						\
			 : : "r"(a), "r"(b), "r"(c) : "memory", "xmm0");		\
}

F(0) F(1) F(2) F(3) F(4) F(5) F(6) F(7) F(8) F(9) F(10) F(11) F(12) F(13) F(14) F(15)
F(16) F(17) F(18) F(19) F(20) F(21) F(22) F(23) F(24) F(25) F(26) F(27) F(28) F(29) F(30) F(31)
