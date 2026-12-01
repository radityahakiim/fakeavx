CC ?= gcc
all: guest_test cpuid_test unpatched_test jit_test prethread_test unmap_test unmap_add.so unmap_sub.so
unpatched_test: unpatched_test.c
	$(CC) -O2 -fPIE -pie -o $@ unpatched_test.c
prethread_test: prethread_test.c
	$(CC) -O2 -fPIE -static-pie -pthread -o $@ prethread_test.c
unmap_test: unmap_test.c
	$(CC) -O2 -o $@ unmap_test.c -ldl
unmap_add.so: unmap_lib.c
	$(CC) -O2 -fPIC -shared -DOP=vpaddd -o $@ unmap_lib.c
unmap_sub.so: unmap_lib.c
	$(CC) -O2 -fPIC -shared -DOP=vpsubd -o $@ unmap_lib.c
jit_test: jit_test.c
	$(CC) -O2 -o $@ jit_test.c
cpuid_test: cpuid_test.c
	$(CC) -O2 -fPIE -msse4.2 -mpopcnt -static-pie -o $@ cpuid_test.c
ref.o: kern.c kern.h
	$(CC) -O2 -fPIE -mno-avx -DPFX=ref -c -o $@ kern.c
avx.o: kern.c kern.h
	$(CC) -O3 -fPIE -mavx2 -mpopcnt -DPFX=avx -DUSE_AVX -c -o $@ kern.c
guest_test: guest_test.c ref.o avx.o kern.h
	$(CC) -O2 -fPIE -mavx2 -mpopcnt -static-pie -o $@ guest_test.c ref.o avx.o -lpthread -lm
clean:
	rm -f *.o *.so guest_test cpuid_test unpatched_test jit_test prethread_test unmap_test
