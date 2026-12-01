# fakeavx — fast AVX / AVX2 / POPCNT for Core 2 on Linux

Design document. See README.md for what is implemented and tested; §15 lists
where the implementation departs from the original plan below. Items marked
**[verify]** were assumptions at design time.

## 1. Goal

Run unmodified x86-64 Linux binaries that use AVX, AVX2 and POPCNT on Core 2
Duo/Quad CPUs (Merom/Conroe: up to SSSE3; Penryn/Wolfdale/Yorkfield: up to
SSE4.1), delivered as a loadable kernel module, and much faster than Intel SDE.

**Why it can beat SDE.** SDE is built on Pin: it JIT-translates *every*
instruction of the process, so even code that never touches AVX pays the
translation tax. fakeavx leaves the process running natively and only gets
involved where an unsupported instruction actually sits. Non-AVX code runs at
100% native speed; AVX code runs as native SSE code generated once.

**Non-goals (v1):** 32-bit processes, AVX-512, kernel-mode AVX, ptrace/gdb
showing YMM registers, `/proc/cpuinfo` cosmetics, bit-exact FMA at full speed.

## 2. Hardware facts that shape the design

| Fact | Consequence |
|---|---|
| In 64-bit mode every `C4`/`C5` (VEX) byte sequence raises #UD on a pre-AVX CPU | Every AVX/AVX2/BMI/FMA instruction is its own trap. Nothing has to be found ahead of time. |
| `F3 0F B8` (POPCNT) raises #UD on Core 2 **[verify]** | Same mechanism covers POPCNT. |
| `LZCNT`/`TZCNT` do **not** trap — they silently run as `BSR`/`BSF` | Cannot be fixed by trapping. We must never advertise LZCNT/BMI1 in CPUID (§9). |
| No YMM state: XCR0 bit 2 cannot be set; Merom has no XSAVE at all | The upper 128 bits of YMM0–15 need software storage per thread (§5). |
| No CPUID faulting (Ivy Bridge+ feature), CPUID does not trap in ring 3 | Feature detection must be spoofed some other way (§9). |
| No PCID, CPU is Meltdown-affected so PTI is on | A user→kernel→user round trip costs on the order of 1,000+ cycles. **Per-instruction trapping is hopeless for hot code.** |
| No FSGSBASE, but userspace `%gs` is unused on x86-64 Linux | `%gs` is free to be our per-thread state pointer (§5). |
| Host SIMD is 128-bit: SSE2/SSE3/SSSE3 (+SSE4.1 on Penryn) | One 256-bit op becomes two 128-bit ops; some ops need synthesized sequences, with two template tiers (SSSE3 / SSE4.1). |

## 3. Core idea: the kernel translates, it never emulates

The obvious design — catch #UD, emulate the instruction inside the kernel,
return — pays the full trap cost on every executed instruction and forces the
kernel to manipulate user FPU state (messy with lazy FPU restore).

fakeavx instead treats the #UD as a **JIT request**:

1. #UD arrives from user mode at address `A`.
2. Look up `A` in the per-process translation cache. On a miss, decode the
   guest code starting at `A`, and emit an equivalent SSE-only sequence into a
   per-process executable **code cache**.
3. Set `regs->ip` to the translated code and return to user mode.
4. If possible, patch a `jmp` over the original instruction so that this site
   never traps again (§7).

Consequences:

- The kernel module contains **no floating-point code** and never touches user
  XMM state. It is a decoder + code emitter + patcher.
- Memory operands are accessed by the translated code in user mode, so page
  faults, SIGSEGV addresses and `mprotect` semantics are naturally correct.
- Complex instructions (gathers, FMA, variable shifts) call into a **user-mode
  helper blob** mapped into the process, rather than trapping.

```
 user process                                   kernel (fakeavx.ko)
┌──────────────────────────────┐
│ original text                │   #UD (first time only)
│   ...                        │ ─────────────────────────► die notifier
│   vaddps ymm0,ymm1,ymm2  ◄───┼── patched to jmp ──┐          │ lookup / decode
│   ...                        │                    │          │ translate, emit
├──────────────────────────────┤                    │          │ patch site
│ code cache (R-X)             │ ◄──────────────────┘          │
│   translated traces          │ ◄─────── regs->ip = trace ────┘
│   helper blob (gather, fma…) │
│   translation hash table     │
├──────────────────────────────┤
│ per-thread state (%gs)       │  ymm high halves, spill slots, scratch
└──────────────────────────────┘
```

## 4. Kernel entry point

`exc_invalid_op` → `do_error_trap()` calls `notify_die(DIE_TRAP, …)` before
raising SIGILL, and treats `NOTIFY_STOP` as "handled" **[verify on target
kernel]**. `register_die_notifier()` is exported, so no IDT hooking, no
kprobes on `noinstr` code, no kernel patching.

Handler outline:

```
if (val != DIE_TRAP || trapnr != X86_TRAP_UD || !user_mode(regs)) return NOTIFY_DONE;
if (!task_opted_in(current) || !user_64bit_mode(regs))            return NOTIFY_DONE;
local_irq_enable();                    /* task context; we may fault/sleep */
ok = fakeavx_handle(regs);             /* lookup → translate → redirect   */
local_irq_disable();
return ok ? NOTIFY_STOP : NOTIFY_DONE; /* DONE → normal SIGILL            */
```

Processes are **opt-in** (launcher `fakeavx-run ./app` registers itself through
`/dev/fakeavx`, inherited over fork/exec), with a sysfs switch for global mode.
This keeps the blast radius small while the translator matures.

## 5. Guest state

Low 128 bits of each YMM live in the real XMM register. High halves live in a
per-thread **state block** addressed by `%gs`:

```
gs:0x000  hi[16]      16 × 16 bytes, 16-byte aligned   (ymm0..15 upper halves)
gs:0x100  zflag[16]   byte per register: "upper half is logically zero"
gs:0x110  spill slots (xmm + gpr scratch), helper scratch, flags save
gs:0x1xx  self pointer, tid, shadow-stack pointer for signals
```

The module allocates the block with `vm_mmap()` on first trap in a thread and
installs the base the same way `arch_prctl(ARCH_SET_GS)` does
(`thread.gsbase` + `MSR_KERNEL_GS_BASE`, selector 0).

- New thread (`CLONE_VM`): a fork hook (tracepoint or kprobe) allocates a fresh
  block and copies the parent's contents; plain `fork()` gets a COW copy for free.
- Threads that exist when the process first meets fakeavx (its first trap, or
  a `cpuid` uprobe) get a block at that moment (`fa_setup_threads()`), and so
  does a thread created by one that has none yet. A thread that never traps
  can still reach code another thread has patched, and the stubs use `%gs`:
  without a block it faulted at `%gs:0x30` (found by
  `bench/fakeavx-stress.ts`, whose worker threads start before the first
  trap in a VM where POPCNT does not trap; `tests/guest/prethread_test`).
  Without FSGSBASE, which no CPU fakeavx is for has, the kernel loads a
  thread's GS base from `thread.gsbase` when it switches the thread in and
  never reads it back, so setting the field is enough for a thread that is not
  running; one that is running gets the MSR written by an IPI.
- A process that sets its own GS base (64-bit Wine, a few runtimes) is detected
  and refused in v1.

**Principle: all per-process state lives in the process's own memory** — code
cache, translation hash table, state blocks. Fork duplicates it consistently
with the patched text, exec/exit destroy it, and the kernel keeps almost
nothing per mm. The kernel treats that memory as untrusted input; the worst a
process can do by corrupting it is redirect itself to its own addresses.

## 6. Translation

### 6.1 Decoder
Own table-driven VEX decoder (maps 0F / 0F38 / 0F3A, L, W, pp, vvvv, ModRM/SIB,
RIP-relative), plus enough of a legacy decoder to *relocate* ordinary integer
instructions inside a trace (length, RIP-relative fixups, branch targets).
Written as OS-agnostic C so the same code builds in userspace for testing (§11).

### 6.2 Lowering classes

| Class | Examples | Lowering |
|---|---|---|
| VEX.128 / scalar | `vaddsd`, `vmovaps xmm`, `vpshufb xmm` | Legacy SSE op (+ `movaps` to fix 3-operand form), mark upper half zero. ~1.0–1.3× native cost. **This is most of what `-mavx` code executes.** |
| 256-bit lane-wise | `vaddps`, `vpaddd`, `vpshufb`, `vpand`, `vpcmpeq*`, shifts | Same SSE op applied to low (register) and high half. |
| Cross-lane moves | `vextractf128`, `vinsertf128`, `vperm2f128`, `vpermq`, `vbroadcast*` | Mostly plain moves between halves — cheap, sometimes cheaper than native. |
| Needs synthesis | `vpcmpgtq` (no SSE4.2), SSE4.1 ops on Merom (`pmulld`, `pblendvb`, `ptest`, `pmovzx*`, `roundps`, `pminsd`…) | Template sequences; host tier chosen at module load. |
| Helper call | gathers, `vpsllv*/vpsrlv*/vpsrav*`, `vpermd/vpermps`, `vmaskmov*`, FMA, F16C, `pdep/pext` | Call into user-mode helper blob (plain C built with `-msse2`, embedded in the module). |
| State ops | `vzeroupper`, `vzeroall` | Set `zflag[]` (lazy), no data movement. |
| Flag producers | `vptest`, `vtestps`, `vucomiss`, `popcnt` | Sequences that end by producing exact EFLAGS. |
| POPCNT | `popcnt r, r/m` | Inline SWAR (or SSSE3 `pshufb` nibble table), ~15 cycles vs >1,000 for a trap. |

Three-operand aliasing (`dst == src2` for non-commutative ops), unaligned
memory operands (`vmovups`/VEX relaxes alignment → use `movups` loads, never
fold memory into an aligned-only SSE operand), and MXCSR exception behaviour are
handled in the templates.

## 7. Optimization techniques

In priority order — each is independently shippable.

**O1. Translation cache.** `rip → translation` hash table (in process memory).
A repeat trap costs trap + lookup + redirect, no decode. Baseline tier.

**O2. Site patching — eliminate the trap.** Overwrite the trapping instruction
with `jmp rel32` into the code cache; the trace ends with `jmp` back. Cost after
patching: two direct jumps. Rules:
- Only patch an instruction that is itself ≥5 bytes, and only overwrite bytes
  of that one instruction. Later instructions in the run stay intact, so a
  branch into the middle of the run still lands on a valid (trapping) original.
- Code cache regions are allocated within ±2 GB of each text mapping.
- Sites with a <5-byte head stay on O1 unless O3/O4 swallow them.
- **Cross-modification is safe for free:** the first byte (`C4`/`C5`) always
  traps on this CPU. Write the 4 displacement bytes first, then flip byte 0 to
  `E9`. A racing thread either takes #UD (handler redirects it) or sees the
  finished jump — the same idea as the kernel's int3 `text_poke_bp`, without IPIs.
- Text is written with `access_process_vm(FOLL_FORCE)` → private COW page, as
  ptrace/uprobes do.

**O3. Trace formation, not single instructions.** Translate forward from the
trap point through the whole basic block and across direct branches, relocating
the ordinary integer instructions in between (loop counters, pointer bumps,
`cmp/jcc`). A hot loop then runs *entirely* inside the code cache: one entry
per loop, not per iteration. Traces end at indirect branches, `call` (emitted
as push-original-return-address + `jmp`, keeping unwinders and C++ EH correct),
`ret`, `syscall`, or a size limit.

**O4. Trace chaining and lookahead.** When a trace exits to original address
`T`, `T` is a known instruction boundary. Scan forward from `T`; if VEX code
follows shortly, extend/link to a translation of `T` directly cache-to-cache.
This catches the short-head sites O2 could not patch.

**O5. High-half register caching (the big one for 256-bit loops).** Guest code
in a trace typically uses a handful of YMM registers. Host XMM registers the
trace never references are borrowed to hold the *upper halves* of the ones it
does: guest `ymm0` ↔ host (`xmm0`, `xmm9`). Borrowed registers are spilled to
`gs:` at trace entry and restored at exits (not at all if liveness shows they
are overwritten first). Inside the loop a 256-bit op is then exactly two
register-register SSE ops — no memory traffic, no store-forwarding latency in
dependency chains. Falls back to `gs:`-memory operands when no register is free.

**O6. Lazy upper-zero tracking.** VEX.128 writes and `vzeroupper` must zero
upper halves. Instead of storing zeros, set `zflag[reg]` (a `movb`, which does
not touch EFLAGS), deduplicated within a trace by static known-zero tracking.
Only a trace that *reads* a high half materializes it, via a flag-free check
(`jrcxz`) at trace entry. Scalar/128-bit AVX code — the common case — never
computes a high half at all.

**O7. EFLAGS liveness.** AVX arithmetic does not modify flags, so glue code is
restricted to flag-neutral instructions (`mov`, `lea`, `movb`, `jrcxz`). Where
a cheaper sequence needs `shl/or/add` (e.g. combining two `pmovmskb` results
for `vpmovmskb ymm`, POPCNT's SWAR), a forward scan proving the flags are dead
(next flag writer precedes any reader) allows it. Otherwise save/restore with
`lahf`/`seto`, never `pushf` (slow, and the red zone is live).

**O8. Inline helpers, no traps for hard instructions.** Gathers, variable
shifts, FMA etc. call the user-mode blob with a private calling convention
(operands passed via `gs:` slots, all guest registers preserved). FMA uses an
exact software path; an opt-in "fast-math FMA" (`mul`+`add`, not bit-exact)
can be offered per process.

**O9. Peepholes and idioms.** `vxorps r,r,r`/`vpxor` zero idiom → `pxor` + zflag;
`vpcmpeq r,r,r` ones idiom; `vmovaps` reg-reg → single `movaps` + `hi` move or
rename; `vextractf128 $1` + op + `vinsertf128` fusion; dead high-half
elimination when a later instruction in the trace fully overwrites the register.

**O10. Host-tier templates.** Chosen once at module load from real CPUID:
SSE4.1 forms on Penryn, SSSE3 synthesis on Merom.

**O11. Cheap slow path.** Per-CPU decode scratch, lock-free cache lookup,
translation done with IRQs on. Optionally document `pti=off` as a user choice
that roughly halves residual trap cost (with its security cost stated).

### Expected performance (estimates, to be measured)

| Code | fakeavx | Naive in-kernel emulation | SDE |
|---|---|---|---|
| Non-AVX code in the process | 1.0× (native) | 1.0× | several × slower |
| Scalar / VEX.128 code, patched | ~1.0–1.3× of SSE build | 100×+ | several × |
| 256-bit loops, reg-cached (O5) | ~2–3× of what a native 128-bit build costs | 100×+ | several × |
| Unpatchable cold sites (O1 only) | ~1,000+ cycles each | same | n/a |

## 8. Correctness hazards

- **Signals.** A handler interrupting a trace sees `rip` in the code cache
  (resuming there is fine). A handler that itself uses AVX would clobber the
  interrupted code's high halves, since the kernel signal frame has no YMM
  area. Fix: hook signal delivery/`rt_sigreturn` to push/pop the `gs:` state on
  a per-thread shadow stack and to map a cache `rip` back to the original
  instruction boundary (each guest instruction's fragment is restartable).
  Scheduled after the core works.
- **Faulting memory operands** inside a trace report a cache `rip` in
  `ucontext`; same remapping table solves it.
- **Self-inspecting / self-modifying code** (checksummed text, JITs rewriting
  code we translated): detect writes via page protection of translated source
  ranges is possible later; v1 documents it as unsupported.
- **Indirect jumps into the middle of a patched instruction**: not produced by
  compilers; accepted risk.
- **MXCSR/exception flags, NaN propagation, denormals**: lane-wise SSE ops
  match AVX semantics; synthesized sequences and helpers must be tested for it.
- **`vmaskmov`/gather fault suppression**: masked-off elements must not fault;
  helpers access only selected elements.

## 9. Making software *choose* AVX: CPUID and XGETBV

Binaries built with `-mavx2` / `-march=haswell` / `x86-64-v3` just work. Runtime
dispatchers (glibc ifuncs, OpenBLAS, ffmpeg, JITs) check CPUID and XGETBV first.

**XGETBV** (must report XCR0 with the YMM bit):
- Merom has no XSAVE → `xgetbv` raises #UD → we answer `XCR0 = 7` in the handler.
- Penryn has XSAVE; boot with `noxsave` so `CR4.OSXSAVE` stays clear and
  `xgetbv` raises #UD as well **[verify]**.

**CPUID** cannot be trapped on this hardware. Options, in order of preference:

1. **uprobes on known CPUID sites (recommended).** A userspace tool
   (`fakeavx-scan`) finds real `cpuid` instructions in an ELF file by
   disassembling from function starts (symbols / `.eh_frame`), caches results
   by build-id, and hands `(inode, offset)` lists to the module, which registers
   uprobes. The uprobe handler fills in spoofed leaf 1 / leaf 7 results for
   opted-in tasks and skips the instruction **[verify that a uprobe handler may
   advance `ip` on the target kernel]**. The kernel handles every mapping and
   every future `mmap` of that file. Covering `ld.so` + `libc` handles most
   software; the scanner covers the rest on demand.
2. **VT-x thin hypervisor.** CPUID exits unconditionally under VMX, so a
   minimal "host-as-guest" hypervisor spoofs it perfectly. Large extra
   subsystem, many Core 2 SKUs lack VT-x; kept as a possible later phase.
3. No spoofing — only statically-AVX binaries work.

Advertised: AVX, AVX2, POPCNT, OSXSAVE (+ FMA, F16C, BMI2, MOVBE once
implemented). **Never** advertised: LZCNT/ABM and BMI1 (because `lzcnt`/`tzcnt`
cannot trap), AVX-512, AES-NI/PCLMUL unless implemented. Note this means a
strict `x86-64-v3` check (which requires LZCNT+BMI1) will correctly fail.

## 10. Security and robustness

- The decoder parses attacker-controlled bytes in kernel context: bounded
  reads via `copy_from_user`, strict length limits, fuzzed in userspace first.
- Emitted code only ever runs in ring 3 with the process's own privileges.
- Code cache is mapped R-X; the kernel writes through `access_process_vm`.
- Per-process cache size cap; when full, flush and unpatch-or-retranslate.
- Anything undecodable → `NOTIFY_DONE` → the normal SIGILL. Never guess.
- Module unload: refuse while opted-in processes exist.

## 11. Testing strategy

- **Differential testing on an AVX2 machine (the dev box).** The translator
  core is plain C; a userspace harness runs each instruction natively and its
  SSE-only translation on random and edge-case inputs (NaNs, denormals, all
  mask patterns, aliasing combinations) and compares registers, memory, flags
  and MXCSR. This validates the bulk of the project with no kernel involved.
- **Decoder fuzzing** against a reference disassembler (Capstone/XED).
- **Kernel integration in QEMU TCG** with `-cpu core2duo` / `-cpu Penryn`,
  where VEX really raises #UD. (WSL2 on a modern host cannot exercise the trap
  path.)
- **Real hardware** last: Merom and Penryn, for errata, timing and benchmarks
  (glibc string functions, x264/ffmpeg, OpenBLAS, a `-march=haswell` SPEC-like set).

## 12. Milestones

| # | Deliverable | Techniques |
|---|---|---|
| M0 | Userspace decoder + translator core + differential harness; VEX.128 and lane-wise 256-bit subset; POPCNT | — |
| M1 | Kernel module: die notifier, opt-in, state block via `%gs`, code cache, single-instruction translation | O1, O10 |
| M2 | Site patching | O2 |
| M3 | Traces, chaining, flag liveness | O3, O4, O7 |
| M4 | High-half register caching, lazy zero tracking, peepholes | O5, O6, O9 |
| M5 | Helper blob: gathers, variable shifts, permutes, maskmov; then FMA/F16C/BMI2 | O8 |
| M6 | XGETBV + CPUID spoofing (scanner + uprobes) | §9 |
| M7 | Signal shadow stack, `rip` remapping, thread/fork hardening | §8 |

## 13. Proposed layout

```
core/      decoder, lowering templates, emitter, trace builder   (OS-agnostic C)
helpers/   user-mode helper blob (SSE2-only C/asm)
kmod/      die notifier, mm/cache management, patcher, uprobes, /dev/fakeavx
tools/     fakeavx-run (launcher), fakeavx-scan (CPUID site finder)
tests/     differential harness, decoder fuzzer, QEMU integration scripts
```

## 14. Open questions

1. Confirm the `notify_die` path and uprobe `ip`-skip on the kernel version we target (which one?).
2. Target CPUs: Merom + Penryn, or Penryn only? (Penryn-only drops the SSSE3 synthesis tier.)
3. Is FMA/BMI2/F16C in scope, or strictly AVX + AVX2 + POPCNT?
4. Is bit-exact FMA required, or is an opt-in fast mode acceptable?
5. Is booting with `noxsave` acceptable on Penryn machines?

## 15. Implementation notes (what changed while building it)

**Scope.** Penryn natively; SSSE3-only CPUs through C implementations of SSE4.1 (no synthesized templates). FMA, F16C
and BMI are out: AVX/AVX2/POPCNT do not depend on them. Implemented: O1, O2,
O3, O4 (within a region), O5, O8, O10. Not implemented: O6, O7, O9.

**Sleeping in the #UD handler (§4).** Confirmed on 6.18.39: `do_error_trap()`
calls `notify_die()` and honours `NOTIFY_STOP`. But the die chain is an atomic
notifier chain walked under `rcu_read_lock()`, and translation has to sleep
(user memory, `mmap`). `task_work_add()` is not exported to modules. The
handler therefore has two paths:

- *fast path*, fully atomic: look up the translation, compare the guest bytes
  with `copy_from_user_nofault()`, set `regs->ip`.
- *slow path*: drop out of the RCU section, enable interrupts, do the work,
  re-enter, and always return `NOTIFY_STOP`. That is sound only because
  `notifier_call_chain()` does not look at the chain again after a STOP, and
  because an in-flight counter keeps the module from unloading meanwhile. If
  the slow path decides the instruction is not ours, it records that and
  returns without changing `rip`; the instruction traps again and the fast
  path lets the normal SIGILL happen.

**Per-process state (§5).** The translation table lives in the kernel (an
xarray per mm, torn down from an mmu notifier), not in process memory; a
forked child simply re-translates on demand. Each entry stores the guest bytes
it was made from, so stale entries (unmapped library, rewritten JIT code) are
detected on the fast path. Only that one instruction's bytes are checked, so
code that is not read-only and file-backed (JIT output, writable memory) is
translated one instruction at a time, never as a region: a JIT rewrites code
in place, typically patching a constant or jump a few instructions after an
unchanged first one, and a region kept running its old copy of them (found
by test; `tests/guest/jit_test`).

When code is unmapped (munmap, dlclose, a mapping replaced), an mmu notifier
(`MMU_NOTIFY_UNMAP` only) takes everything translated from that range out of
the tables: records, replaced records, region exits. It runs with `mmap_lock`
held for writing, so it cannot take the per-mm mutex (taken before
`mmap_lock` elsewhere); the records wait on lock-free lists, and the next
trap frees them and gives their code cache space back (`fa_reclaim()`),
filled with `int3`. Each region body is an object its records and the exits
inside it refer to; it goes back when the last of them does. The cache
allocator takes freed space before growing a region. Before this, the space
was never given back (a long run under Bun on the T61 grew ~37 KB per load
and unload of a 20-kernel library), and the stale records were only caught
if their first bytes differed: an instruction that traps every time, loaded
again at the same address in a library whose first instruction there is the
same, ran the old library's region (`tests/guest/unmap_test` with
`patch=0`). A record replaced while its code is still mapped is kept until
then, since a guest jump may still lead to its stub; JIT code is never
patched, and its replaced records go at once with their space still taken,
as before (a thread may still be in it).

State blocks come from a per-mm pool so that a
kprobe on `wake_up_new_task` can hand a new thread its own block from atomic
context; a kprobe on `do_exit` returns it.

**Patching instructions shorter than 5 bytes (extends O2).** Most register-only
AVX instructions are 4 bytes and `vzeroupper` is 3, so the plain 5-byte jump
left most hot sites trapping (measured: 138 of 314 sites patched, 1.3 million
repeat traps in a short run). The fix: write only the instruction's own bytes
(`E9` plus 2 or 3 displacement bytes) and place the stub so that the remaining
displacement bytes *equal the bytes already in memory after the instruction*.
The next instruction is untouched and remains a valid jump target. This pins
the stub to a 16 MB window (4-byte instruction) or a 64 KB window (3-byte),
which the module maps on demand.

Two consequences:

- The borrowed bytes must never change afterwards. Runs are therefore patched
  back to front (the successor reaches its final form first), and before any
  site is patched the module checks, from memory, whether a short patch just
  before it borrows its first bytes. Reading this from memory rather than
  remembering it keeps it correct across `fork()`.
- The window is usually below the instruction (the next byte is typically
  `C5`, `C4` or, once patched, `E9` — all negative displacements). Non-PIE
  executables at low addresses have no room there. Fixing that needs real
  traces (O3) so the jump can live in any earlier 5-byte instruction.

**Regions (O3/O4), `core/region.c`.** Instead of a linear trace the builder
collects a small control-flow region: from the trapping address it decodes
forward, queues the targets of direct branches (within 4 KB), and lays the
blocks out one after another — at most 96 instructions. Branches whose target
is in the region are linked inside the cache; all others go to an exit stub
that jumps to the original address. Integer instructions are only carried
along if `core/intdec.c` recognises them exactly (a whitelist, checked against
Capstone); anything else ends the block there. `call`, `ret` and indirect jumps
always end a block, so return addresses stay the original ones.

The trapping instruction gets an entry stub and, if possible, a patch, as
before. The region's other AVX instructions run in it whenever it is entered
there, so their entries are only for being entered directly, from outside it;
in `fakeavx-prof` none of 9,615 such instructions ever was, in Claude Code one
of 73. They first got entries all the same, which was three quarters of the
writes to memory of a first execution (26,316 pokes for `fakeavx-prof`,
6,020 without them). Now they are lazy (module parameter `lazy`): one entered
directly traps then and gets a region of its own, and its file's warm-up list
records it. Entries are still made up front for the warm-up list's sites,
while it is being translated, and for what a short instruction with an entry
needs after it: the next instruction's final bytes, which its jump's
displacement takes, or that instruction's record, to evict it
(`tests/evict_test` caught the latter: a lazy successor cannot be evicted,
nor its jump given back). Several regions may cover the same instruction;
the first one with an entry for it wins. Launching a program with 4,096 AVX
functions (KVM guest): 76-82 ms to 52 ms cold, 46 ms to 24 ms warmed up.

**Borrowed registers (O5).** If the region has a backward edge, XMM registers
that none of its instructions name are borrowed: two as scratch (so
translations need no spill/restore pair inside the loop), the rest to hold
upper halves, most-used first. Entry stubs save the borrowed registers to the
state block and load the upper halves; exit stubs write them back. Inside,
the translator is told through `struct fa_regmap` and operates on the
registers directly. Helper calls write the affected upper halves back to
memory around the call. Regions without a loop borrow nothing, since the
entry/exit cost would not be recovered.

**Patching integer instructions.** When an AVX instruction cannot be patched
(a short instruction with no usable stub window — the non-PIE case), the first
integer instruction of at least 5 bytes earlier in the same block is patched
to enter the region instead, using the same three-step protocol with `C4` as
the temporary trapping byte.

**CPUID (§9).** Implemented with uprobes: confirmed on 6.18.39 that a uprobe
handler runs in sleepable context and that changing `regs->ip` makes the
kernel skip the probed instruction. Sites are found by the module itself: the
#UD slow path notes which file the instruction belongs to and, once per file,
finds the `cpuid` instructions in its executable ELF segments (`core/scan.c`,
with `core/lendec.c`, a length-only decoder; the kernel's `insn_decode()` is
not exported). The answer is what a linear sweep from the segment start
finds, as objdump does, but the module does not decode everything: it looks
for the bytes `0f a2` (208 places in Claude Code's 113 MB of code, 153 of
them real), and redoes the sweep only from 4 KB before each, or from where
the previous one ended. x86 code resynchronizes within a few instructions;
`tests/scan_check.c` compares both on whole files (3,781 files of a Linux
system: identical, even with a 64-byte window), and the module's list for
Claude Code equals objdump's. In a KVM guest that took Claude Code's scan
from 417 to 31 ms. A run of 15 or more prefixes (data in the code) counts as
one invalid byte, as in objdump; the full walk used to stop there, skipping
the rest of the segment (7 sites in an NVIDIA library). `/proc/fakeavx/sites` exports the state in
the same line format the `cpuid_site` parameter accepts, which is all the
persistence there is: a systemd unit saves it and writes it back at boot.
AVX is reported only to files seen executing VEX-encoded instructions, and
not when that process was started with `FAKEAVX=avx2`: there AVX was its
answer, not its requirement, and a mark would make every later run's JIT
(JavaScriptCore in Bun and Claude Code) write AVX code into memory that is
never patched, so that it traps on every execution.

**Short-patch windows and the heap (found with fakeavx-prof on the T61).**
A 3-4 byte instruction's stub must sit in a window fixed by the bytes after
it; for a following byte 0x00-0x7f (REX 0x48, prefix 0x66, ...) that is up to
2 GB above the program. The kernel randomizes the heap start up to 1 GB above
the program (`arch_randomize_brk`), and code-cache placement kept 1 GB clear
above the heap, so whether such an instruction was patched or trapped on
every execution (~1 us each) depended on ASLR: in QEMU, 6 of 10 runs of a
test loop trapped, exactly those with the heap more than ~600 MB above the
program. Windows now keep only 16 MB clear (`FA_HEAP_GAP_WINDOW`); code-cache
regions, which can choose their place, keep 1 GB. A heap that later grows
into a window makes brk() fail and malloc fall back to mmap().
`stat_short_refused` counts windows that still cannot be had.

**Legacy SSE4.1 inside regions.** On a host with SSE4.1, a legacy-encoded
SSE4.1 instruction inside a region is copied as is (`do_native`, re-encoded
only to fix an unreachable RIP-relative operand) and its xmm registers are
accounted for exactly (plus xmm0 for the blendv forms), instead of going
through the C helper and disabling register borrowing for the whole region.
On SSSE3-only hosts, and for SSE4.2, the helper remains.

**Legacy SSE inside regions.** Code like Bun's is mostly legacy SSE (96% of
its vector instructions), and any such instruction used to end a region, so
a loop mixing it with AVX never ran entirely in the code cache: every AVX
instruction entered and left on its own. `core/ssedec.c` accepts legacy
SSE/SSE2/SSE3/SSSE3/MMX instructions and prefetches that every Core 2 has,
only in encodings that are valid as written (so nothing new can fault in the
cache), and never with lock, %gs, addr32 or ambiguous prefixes. Regions copy
them like integer instructions (`FA_R_PLAIN`, rip-relative operands fixed
up) and never borrow the xmm registers they name; none of them uses an xmm
register implicitly. `tests/ssedec_check.py` checks lengths, rip targets,
the instruction class and Capstone's view of every register read or written.

**Helper calls replaced.** A helper call saves and restores all general and
xmm registers, the flags and MXCSR, and decodes the instruction again in C:
200-620 cycles on the T61. `vpcmpgtq` (SSE2: the sign of
`(b & ~a) | (~(a ^ b) & (b - a))`, exact under overflow), `vptest ymm`,
`vtestps/pd` (both lanes and both flags folded into one register, then one
`ptest`), and the variable shifts (each count zero-extended with `pmovzxdq`,
the lane shifted, the element kept with `pblendw`; out-of-range counts give
0 or the sign exactly as AVX2 does) are now inline SSE. They need three
scratch registers; `fa_scratch_needed()` tells the region builder, which
reserves them before borrowing anything else. `crc32` goes to a table-driven
routine in the blob (flags preserved with pushfq/popfq) instead of the bitwise
C code. Gathers, masked moves, cross-lane permutes and `pcmpXstrX` still use
the C helper.

**Unpatched instructions.** Every instruction meant to be patched that is
not (no stub window, a short patch before it borrowing its bytes, bytes that
changed, ...) is reported with its program, file and offset, bytes and
reason, in dmesg and in `/proc/fakeavx/unpatched`, and counted in
`stat_unpatched`.

**Diverting ahead of an unpatchable instruction.** The T61 report for Claude
Code 2.1.326 showed ten `popcnt reg, reg` (4 bytes) left trapping. Claude Code
is a non-PIE executable at 0x200000; the byte after each `popcnt` put its stub
window either ~2 GB lower, below address 0 (`cmp`, `mov`: 0x83, 0x89), or
16 MB higher, inside its own code (`add`: 0x01). No placement can fix these.
What can: patching the instruction before, when it is 5 bytes or longer and
falls through to the trapping one (core/divert.c, fa_divert()). Only that
instruction is overwritten, so jumps to anything after it still find the
original bytes. The difficulty is knowing where that instruction starts.
Unwind tables would give function starts, but Bun's Zig code has none (3,224
FDEs covering 2.1 of 113 MB). So decoding starts at the int3-padded 16-byte
boundaries LLVM leaves between functions; the nearest must decode exactly to
the trapping instruction, and the next two must agree on the candidate.
objdump's linear disassembly of the whole `.text` served as the reference: 0
wrong of 23,670 with three starts, 2 wrong with one, 485 wrong when any
16-byte boundary counts as a function start. The decoding uses the file's
bytes, since memory holds earlier patches that change instruction lengths,
and memory must match the file before anything is written. It runs only for
reported instructions that keep trapping (16 times), and each trap of those
is counted, so `/proc/fakeavx/unpatched` shows which ones cost anything.

GCC's code has no int3 between functions: the assembler fills the gap with its
canonical nops (`90`, `66 90`, `0f 1f 00` ... `66 66 2e 0f 1f 84 00 00 00 00
00`). Found with `bench/fakeavx-bench.ts` under Bun on the T61: Bun's
reservations take the stub windows around the kernels' library, and none of
its 166 short AVX instructions could be diverted ("no function start"), so
each `vzeroupper` at a function's end trapped on every call. A 16-byte
boundary now also counts as a function start when a run of those nops ends
exactly there and includes a `0f 1f` one: a lone `90` is too often the last
byte of a displacement (-0x70). Checked against objdump the same way: 528,634
answers over every binary of an Arch system that has short AVX instructions
(173 of 4,823 ELF files in /usr/bin and /usr/lib, plus Claude Code), none
wrong. The first run of that check found 4 wrong answers in libcrypto, all
from AMD XOP instructions (`8f e8 ...`, OpenSSL's SHA code), which the length
decoder took for `pop`; it now knows XOP's three maps, and the cpuid scan of
libcrypto still matches objdump. Those diverted kernels stop trapping after 16
calls (a test harness with the address space around the library blocked as in
Bun: 11 kernels trapping on every call before, 4 after). What remains are AVX
instructions nothing falls into: a `vzeroupper; ret` reached only by a jump
from a region that ran out of room before reaching it, or an instruction right
after a `call`.

**Retargeting region exits.** The first of those is reached from translated
code: a region leaves for code it does not contain through a `jmp` to the
guest address, and `u8_count_byte`'s fourteen `jae` to its tail, beyond the
96 instructions a region takes in, all became such exits. Their target is
`mov %rcx,%rax; vzeroupper; ret`; the `vzeroupper` cannot be patched, and
diverting at the instruction before it only helps the path that falls through.
So a region now remembers its exits that lead to an AVX instruction, directly
or over up to four integer instructions (kmod/main.c, fa_exits_aim()). Once
that instruction has trapped 16 times without a patch, those exits are
rewritten to jump to a translation of their target instead (fa_retarget()):
the instruction's own stub, or for integer code before it a region built
from there, as fa_divert() builds one but without a patch, since that code
is entered only through the exits. The exit's `jmp` is in the code cache and
other threads may be running through it, so it is rewritten the way guest
sites are patched: first byte `c4`, then the displacement, then `e9`, with a
serializing IPI between the steps and a record for the exit's address that
sends a thread trapping on the half-written jump to the same place. Regions
built later aim such exits there from the start, if that translation exists
yet, and the next trap does the rest. The translation is then entered
without the byte check that a trap makes, as a region runs its copies
unchecked, so this is limited to read-only file-backed text in the same
mapping as the region. In the harness (rebuilt, with the address space on both
sides of the library blocked), kernels trapping on every call went from 4 to
1, with 4 exits retargeted. The one left, `f32_matmul64`, is the instruction
after a `call`, which only a `ret` leads to. Fixing that would mean returning
into the code cache, which unwinders and exceptions would see.

**Policy.** Every process is handled by default (`policy=1`); `FAKEAVX=0` in
the environment opts a program out.

**SSSE3-only hosts.** The helper blob is built without SSE4.1 and contains C
implementations of the SSE4.1 operations. They serve two purposes: the legacy
encodings (which raise #UD on Merom) and, when the host lacks SSE4.1, the
VEX-encoded forms whose templates would have used an SSE4.1 instruction. One
detail found by differential testing: `dpps` sums its products with a
different operand order for each result element, visible only in which NaN
payload survives.

**SSE4.2.** Added because real "no AVX" builds (Bun's baseline build) target
Nehalem. The legacy-encoded `pcmpgtq`, `crc32` and `pcmpXstrX` all raise #UD
on Penryn, so they fit the existing mechanism; they are implemented in the
helper blob.

**Precision of faults.** Stubs are resume-correct but not precise: a faulting
memory operand may leave a destination register or the first half of a 256-bit
store already written.

**MXCSR in the helper.** To cut the helper call's fixed cost, `helper_entry`
no longer saves and restores MXCSR around the C code; `fp_cmp` and
`fp_sse41` (helper.c) do it themselves, around the only code that computes
in floating point. That holds only as long as the compiler puts no
floating-point instruction anywhere else, which nothing in C enforces (GCC
vectorizes `do_cmp` into `cmpltps`, for instance). `helpers/check_fp.sh`
runs on every blob build: floating-point instructions may appear only in
`do_cmp`, `do_sse41`, `round_f` and `round_d`, and those may only be called
from the functions that save MXCSR. Removing `do_cmp` from the allowed list,
or `do_sse41` from the callers, fails the build.

**Undoing an eviction.** An evicted instruction that is entered directly
traps. For an integer instruction that is a new cost, so after 16 such
entries the eviction is undone. The same applies to an AVX instruction whose
first byte was `e9`: it had a jump of its own, which the eviction overwrote,
and undoing gives it back. An AVX instruction without one trapped on direct
entry before the eviction as well; undoing it would only make the short
instruction trap too, so it stays evicted. The undo is tried once; if memory
is no longer as the eviction left it, the instruction stays evicted and its
traps stay on the fast path. `tests/evict_test` covers the case: 2000 direct
entries trap 16 times, then the restored jump takes 2000 more without a
trap (the previous module: 2000 and 2000).

**Shorter inline sequences.** Reworked with the same results bit for bit
(differential test against AVX2, `tests/helper_oracle.sh` against the
previous build, a planted bug in each caught):
- `vptest`/`vtestps`/`vtestpd`: c = src2 ^ (src1 & src2) instead of
  (src1 | src2) ^ src1 (one copy less), `pandn` where src2 is a register,
  and the fold into one ptest operand is a single `packssdw` (signed
  saturation keeps each dword's zero or non-zero) instead of
  `punpcklqdq`/`punpckhqdq`/`por`; the "low qword set" mask is a blob
  constant. 20 -> 13 instructions (ymm, in a loop).
- Variable shifts: each count is fetched by itself, `movd`/`movq` from
  memory or the upper half's slot, `pmovzxdq`, `psrlq $32` or `pshufd` from a
  register, instead of copy + `psrldq` + `pmovzxdq`; a qword count already in
  place is used as the operand. `vpsllvd` 46 -> 38, `vpsrlvq` 18 -> 14.
- `vpermd`/`vpermps`: the control bytes get 0x70 added, which moves index
  bit 2 into bit 7, where `pshufb` writes zero; the second shuffle uses the
  control + 0x80. The two shuffles are then just ORed: no select mask, no
  blend. 33 -> 25 (SSSE3 only, so also on Merom).
- `vpcmpgtq`: b is used where it is unless it comes from guest memory, 24 -> 22
  (and one scratch register fewer to save when translated alone).
- `vpbroadcastb`/`w`: one `pshufb` against a zero or 0,1 constant instead of
  `punpcklbw` + `pshuflw` + `punpcklqdq`, 5 -> 3.
The blob constants are placed with `.org` at their fakeavx.h offsets, so a
mismatch fails the build. Not changed: `vpmovmskb ymm` (its six `lea` could be
`xchg %ch,%cl` + `bswap`, but the byte-register write stalls on Core 2) and
`vzeroupper` (16 stores of the upper halves, already minimal).

**popcnt and legacy pcmpgtq inline.** These are the emulated instructions
Bun and Claude Code contain most often (1,661 / 2,338 `popcnt` sites, 436 /
533 `pcmpgtq`; SSE4.1 runs natively on Penryn), so their cost was cut with
results unchanged:
- `popcnt` no longer calls a blob routine: the stub computes the count
  itself (the SWAR bit count, with its four masks as blob memory operands
  instead of `movabs` loads, in rax and one scratch register), then the
  flags. popcnt sets ZF for a zero source and clears CF OF SF AF PF; no
  arithmetic result gives that (a zero result sets PF), so they still come
  from `sahf`, but from a shorter route: `lea -1(%rax)` is all ones only for a
  zero count, `and 0x4000` leaves ZF's bit for ah, `or` puts it there and
  clears OF, `sahf`, and `movzbl %al` drops it again without touching the
  flags. 36 instructions executed (stub, call, routine with push/pop) -> 23.
- Legacy `pcmpgtq` went through the C helper; now it uses the SSE2 sequence
  of `vpcmpgtq` for one lane, writing the destination directly once `a` is
  no longer needed: 9 instructions. A memory operand is read once with
  `movaps`, so a misaligned one still faults like the real instruction.

**Warm-up instead of a translation cache.** A cache of translated code that
survives reboots was considered and rejected: translations hold absolute
addresses, depend on where the heap and the code cache landed, and above
all, a file of machine code that the module loads into processes would let
whoever can write it run code in every handled program. Timing counters in
the slow path (`stat_ns_*`) showed where first executions spend their time
instead (QEMU, end-to-end test): 43% in the IPIs that serialize every CPU
between patch steps (about 30 per first trap, one region patches many
entries), 15% building translations, 8% writing memory. So:
- IPIs are skipped while the process has one user of its address space
  (`mm_users == 1`): its patches go to private copies of its pages and to its
  own code cache, no other CPU runs its code, and its CPU returns to it with
  iret, which serializes.
- Each translated first trap is remembered per file (offset, plus the file's
  inode, change time and size), saved and restored with the cpuid sites by
  `tools/fakeavx-cpuid`. A process's first trap in a file translates all of
  its known sites (`fa_warm_up()`), usually before it starts threads, so with
  no IPIs and no further first traps. Each offset must still decode as an
  instruction fakeavx translates, and the identity must match exactly: a
  changed file, or a forged entry, cannot get an offset patched mid-instruction.
Found while testing it: a trap whose instruction the warm-up had just patched
returned to the new jump without setting up the thread's state block (the
stubs use %gs), and the existing "patched in the meantime" exit had the same
gap; both now set it up. A stale record found after warm-up is never reused
(tests/guest/jit_test caught that).
