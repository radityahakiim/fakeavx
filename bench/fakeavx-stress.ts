#!/usr/bin/env bun
/*
 * fakeavx stress test, run with Bun: the translation in long use.
 *
 *   bun bench/fakeavx-stress.ts [-v|-vv] [--duration 10m] [--seed N] [--threads N]
 *        [--copies N] [--round 15s] [--interval 10s] [--max-n N] [--only k1,k2]
 *        [--no-churn] [--no-jit] [--no-spawn] [--no-builtins] [--no-guard]
 *        [--keep-going] [--log FILE] [--json FILE] [--build-only]   (-vvv: every call)
 *
 * The kernels of bench/kernels.c (built for core2, sse42 and three AVX2
 * layouts) are called with random sizes, alignments and parameters for the
 * whole duration, and every call's result is compared bit for bit with the
 * core2 build on the same input. The run is a sequence of rounds:
 *
 *   steady   main thread only, on libraries that stay loaded: traps are
 *            counted per call, so code that keeps trapping after its warm-up
 *            shows up per kernel (a patch or retarget lost, or never made)
 *   threads  worker threads call the same code concurrently: first traps and
 *            patching while other threads execute it (fa_sync, IPIs)
 *   churn    copies of the libraries are loaded and unloaded (dlclose unmaps
 *            them, the next one often lands at the same address, with other
 *            code there) and the files rewritten between loads, in place or
 *            replaced: stale translations, file identity, warm-up lists
 *   jit      AVX2 and POPCNT code written into anonymous memory, rewritten
 *            in place (RWX) or through mprotect (W^X), remapped: code that is
 *            translated one instruction at a time and must never run stale
 *   spawn    short child processes (new mm, warm-up from the site list) and,
 *            with the module loaded, Bun's built-ins with FAKEAVX=sse4 and
 *            FAKEAVX=avx2 compared (its AVX2 library paths and JIT)
 *
 * Inputs are placed at random element-aligned offsets, or flush against a
 * PROT_NONE page (an over-read or over-write by a translation faults), and
 * the bytes around each output are compared too (stray writes).
 *
 * The stress runs in a child process; this process supervises it, so a
 * SIGILL or SIGSEGV is reported with the call each thread was in, the new
 * dmesg lines and /proc/fakeavx/unpatched entries. --keep-going restarts it.
 *
 * Output: -v prints a status line every --interval (calls, module counters
 * as deltas, loads and rewrites), each round, child process, new
 * /proc/fakeavx/unpatched entry and dmesg line; -vv also each library load,
 * unload, file rewrite and JIT remap; -vvv every call and JIT rewrite.
 * --log FILE gets every raw event line whatever the verbosity (calls only
 * with -vvv: the last calls of each thread are in a crash report anyway).
 *
 * Needs gcc to build the kernels (bench/build/), or a build made before:
 * --build-only on the host, then copy bench/ into the VM (tests/qemu/run-app.sh
 * EXTRA=bench). On a CPU with AVX2 and no module it runs natively, which
 * checks the test itself.
 */
import { CFunction, dlopen, FFIType, toArrayBuffer } from "bun:ffi";
import { isMainThread, parentPort, Worker, workerData } from "node:worker_threads";
import * as fs from "node:fs";
import { release } from "node:os";
import { join } from "node:path";

// ------------------------------------------------------------------ options

const argv = process.argv.slice(2);
const has = (f: string) => argv.includes(f);
const val = (f: string, d?: string) => { const i = argv.indexOf(f); return i >= 0 && i + 1 < argv.length ? argv[i + 1] : d; };
function seconds(s: string): number {
  const m = /^(\d+(?:\.\d+)?)(ms|s|m|h)?$/.exec(s.trim());
  if (!m) throw new Error(`bad duration "${s}" (examples: 90s, 10m, 2h)`);
  return Number(m[1]) * ({ ms: 0.001, s: 1, m: 60, h: 3600 } as any)[m[2] ?? "s"];
}
const verbose = argv.reduce((v, a) => v + (a === "-v" || a === "--verbose" ? 1 : a === "-vv" ? 2 : a === "-vvv" ? 3 : 0), 0);
const opt = {
  duration: seconds(val("--duration", "10m")!),
  seed: Number(val("--seed", String((Date.now() ^ (process.pid << 12)) & 0x7fffffff))),
  threads: Number(val("--threads", "2")),
  copies: Number(val("--copies", "3")),
  round: seconds(val("--round", "15s")!),
  interval: seconds(val("--interval", "10s")!),
  maxN: Number(val("--max-n", "65536")),
  only: val("--only")?.split(","),
  churn: !has("--no-churn"),
  jit: !has("--no-jit"),
  spawn: !has("--no-spawn"),
  builtins: !has("--no-builtins"),
  guard: !has("--no-guard"),
  keepGoing: has("--keep-going"),
  log: val("--log"),
  json: val("--json"),
  burst: has("--burst") ? Number(val("--burst")) : 0,
};

// ------------------------------------------------------------- shared stuff

const here = import.meta.dir;
const SRC = join(here, "kernels.c");
const BUILD = join(here, "build");
const COPIES = join(BUILD, "stress");
const MOD = "/sys/module/fakeavx/parameters";
const moduleLoaded = fs.existsSync(MOD);

/* core2 is the reference; the names shared with fakeavx-bench.ts use the same flags */
const AVX2 = ["-march=core2", "-mavx2", "-msse4.2", "-mpopcnt"];
const VARIANTS: Record<string, string[]> = {
  core2: ["-O3", "-march=core2"],
  sse42: ["-O3", "-march=core2", "-msse4.2", "-mpopcnt"],
  avx2: ["-O3", ...AVX2],
  avx2o2: ["-O2", ...AVX2],                     // other code at the same offsets
  avx2u: ["-O3", "-funroll-loops", ...AVX2],    // long loop bodies: big regions
};
const NO_EXT = ["-mno-fma", "-mno-f16c", "-mno-bmi", "-mno-bmi2", "-mno-lzcnt", "-mno-avx512f"];
const HOT = ["sse42", "avx2", "avx2u"];            // stay loaded; shared with the workers
const CHURN = ["sse42", "avx2", "avx2o2", "avx2u"]; // loaded and unloaded as copies
const soPath = (v: string) => join(BUILD, `kernels_${v}.so`);
const copyPath = (v: string, i: number) => join(COPIES, `${v}-${i}.so`);

const KSIG = { args: [FFIType.ptr, FFIType.ptr, FFIType.ptr, FFIType.u64, FFIType.u64], returns: FFIType.u64 };
const KERNELS = [
  "f32_saxpy", "f64_muladd", "f32_sqrt_div", "f32_select", "f32_matmul64",
  "i32_muladd", "i16_dot", "u8_absdiff_sum", "i32_varshift", "i64_cmpgt_count",
  "u8_count_byte", "u8_pshufb_popcnt", "u64_popcount", "crc32c", "sse42_strset_count",
  "i32_gather_sum", "f64_gather_sum", "i32_maskload_sum", "i32_permute", "u8_first_high",
].filter((k) => !opt.only || opt.only.some((o) => k.includes(o)));
if (!KERNELS.length) throw new Error(`--only ${opt.only}: no such kernel`);
const loadKernels = (path: string, ks = KERNELS) => dlopen(path, Object.fromEntries(ks.map((k: string) => [k, KSIG])) as any);

/* one line on fd 1, written at once: it must survive a SIGILL right after */
const out = (s: string) => { try { fs.writeSync(1, s + "\n"); } catch {} };

/* sfc32: fast, seedable */
function rng(seed: number) {
  let a = 0x9e3779b9, b = 0x243f6a88, c = seed | 0, d = 1;
  const u32 = () => {
    const t = (((a + b) | 0) + d) | 0;
    d = (d + 1) | 0; a = b ^ (b >>> 9); b = (c + (c << 3)) | 0; c = (c << 21) | (c >>> 11); c = (c + t) | 0;
    return t >>> 0;
  };
  for (let i = 0; i < 16; i++) u32();
  return {
    u32,
    int: (n: number) => (n <= 0 ? 0 : u32() % n),
    chance: (p: number) => u32() < p * 4294967296,
    pick: <T,>(a: readonly T[]) => a[u32() % a.length],
  };
}
type Rng = ReturnType<typeof rng>;

// ------------------------------------------------- memory: libc through ffi

const libc = dlopen("libc.so.6", {
  mmap: { args: [FFIType.ptr, FFIType.u64, FFIType.i32, FFIType.i32, FFIType.i32, FFIType.i64], returns: FFIType.u64 },
  mprotect: { args: [FFIType.ptr, FFIType.u64, FFIType.i32], returns: FFIType.i32 },
  munmap: { args: [FFIType.ptr, FFIType.u64], returns: FFIType.i32 },
}).symbols as any;
const PROT_R = 1, PROT_W = 2, PROT_X = 4, MAP_PRIVATE = 2, MAP_ANON = 0x20;
function mmap(len: number, prot: number): number {
  const p = BigInt(libc.mmap(null, len, prot, MAP_PRIVATE | MAP_ANON, -1, 0));
  return p >= 1n << 63n ? 0 : Number(p); // MAP_FAILED, even if it came back as an inexact number
}

/* 1 MB, then a PROT_NONE page: an input placed flush against it faults on any over-read */
const ARENA = 1 << 20;
function arena() {
  const addr = mmap(ARENA + 4096, PROT_R | PROT_W);
  if (!addr || libc.mprotect(addr + ARENA, 4096, 0) !== 0) throw new Error("mmap/mprotect failed");
  return { addr, view: new Uint8Array(toArrayBuffer(addr, 0, ARENA)) };
}
type Arena = ReturnType<typeof arena>;

// ------------------------------------------------------------- the kernels

const MAXB = 1 << 19; // bytes per array at most
type Inp = { a: Uint8Array; b: Uint8Array; c: Uint8Array; esz: number[]; n: number; p: number; out?: 1 | 2 };
type Ctx = ReturnType<typeof makeCtx>;
const Z = new Uint8Array(32);

function makeCtx(seed: number, tid: string) {
  const r = rng(seed);
  const bytes = new Uint8Array(1 << 21);
  { const u = new Uint32Array(bytes.buffer); for (let i = 0; i < u.length; i++) u[i] = r.u32(); }
  // floats in a range where every build rounds the same (no NaN, Inf, denormals)
  const f32 = new Float32Array(1 << 18), f64 = new Float64Array(1 << 17);
  for (let i = 0; i < f32.length; i++) f32[i] = (r.u32() / 4294967296 - 0.5) * 64;
  for (let i = 0; i < f64.length; i++) f64[i] = (r.u32() / 4294967296 - 0.5) * 64 + r.u32() / 2 ** 52;
  const f32b = new Uint8Array(f32.buffer), f64b = new Uint8Array(f64.buffer);
  const take = (pool: Uint8Array, len: number, al: number) => {
    const off = Math.floor(r.int(pool.length - len + 1) / al) * al;
    return pool.subarray(off, off + len);
  };
  return {
    r, tid, seq: 0,
    bytes: (len: number) => take(bytes, len, 8),
    f32: (n: number) => take(f32b, 4 * n, 4),
    f64: (n: number) => take(f64b, 8 * n, 8),
    ref: [arena(), arena(), arena()],
    test: [arena(), arena(), arena()],
  };
}

const map = (a: Uint8Array, f: (x: number) => number) => { const c = a.slice(); for (let i = 0; i < c.length; i++) c[i] = f(c[i]); return c; };
const fabs = (a: Uint8Array) => { const c = a.slice(); for (let i = 3; i < c.length; i += 4) c[i] &= 0x7f; return c; };
const idx = (T: Ctx, n: number) => { const u = new Uint32Array(T.bytes(4 * n).slice().buffer); for (let i = 0; i < n; i++) u[i] &= 4095; return new Uint8Array(u.buffer); };

/* bytes per element of the widest array, and the inputs for n elements */
const SPECS: Record<string, { bpe: number; gen: (T: Ctx, n: number) => Inp }> = {
  f32_saxpy: { bpe: 4, gen: (T, n) => ({ a: T.f32(n), b: T.f32(n), c: Z, esz: [4, 4, 1], n, p: T.r.int(64), out: 1 }) },
  f64_muladd: { bpe: 8, gen: (T, n) => ({ a: T.f64(n), b: T.f64(n), c: T.f64(n), esz: [8, 8, 8], n, p: 0, out: 2 }) },
  f32_sqrt_div: { bpe: 4, gen: (T, n) => ({ a: T.f32(n), b: fabs(T.f32(n)), c: new Uint8Array(4 * n), esz: [4, 4, 4], n, p: 0, out: 2 }) },
  f32_select: { bpe: 4, gen: (T, n) => ({ a: T.f32(n), b: T.f32(n), c: new Uint8Array(4 * n), esz: [4, 4, 4], n, p: 0, out: 2 }) },
  f32_matmul64: { bpe: 0, gen: (T) => ({ a: T.f32(4096), b: T.f32(4096), c: new Uint8Array(16384), esz: [4, 4, 4],
    n: T.r.chance(0.2) ? 2 : 1, p: 0, out: 2 }) },
  i32_muladd: { bpe: 4, gen: (T, n) => ({ a: T.bytes(4 * n), b: T.bytes(4 * n), c: T.bytes(4 * n), esz: [4, 4, 4], n, p: 0, out: 2 }) },
  i16_dot: { bpe: 2, gen: (T, n) => ({ a: T.bytes(2 * n), b: T.bytes(2 * n), c: Z, esz: [2, 2, 1], n, p: 0 }) },
  u8_absdiff_sum: { bpe: 1, gen: (T, n) => ({ a: T.bytes(n), b: T.bytes(n), c: Z, esz: [1, 1, 1], n, p: 0 }) },
  i32_varshift: { bpe: 4, gen: (T, n) => ({ a: T.bytes(4 * n), b: T.bytes(4 * n), c: new Uint8Array(4 * n), esz: [4, 4, 4], n, p: 0, out: 2 }) },
  i64_cmpgt_count: { bpe: 8, gen: (T, n) => ({ a: T.bytes(8 * n), b: T.bytes(8 * n), c: Z, esz: [8, 8, 1], n, p: 0 }) },
  u8_count_byte: { bpe: 1, gen: (T, n) => {
    const m = T.r.pick([0xff, 0x3f, 0x07]);
    return { a: map(T.bytes(n), (x) => x & m), b: Z, c: Z, esz: [1, 1, 1], n, p: T.r.int(m + 1) };
  } },
  u8_pshufb_popcnt: { bpe: 1, gen: (T, n) => ({ a: T.bytes(n), b: Z, c: Z, esz: [1, 1, 1], n, p: 0 }) },
  u64_popcount: { bpe: 8, gen: (T, n) => ({ a: T.bytes(8 * n), b: Z, c: Z, esz: [8, 1, 1], n, p: 0 }) },
  crc32c: { bpe: 1, gen: (T, n) => ({ a: T.bytes(n), b: Z, c: Z, esz: [1, 1, 1], n, p: 0 }) },
  sse42_strset_count: { bpe: 1, gen: (T, n) => {
    const set = map(T.bytes(16), (x) => 32 + (x % 95));
    if (T.r.chance(0.3)) set[1 + T.r.int(15)] = 0; // implicit length shorter than 16
    return { a: map(T.bytes(n), (x) => 32 + (x % 95)), b: set, c: Z, esz: [1, 1, 1], n, p: 0 };
  } },
  i32_gather_sum: { bpe: 4, gen: (T, n) => ({ a: T.bytes(16384), b: idx(T, n), c: Z, esz: [4, 4, 1], n, p: 0 }) },
  f64_gather_sum: { bpe: 4, gen: (T, n) => ({ a: T.bytes(32768), b: idx(T, n), c: Z, esz: [8, 4, 1], n, p: 0 }) },
  i32_maskload_sum: { bpe: 4, gen: (T, n) => ({ a: T.bytes(4 * n), b: Z, c: Z, esz: [4, 1, 1], n, p: T.r.int(1 << 30) }) },
  i32_permute: { bpe: 4, gen: (T, n) => ({ a: T.bytes(4 * n), b: Z, c: new Uint8Array(4 * n), esz: [4, 1, 4], n, p: T.r.u32(), out: 2 }) },
  u8_first_high: { bpe: 1, gen: (T, n) => {
    const thr = T.r.pick([0, 1, 4, 32]);
    return { a: map(T.bytes(n), (x) => (x & 0x7f) | (x < thr ? 0x80 : 0)), b: Z, c: Z, esz: [1, 1, 1], n, p: 0 };
  } },
};

/* sizes: tails (0-40), small, multiples of the vector widths +-1, anything */
function pickN(r: Rng, bpe: number) {
  const max = Math.min(opt.maxN, Math.floor(MAXB / Math.max(bpe, 1)));
  const k = r.int(100);
  const n = k < 25 ? r.int(41) : k < 50 ? r.int(1025)
    : k < 75 ? r.pick([8, 16, 32, 64, 128]) * (1 + r.int(64)) + r.int(3) - 1 : r.int(max + 1);
  return Math.max(0, Math.min(n, max));
}

// ------------------------------------------------------------ trap counters

/* stat_slow + stat_fast, read with pread on descriptors kept open */
const trapFds = moduleLoaded ? ["slow", "fast"].map((s) => fs.openSync(`${MOD}/stat_${s}`, "r")) : [];
const trapBuf = Buffer.alloc(32);
function trapsNow(): number {
  let t = 0;
  for (const fd of trapFds) { const n = fs.readSync(fd, trapBuf, 0, 32, 0); t += parseInt(trapBuf.toString("latin1", 0, n)); }
  return t;
}

// ------------------------------------------------------------------- calls

type Inst = { id: string; variant: string; lib: any; path: string };
let refLib: any;

/*
 * One call: the same input into the reference arenas and the test arenas,
 * core2 on the first, the instance under test on the second. Returns false
 * on a mismatch (after an "F" line with everything needed to repeat it).
 */
function call(T: Ctx, inst: Inst, k: string, trapMode: "exact" | "approx" | "none"): boolean {
  const spec = SPECS[k];
  const inp = spec.gen(T, pickN(T.r, spec.bpe));
  const arrs = [inp.a, inp.b, inp.c];
  const offs = arrs.map((a, i) => (opt.guard && T.r.chance(0.35) ? ARENA - a.length : inp.esz[i] * T.r.int(16)));
  for (let i = 0; i < 3; i++) { T.ref[i].view.set(arrs[i], offs[i]); T.test[i].view.set(arrs[i], offs[i]); }
  const lay = offs.map((o, i) => "abc"[i] + (o === ARENA - arrs[i].length ? "@g" : "@+" + o)).join(" ");
  const seq = ++T.seq;
  out(`o ${T.tid} ${seq} ${inst.id} ${k} n=${inp.n} p=${inp.p} ${lay}`);
  const want = BigInt(refLib.symbols[k](T.ref[0].addr + offs[0], T.ref[1].addr + offs[1], T.ref[2].addr + offs[2], inp.n, inp.p));
  const t0 = trapMode === "none" ? 0 : trapsNow();
  const ns0 = Bun.nanoseconds();
  const got = BigInt(inst.lib.symbols[k](T.test[0].addr + offs[0], T.test[1].addr + offs[1], T.test[2].addr + offs[2], inp.n, inp.p));
  const us = (Bun.nanoseconds() - ns0) / 1e3;
  const traps = trapMode === "none" ? "-" : (trapMode === "approx" ? "~" : "") + (trapsNow() - t0);
  let bad = got !== want ? `returned 0x${got.toString(16)}, core2 0x${want.toString(16)}` : "";
  // the output, and 256 bytes around every array (both arenas have seen the same writes)
  for (let i = 0; i < 3 && !bad; i++) {
    const lo = Math.max(0, offs[i] - 256), hi = Math.min(ARENA, offs[i] + arrs[i].length + 256);
    const x = T.test[i].view.subarray(lo, hi), y = T.ref[i].view.subarray(lo, hi);
    if (Buffer.compare(x, y) === 0) continue;
    let d = 0;
    while (x[d] === y[d]) d++;
    const at = lo + d - offs[i], e = inp.esz[i];
    const hex = (v: Uint8Array, o: number) => Buffer.from(v.subarray(o, o + 16)).toString("hex");
    bad = at < 0 || at >= arrs[i].length
      ? `${"abc"[i]}: byte ${at < 0 ? at : "+" + (at - arrs[i].length) + " after the end"} written (${hex(x, d)} vs ${hex(y, d)})`
      : `${"abc"[i]}[${Math.floor(at / e)}] (byte ${at}) differs: ${hex(x, d - (at % e))} vs core2 ${hex(y, d - (at % e))}`;
    y.length && x.set(y); // resync, or every later call here fails too
  }
  out(`r ${T.tid} ${seq} ${bad ? "FAIL" : "ok"} ${traps} ${us.toFixed(1)}`);
  if (bad) out(`F ${T.tid} ${seq} ${inst.id} ${k} n=${inp.n} p=${inp.p} ${lay} seed=${opt.seed}: ${bad}`);
  return !bad;
}

function load(id: string, variant: string, path: string): Inst {
  const lib = loadKernels(path);
  let addr = "?";
  try {
    const l = fs.readFileSync("/proc/self/maps", "utf8").split("\n").find((x) => x.endsWith(path) && / r-xp /.test(x));
    if (l) addr = l.split(" ")[0];
  } catch {}
  out(`L ${id} ${addr} ${path}`);
  return { id, variant, lib, path };
}

// --------------------------------------------------------------------- jit

/*
 * Two functions in one anonymous mapping, assembled here:
 *   simd(a, b, c, n):  c[i] = OP(a[i], b[i]) << sh, 8 dwords per step (n % 8 == 0)
 *   pop(a, _, _, n):   sum of popcnt(a[i]) + k per qword
 * Rewritten between calls: OP (vpaddd/vpsubd/vpxor/vpmulld, the second AVX
 * instruction), sh (an immediate), k (an integer instruction after popcnt).
 */
const JOPS: Record<string, number[]> = {
  vpaddd: [0xc5, 0xfd, 0xfe, 0x04, 0x86], vpsubd: [0xc5, 0xfd, 0xfa, 0x04, 0x86],
  vpxor: [0xc5, 0xfd, 0xef, 0x04, 0x86], vpmulld: [0xc4, 0xe2, 0x7d, 0x40, 0x04, 0x86],
};
function asmSimd(op: string, sh: number) {
  const head = [0x31, 0xc0, 0x48, 0x85, 0xc9, 0x74, 0];          // xor eax,eax; test rcx,rcx; jz done
  const loop = [0xc5, 0xfe, 0x6f, 0x04, 0x87, ...JOPS[op],       // vmovdqu (rdi,rax,4),ymm0; OP (rsi,rax,4),ymm0,ymm0
    0xc5, 0xfd, 0x72, 0xf0, sh,                                   // vpslld $sh,ymm0,ymm0
    0xc5, 0xfe, 0x7f, 0x04, 0x82,                                 // vmovdqu ymm0,(rdx,rax,4)
    0x48, 0x83, 0xc0, 0x08, 0x48, 0x39, 0xc8, 0x72, 0];           // add $8,rax; cmp rcx,rax; jb loop
  head[6] = loop.length;
  loop[loop.length - 1] = -loop.length & 0xff;
  return [...head, ...loop, 0xc5, 0xf8, 0x77, 0x31, 0xc0, 0xc3]; // done: vzeroupper; xor eax,eax; ret
}
function asmPop(k: number) {
  const head = [0x31, 0xc0, 0x45, 0x31, 0xc9, 0x48, 0x85, 0xc9, 0x74, 0]; // xor eax; xor r9d; test rcx; jz
  const loop = [0xf3, 0x4e, 0x0f, 0xb8, 0x14, 0xcf,              // popcnt (rdi,r9,8),r10
    0x4c, 0x01, 0xd0, 0x48, 0x83, 0xc0, k,                        // add r10,rax; add $k,rax
    0x49, 0xff, 0xc1, 0x49, 0x39, 0xc9, 0x72, 0];                 // inc r9; cmp rcx,r9; jb loop
  head[9] = loop.length;
  loop[loop.length - 1] = -loop.length & 0xff;
  return [...head, ...loop, 0xc3];
}
const POP_AT = 2048, JIT_SIZE = 4096;
const popcount32 = (x: number) => { x -= (x >>> 1) & 0x55555555; x = (x & 0x33333333) + ((x >>> 2) & 0x33333333); return (Math.imul((x + (x >>> 4)) & 0x0f0f0f0f, 0x01010101) >>> 24); };

class Jit {
  addr = 0; rwx = false; simd: any; pop: any; op = "vpaddd"; sh = 0; k = 0;
  rewrites = 0; rwxOk = true; nextMap = 0;
  mem = [arena(), arena(), arena()];  // its own: the kernel calls compare whole arena windows
  constructor(public T: Ctx) { this.map(); this.nextMap = Date.now() + 500 + T.r.int(2500); }
  map() {
    const old = this.addr;
    if (old) libc.munmap(old, JIT_SIZE);
    this.rwx = this.rwxOk && this.T.r.chance(0.5);
    this.addr = this.rwx ? mmap(JIT_SIZE, PROT_R | PROT_W | PROT_X) : 0;
    if (this.rwx && !this.addr) { this.rwxOk = false; this.rwx = false; out("E RWX mappings refused: JIT rewrites go through mprotect only"); }
    if (!this.addr) this.addr = mmap(JIT_SIZE, PROT_R | PROT_W);
    if (!this.addr) throw new Error("mmap for the JIT page failed");
    this.write(() => {}, true);
    const sig = { args: [FFIType.ptr, FFIType.ptr, FFIType.ptr, FFIType.u64, FFIType.u64], returns: FFIType.u64 };
    this.simd = new CFunction({ ...sig, ptr: this.addr } as any);
    this.pop = new CFunction({ ...sig, ptr: this.addr + POP_AT } as any);
    out(`M ${old ? old.toString(16) : "-"} -> ${this.addr.toString(16)} ${this.rwx ? "rwx" : "w^x"}`);
  }
  /* W^X: writable, write, executable again; RWX: in place, while executable */
  write(change: () => void, fresh = false) {
    if (!this.rwx) libc.mprotect(this.addr, JIT_SIZE, PROT_R | PROT_W);
    change();
    const v = new Uint8Array(toArrayBuffer(this.addr, 0, JIT_SIZE));
    if (fresh) v.fill(0xcc);
    v.set(asmSimd(this.op, this.sh), 0);
    v.set(asmPop(this.k), POP_AT);
    if (!this.rwx) libc.mprotect(this.addr, JIT_SIZE, PROT_R | PROT_X);
    if (!fresh) this.rewrites++;
  }
  step(): boolean {
    const T = this.T, r = T.r, M = this.mem;
    if (Date.now() >= this.nextMap) { this.map(); this.nextMap = Date.now() + 500 + r.int(2500); }
    if (r.chance(0.3)) {
      this.write(() => { this.op = r.pick(Object.keys(JOPS)); this.sh = r.int(32); });
      out(`X simd ${this.op} sh=${this.sh} ${this.rwx ? "in place (rwx)" : "via mprotect (w^x)"}`);
    }
    if (r.chance(0.2)) {
      this.write(() => { this.k = r.int(128); });
      out(`X pop k=${this.k} ${this.rwx ? "in place (rwx)" : "via mprotect (w^x)"}`);
    }
    let ok = true;
    // simd
    {
      const n = 8 * r.int(129);
      const a = T.bytes(4 * n), b = T.bytes(4 * n);
      const oa = r.chance(0.35) ? ARENA - a.length : 4 * r.int(16), ob = 4 * r.int(16), oc = r.chance(0.35) ? ARENA - 4 * n : 4 * r.int(16);
      M[0].view.set(a, oa); M[1].view.set(b, ob);
      const what = `simd:${this.op}<<${this.sh}`;
      const seq = ++T.seq;
      out(`o ${T.tid} ${seq} jit ${what} n=${n} p=0 a@${oa} b@${ob} c@${oc}`);
      const t0 = trapsNow(), ns0 = Bun.nanoseconds();
      this.simd(M[0].addr + oa, M[1].addr + ob, M[2].addr + oc, n, 0);
      const us = (Bun.nanoseconds() - ns0) / 1e3, traps = moduleLoaded ? String(trapsNow() - t0) : "-";
      const A = new Uint32Array(a.slice().buffer), B = new Uint32Array(b.slice().buffer);
      const C = new Uint32Array(M[2].view.slice(oc, oc + 4 * n).buffer);
      let bad = "";
      for (let i = 0; i < n && !bad; i++) {
        const x = A[i], y = B[i];
        const v = this.op === "vpaddd" ? x + y : this.op === "vpsubd" ? x - y : this.op === "vpxor" ? x ^ y : Math.imul(x, y);
        const w = (v << this.sh) >>> 0;
        if (C[i] !== w) bad = `c[${i}] = ${C[i].toString(16)}, expected ${w.toString(16)} (${x.toString(16)} ${this.op} ${y.toString(16)} << ${this.sh})`;
      }
      out(`r ${T.tid} ${seq} ${bad ? "FAIL" : "ok"} ${traps} ${us.toFixed(1)}`);
      if (bad) { out(`F ${T.tid} ${seq} jit ${what} n=${n} ${this.rwx ? "rwx" : "w^x"} at ${this.addr.toString(16)}: ${bad}`); ok = false; }
    }
    // popcnt
    {
      const n = r.int(513);
      const a = T.bytes(8 * n), oa = r.chance(0.35) ? ARENA - a.length : 8 * r.int(16);
      M[0].view.set(a, oa);
      const seq = ++T.seq;
      out(`o ${T.tid} ${seq} jit pop+${this.k} n=${n} p=0 a@${oa}`);
      const t0 = trapsNow(), ns0 = Bun.nanoseconds();
      const got = BigInt(this.pop(M[0].addr + oa, 0, 0, n, 0));
      const us = (Bun.nanoseconds() - ns0) / 1e3, traps = moduleLoaded ? String(trapsNow() - t0) : "-";
      const A = new Uint32Array(a.slice().buffer);
      let want = 0;
      for (let i = 0; i < A.length; i++) want += popcount32(A[i]);
      const w = BigInt(want + n * this.k);
      out(`r ${T.tid} ${seq} ${got === w ? "ok" : "FAIL"} ${traps} ${us.toFixed(1)}`);
      if (got !== w) { out(`F ${T.tid} ${seq} jit pop+${this.k} n=${n} ${this.rwx ? "rwx" : "w^x"} at ${(this.addr + POP_AT).toString(16)}: returned ${got}, expected ${w}`); ok = false; }
    }
    return ok;
  }
}

// ---------------------------------------------------------- worker threads

/* control word: 0 run, 1 pause, 2 stop; then per worker: calls, failures */
function workerMain() {
  const { seed, tid, ctl: sab, kernels, o } = workerData as any;
  const ctl = new Int32Array(sab);
  Object.assign(opt, o);
  refLib = loadKernels(soPath("core2"), kernels);
  const hot = HOT.map((v) => ({ id: v, variant: v, lib: loadKernels(soPath(v), kernels), path: soPath(v) }));
  const T = makeCtx(seed, `t${tid}`);
  for (;;) {
    const c = Atomics.load(ctl, 0);
    if (c === 2) break;
    if (c === 1) { Atomics.wait(ctl, 0, 1, 250); continue; }
    const ok = call(T, T.r.pick(hot), T.r.pick(kernels), "none");
    Atomics.add(ctl, 1 + 2 * (tid - 1), 1);
    if (!ok) Atomics.add(ctl, 2 + 2 * (tid - 1), 1);
  }
  parentPort?.postMessage("done");
}

// ------------------------------------------------------------- the runner

function builtinsChild() {
  const r = rng(opt.seed);
  const size = (1 << 16) + r.int(1 << 17);
  const bytes = new Uint8Array(size);
  for (let i = 0; i < size; i++) bytes[i] = r.u32() & 0xff;
  const ascii = Buffer.alloc(size);
  for (let i = 0; i < size; i++) ascii[i] = 97 + (bytes[i] % 26);
  const needle = "needle-in-a-haystack";
  ascii.write(needle, r.int(size - 32), "latin1");
  const text = ascii.toString("latin1");
  const mixed = "héllo wörld — ☃ ✓ 日本語 <a href=\"x\">&</a> ".repeat(size >> 6).slice(0, (size >> 1) + r.int(1000));
  const obj = Array.from({ length: 500 + r.int(2000) }, (_, i) => ({ id: i, name: `item ${i} ✓`, v: i * 1.5, t: [i % 7, "x"] }));
  const floats = new Float64Array(20000 + r.int(20000));
  for (let i = 0; i < floats.length; i++) floats[i] = r.u32() / 4294967296 - 0.5;
  // FNV-1a in plain JS: the digest must not depend on what is being checked
  const fnv = (v: any): string => {
    let h = 0x811c9dc5;
    if (typeof v === "string") for (let i = 0; i < v.length; i++) h = Math.imul(h ^ v.charCodeAt(i), 0x01000193);
    else if (v instanceof Uint8Array || ArrayBuffer.isView(v)) { const u = new Uint8Array((v as any).buffer, (v as any).byteOffset, (v as any).byteLength); for (let i = 0; i < u.length; i++) h = Math.imul(h ^ u[i], 0x01000193); }
    else return String(v);
    return (h >>> 0).toString(16);
  };
  const jsLoop = () => { let s = 0; for (let i = 0; i < 30000; i++) s += Math.sqrt(i) * Math.sin(i * 1e-3) + Math.clz32(i * 2654435761); return s; };
  const cases: [string, () => unknown][] = [
    ["crc32", () => Bun.hash.crc32(bytes)], ["wyhash", () => Bun.hash(bytes)],
    ["sha256", () => new Bun.CryptoHasher("sha256").update(bytes).digest("hex")],
    ["sha1", () => new Bun.CryptoHasher("sha1").update(bytes).digest("hex")],
    ["md5", () => new Bun.CryptoHasher("md5").update(bytes).digest("hex")],
    ["utf8 encode", () => new TextEncoder().encode(mixed)],
    ["utf8 decode", () => new TextDecoder().decode(new TextEncoder().encode(mixed))],
    ["latin1", () => Buffer.from(text, "latin1")],
    ["base64", () => Buffer.from(bytes).toString("base64")],
    ["base64 decode", () => Buffer.from(Buffer.from(bytes).toString("base64"), "base64")],
    ["hex", () => Buffer.from(bytes).toString("hex")],
    ["Buffer.indexOf", () => ascii.indexOf(needle)], ["String.indexOf", () => text.indexOf(needle)],
    ["escapeHTML", () => Bun.escapeHTML(mixed)], ["stringWidth", () => Bun.stringWidth(mixed)],
    ["toUpperCase", () => mixed.toUpperCase()],
    ["JSON", () => JSON.stringify(JSON.parse(JSON.stringify(obj)))],
    ["gzip", () => Bun.gzipSync(ascii)], ["gunzip", () => Bun.gunzipSync(Bun.gzipSync(bytes))],
    ["sort", () => floats.slice().sort()],
    ["JS loop (JIT)", () => { let s = 0; for (let k = 0; k < 3; k++) s += jsLoop(); return s; }],
  ];
  const res: Record<string, string> = {};
  for (const [name, f] of cases) {
    try { f(); res[name] = fnv(f()); } catch (e) { res[name] = `error: ${e}`; }
  }
  console.log(JSON.stringify(res));
}

function spawnRound(T: Ctx) {
  const self = [process.execPath, import.meta.path];
  const pass = ["--max-n", String(opt.maxN), ...(opt.only ? ["--only", opt.only.join(",")] : []), ...(opt.guard ? [] : ["--no-guard"])];
  for (let i = 0, nb = 1 + T.r.int(2); i < nb; i++) {
    const ops = 50 + T.r.int(250), seed = T.r.u32() & 0x7fffffff;
    const t0 = Date.now();
    const p = Bun.spawnSync([...self, "--burst", String(ops), "--seed", String(seed), ...pass], { stdout: "pipe", stderr: "pipe" });
    let done = 0, fails = 0, last = "";
    for (const l of p.stdout.toString().split("\n")) {
      if (l.startsWith("r ")) { done++; if (l.includes(" FAIL ")) fails++; }
      else if (l.startsWith("o ")) last = l;
      else if (l.startsWith("F ") || l.startsWith("E ")) out(l.replace(/^(.) /, `$1 burst${p.pid}:`));
    }
    out(`S burst pid=${p.pid} exit=${p.exitCode ?? "-"} sig=${p.signalCode ?? "-"} calls=${done}/${ops} fails=${fails} ms=${Date.now() - t0}` +
      (p.exitCode !== 0 ? ` last: ${last.slice(2)} stderr: ${p.stderr.toString().trim().split("\n").slice(-3).join(" | ")}` : ""));
  }
  if (opt.builtins && moduleLoaded) {
    const seed = T.r.u32() & 0x7fffffff, t0 = Date.now();
    const runs = ["sse4", "avx2"].map((mode) => {
      const p = Bun.spawnSync([...self, "--builtins-child", "--seed", String(seed)],
        { env: { ...process.env, FAKEAVX: mode }, stdout: "pipe", stderr: "pipe" });
      let res: Record<string, string> | null = null;
      try { res = JSON.parse(p.stdout.toString().trim().split("\n").pop()!); } catch {}
      return { mode, p, res };
    });
    const [a, b] = runs;
    if (!a.res || !b.res) {
      for (const x of runs) if (!x.res)
        out(`S builtins FAILED FAKEAVX=${x.mode} exit=${x.p.exitCode} sig=${x.p.signalCode ?? "-"}: ${x.p.stderr.toString().trim().split("\n").slice(-3).join(" | ")}`);
    } else {
      const names = Object.keys(a.res), diff = names.filter((k) => a.res![k] !== b.res![k]);
      out(`S builtins seed=${seed} same=${names.length - diff.length}/${names.length} ms=${Date.now() - t0}` +
        (diff.length ? ` DIFFER: ${diff.map((k) => `${k} (sse4 ${a.res![k]} avx2 ${b.res![k]})`).join(", ")}` : ""));
    }
  }
}

async function runner() {
  refLib = loadKernels(soPath("core2"));
  const T = makeCtx(opt.seed, "t0");
  const hot = HOT.map((v) => load(v, v, soPath(v)));
  if (opt.burst) {
    for (let i = 0; i < opt.burst; i++) call(T, T.r.pick(hot), T.r.pick(KERNELS), "none");
    process.exit(0);
  }
  const end = Date.now() + opt.duration * 1000;
  const ctl = new Int32Array(new SharedArrayBuffer(4 * (1 + 2 * opt.threads)));
  ctl[0] = 1;
  const workers: Worker[] = [];
  for (let t = 1; t <= opt.threads; t++) {
    const w = new Worker(import.meta.path, { workerData: { seed: (opt.seed + 7919 * t) | 0, tid: t, ctl: ctl.buffer, kernels: KERNELS,
      o: { maxN: opt.maxN, guard: opt.guard, seed: opt.seed } } });
    w.on("error", (e) => out(`E t${t} worker error: ${e?.stack ?? e}`));
    workers.push(w);
  }
  const live: Inst[] = [];       // loaded copies
  const gen: Record<string, number> = {};
  let jit: Jit | undefined;
  const types = [["steady", 3], ["threads", opt.threads ? 3 : 0], ["churn", opt.churn ? 3 : 0],
    ["jit", opt.jit ? 1 : 0], ["spawn", opt.spawn ? 1 : 0]].filter((x) => x[1]) as [string, number][];
  const pickType = () => { let x = T.r.int(types.reduce((s, t) => s + t[1], 0)); for (const [t, w] of types) if ((x -= w) < 0) return t; return "steady"; };
  let first = true, nextChurn = 0;
  while (Date.now() < end) {
    const type = first ? "steady" : pickType();
    first = false;
    const secs = Math.min(opt.round * (0.5 + T.r.int(1000) / 1000), (end - Date.now()) / 1000);
    const workersRun = type === "threads" || type === "churn" || type === "spawn";
    Atomics.store(ctl, 0, workersRun && opt.threads ? 0 : 1);
    Atomics.notify(ctl, 0);
    out(`R ${type} ${secs.toFixed(1)} ${workersRun ? opt.threads : 0}`);
    const rend = Date.now() + secs * 1000;
    const mode = !moduleLoaded ? "none" : workersRun && opt.threads ? "approx" : "exact";
    if (type === "spawn") spawnRound(T);
    let lastYield = Date.now();
    while (type !== "spawn" && Date.now() < rend) {
      if (type === "jit") {
        try { jit ??= new Jit(T); } catch (e) { out(`E jit: ${e}`); break; }
        jit.step();
      } else if (type === "churn" && Date.now() >= nextChurn) {
        nextChurn = Date.now() + 30 + T.r.int(400);
        if (live.length && (live.length >= opt.copies * 2 || T.r.chance(0.45))) {
          const i = T.r.int(live.length), x = live[i];
          live.splice(i, 1);
          x.lib.close();
          out(`U ${x.id}`);
        } else {
          const v = T.r.pick(CHURN), c = T.r.int(opt.copies), path = copyPath(v, c);
          if (!live.some((x) => x.path === path)) {
            if (T.r.chance(0.15)) {     // a new version of the file between two loads
              const data = fs.readFileSync(soPath(v));
              if (T.r.chance(0.5)) { fs.writeFileSync(path, data); out(`W ${path} rewritten in place`); }
              else { fs.writeFileSync(path + ".new", data); fs.renameSync(path + ".new", path); out(`W ${path} replaced (new inode)`); }
            }
            gen[path] = (gen[path] ?? 0) + 1;
            live.push(load(`${v}#${c}.${gen[path]}`, v, path));
          }
        }
      } else {
        const pool = type === "churn" && live.length && T.r.chance(0.7) ? live : hot;
        call(T, T.r.pick(pool), T.r.pick(KERNELS), mode);
      }
      if (Date.now() - lastYield > 100) { await Bun.sleep(0); lastYield = Date.now(); }
    }
  }
  Atomics.store(ctl, 0, 2);
  Atomics.notify(ctl, 0);
  await Promise.race([Promise.all(workers.map((w) => new Promise((res) => w.on("exit", res)))), Bun.sleep(15000)]);
  const wc = Array.from({ length: opt.threads }, (_, i) => `t${i + 1}:${ctl[1 + 2 * i]}/${ctl[2 + 2 * i]}`).join(" ");
  out(`D workers ${wc || "-"} jit-rewrites ${jit?.rewrites ?? 0}`);
  process.exit(0);
}

// --------------------------------------------------------------- supervisor

function buildKernels() {
  fs.mkdirSync(COPIES, { recursive: true });
  const gcc = Bun.which("gcc");
  for (const [v, flags] of Object.entries(VARIANTS)) {
    const so = soPath(v);
    if (fs.existsSync(so) && (!gcc || fs.statSync(so).mtimeMs > fs.statSync(SRC).mtimeMs)) continue;
    if (!gcc) throw new Error(`${so} missing and no gcc: build on the host with --build-only`);
    const cmd = ["gcc", ...flags, "-fPIC", "-shared", "-fvisibility=hidden", ...NO_EXT, "-o", so, SRC];
    const r = Bun.spawnSync(cmd, { stderr: "pipe" });
    if (r.exitCode !== 0) throw new Error(`${cmd.join(" ")}\n${r.stderr}`);
  }
  for (const v of CHURN)
    for (let i = 0; i < opt.copies; i++) {
      const c = copyPath(v, i);
      if (!fs.existsSync(c) || fs.statSync(c).size !== fs.statSync(soPath(v)).size || fs.statSync(c).mtimeMs < fs.statSync(soPath(v)).mtimeMs)
        fs.copyFileSync(soPath(v), c);
    }
}

const STATS = ["slow", "fast", "translated", "regions", "patched", "patched_short", "lazy", "diverted", "retargeted",
  "evicted", "evict_undone", "evict_traps", "unpatched", "short_refused", "unsupported", "syncs", "syncs_skipped",
  "pokes", "warmed", "warm_stale", "scans", "cpuid", "prethreads", "unmapped", "reclaimed"];
function stats(): Record<string, number> {
  const r: Record<string, number> = {};
  for (const s of STATS) try { r[s] = Number(fs.readFileSync(`${MOD}/stat_${s}`, "utf8")); } catch {}
  return r;
}
const param = (p: string) => { try { return fs.readFileSync(`${MOD}/${p}`, "utf8").trim(); } catch { return "?"; } };
const fmt = (n: number) => n.toLocaleString("en-US");
const clock = (s: number) => `${Math.floor(s / 3600) ? Math.floor(s / 3600) + "h" : ""}${String(Math.floor(s / 60) % 60).padStart(2, "0")}m${String(Math.floor(s) % 60).padStart(2, "0")}s`;
const sdelta = (a: Record<string, number>, b: Record<string, number>) =>
  STATS.filter((s) => b[s] !== undefined && b[s] !== a[s]).map((s) => `${s} +${fmt(b[s] - a[s])}`).join("  ") || "no change";

function readUnpatched(): Map<string, { line: string; traps: number }> {
  const m = new Map<string, { line: string; traps: number }>();
  let txt = "";
  try { txt = fs.readFileSync("/proc/fakeavx/unpatched", "utf8"); } catch { return m; }
  for (const l of txt.split("\n")) {
    const x = /^.*?\[\d+\] (\S+) ([0-9a-f ]+): (\d+) traps/.exec(l);
    if (x) m.set(`${x[1]} ${x[2]}`, { line: l, traps: Number(x[3]) });
  }
  return m;
}

let dmesgOk = true, dmesgLast: string | undefined;
function newDmesg(): string[] {
  if (!dmesgOk) return [];
  const p = Bun.spawnSync(["dmesg"], { stdout: "pipe", stderr: "pipe" });
  if (p.exitCode !== 0) { dmesgOk = false; return []; }
  const lines = p.stdout.toString().split("\n").filter(Boolean);
  const from = dmesgLast === undefined ? lines.length : lines.lastIndexOf(dmesgLast) + 1;
  dmesgLast = lines[lines.length - 1];
  return lines.slice(from).filter((l) => /fakeavx|BUG|WARNING|Oops|segfault|traps:|general protection|invalid opcode|soft lockup|hung task/i.test(l));
}

async function supervisor() {
  const cpu = fs.readFileSync("/proc/cpuinfo", "utf8");
  const flags = new Set((/^flags\s*:\s*(.*)$/m.exec(cpu)?.[1] ?? "").split(" "));
  buildKernels();
  if (has("--build-only")) { console.log(`built ${BUILD}`); return; }
  if (!moduleLoaded && !flags.has("avx2")) {
    console.error("no AVX2 and no fakeavx module: the AVX2 kernels cannot run");
    process.exit(2);
  }
  const logFd = opt.log ? fs.openSync(opt.log, "w") : undefined;
  const say = (s: string) => { console.log(s); if (logFd !== undefined) fs.writeSync(logFd, "# " + s + "\n"); };
  say("fakeavx-stress");
  say(`  cpu      ${/model name\s*:\s*(.*)/.exec(cpu)?.[1] ?? "?"} (${["sse4_2", "popcnt", "avx", "avx2"].filter((f) => flags.has(f)).join(" ") || "no sse4.2/popcnt/avx"})`);
  say(`  kernel   ${release()}, bun ${Bun.version}${process.env.FAKEAVX ? `, FAKEAVX=${process.env.FAKEAVX}` : ""}`);
  say(`  module   ${moduleLoaded ? ["policy", "patch", "divert", "retarget", "lazy", "evict", "warm"].map((p) => `${p}=${param(p)}`).join(" ") : "not loaded (native run: checks the test itself)"}`);
  say(`  run      ${clock(opt.duration)}, seed ${opt.seed}, ${opt.threads} worker thread(s), ${KERNELS.length} kernels, ` +
    `n <= ${opt.maxN}, rounds ~${opt.round}s: steady${opt.threads ? " threads" : ""}${opt.churn ? " churn" : ""}${opt.jit ? " jit" : ""}${opt.spawn ? " spawn" : ""}`);

  const t0 = Date.now(), end = t0 + opt.duration * 1000;
  const s0 = stats(), unp0 = readUnpatched();
  newDmesg();
  let sPrev = s0, opsPrev = 0, tPrev = t0, cPrev: Record<string, number> = {};
  const c = { ops: 0, fails: 0, jit: 0, jitFails: 0, loads: 0, unloads: 0, rewrites: 0, jitRewrites: 0, remaps: 0,
    bursts: 0, burstFails: 0, builtins: 0, builtinsDiff: 0, crashes: 0, dmesgBad: 0, workerErrors: 0 };
  const rounds: Record<string, number> = {};
  const failures: string[] = [];
  const perKernel: Record<string, { ops: number; fails: number }> = {};
  // steady-state traps per (variant, kernel): exact calls after the first WARM on that mapping
  const WARM = 20;
  const callsOn = new Map<string, number>();
  const after: Record<string, { calls: number; traps: number; trapN: number[] }> = {};
  const lastOps = new Map<string, string[]>();
  const pending = new Map<string, string>();
  let round = "-", restarts = 0, interrupted = false, runnerPid = 0;

  const handle = (line: string) => {
    // calls go to the log only with -vvv: tens of thousands per second natively
    if (logFd !== undefined && (verbose >= 3 || (line[0] !== "o" && line[0] !== "r"))) fs.writeSync(logFd, line + "\n");
    const sp = line.split(" ");
    switch (sp[0]) {
      case "o": {
        pending.set(sp[1], line);
        const l = lastOps.get(sp[1]) ?? [];
        l.push(line.slice(2));
        if (l.length > 5) l.shift();
        lastOps.set(sp[1], l);
        break;
      }
      case "r": {
        const o = pending.get(sp[1])?.split(" ") ?? [];
        pending.delete(sp[1]);
        const [inst, kernel] = [o[3] ?? "?", o[4] ?? "?"];
        const fail = sp[3] === "FAIL";
        if (inst === "jit") { c.jit++; if (fail) c.jitFails++; }
        else {
          c.ops++;
          const pk = (perKernel[kernel] ??= { ops: 0, fails: 0 });
          pk.ops++;
          if (fail) { c.fails++; pk.fails++; }
          if (/^\d+$/.test(sp[4])) {          // exact trap count
            const key = `${inst} ${kernel}`, k = (callsOn.get(key) ?? 0) + 1;
            callsOn.set(key, k);
            if (k > WARM) {
              const a = (after[`${inst.split("#")[0]} ${kernel}`] ??= { calls: 0, traps: 0, trapN: [] });
              a.calls++;
              const t = Number(sp[4]);
              a.traps += t;
              if (t && a.trapN.length < 6) a.trapN.push(Number(o[5]?.slice(2)));
            }
          }
        }
        if (verbose >= 3) say(`  ${sp[1]} #${sp[2]} ${o.slice(3).join(" ")} -> ${sp[3]} traps ${sp[4]} ${sp[5]} us`);
        break;
      }
      case "F": failures.push(line.slice(2)); say(`  MISMATCH ${line.slice(2)}`); break;
      case "E": if (line.includes("worker error")) c.workerErrors++; say(`  ERROR ${line.slice(2)}`); break;
      case "L": if (sp[1].includes("#")) c.loads++; verbose >= 2 && say(`  load    ${sp[1]} at ${sp[2]}`); break;
      case "U": c.unloads++; callsOn.forEach((_, k) => k.startsWith(sp[1] + " ") && callsOn.delete(k)); verbose >= 2 && say(`  unload  ${sp[1]}`); break;
      case "W": c.rewrites++; verbose >= 2 && say(`  file    ${line.slice(2)}`); break;
      case "M": c.remaps++; verbose >= 2 && say(`  jit     mapping ${line.slice(2)}`); break;
      case "X": c.jitRewrites++; verbose >= 3 && say(`  jit     ${line.slice(2)}`); break;
      case "R": round = sp[1]; rounds[sp[1]] = (rounds[sp[1]] ?? 0) + 1;
        verbose >= 1 && say(`  round   ${sp[1]} for ${sp[2]} s${Number(sp[3]) ? `, ${sp[3]} worker thread(s) running` : ""}`); break;
      case "S": {
        const bad = / FAILED|DIFFER|exit=[1-9]|sig=[A-Z]|fails=[1-9]/.test(line);
        if (sp[1] === "burst") { c.bursts++; if (bad) c.burstFails++; }
        if (sp[1] === "builtins") { c.builtins++; if (bad) c.builtinsDiff++; }
        if (bad) failures.push(line.slice(2));
        if (bad || verbose >= 1) say(`  ${bad ? "FAILED  " : "child   "}${line.slice(2)}`);
        break;
      }
      case "D": verbose >= 1 && say(`  runner  done: ${line.slice(2)}`); break;
      default: if (line.trim()) say(`  ${line}`);
    }
  };

  const seenUnp = new Set<string>();
  const status = () => {
    const now = Date.now(), s = stats();
    let libs = 0, rss = 0;
    try {
      const m = fs.readFileSync(`/proc/${runnerPid}/maps`, "utf8").split("\n").filter((l) => / r-xp /.test(l) && l.includes("/build/"));
      libs = new Set(m.map((l) => l.split(/\s+/).pop())).size;
      rss = Number(/VmRSS:\s*(\d+)/.exec(fs.readFileSync(`/proc/${runnerPid}/status`, "utf8"))?.[1] ?? 0) >> 10;
    } catch {}
    const rate = (c.ops - opsPrev) / Math.max((now - tPrev) / 1000, 0.001);
    const d = (k: keyof typeof c) => c[k] - (cPrev[k] ?? 0);
    say(`[${clock((now - t0) / 1000)}] calls ${fmt(c.ops)} (${rate.toFixed(0)}/s) mismatches ${c.fails + c.jitFails}  round ${round}` +
      `  libraries mapped ${libs}  rss ${rss} MB` + (d("loads") || d("unloads") ? `  loads +${d("loads")} unloads +${d("unloads")} files +${d("rewrites")}` : "") +
      (d("jit") ? `  jit +${fmt(d("jit"))} calls +${fmt(d("jitRewrites"))} rewrites +${d("remaps")} maps` : ""));
    if (moduleLoaded) say(`           module: ${sdelta(sPrev, s)}`);
    for (const [k, u] of readUnpatched())
      if (k.includes("/build/") && (!unp0.has(k) || unp0.get(k)!.traps < u.traps) && verbose >= 1 && !seenUnp.has(k)) {
        seenUnp.add(k);
        say(`           unpatched: ${u.line}`);
      }
    sPrev = s; opsPrev = c.ops; tPrev = now; cPrev = { ...c };
  };
  const watchDmesg = () => {
    for (const l of newDmesg()) {
      const bad = /BUG|WARNING|Oops|general protection|soft lockup|hung task/.test(l);
      if (bad) { c.dmesgBad++; failures.push(`dmesg: ${l}`); }
      if (bad || verbose >= 1) say(`  dmesg   ${l}`);
    }
  };
  let ticks = 0;
  const every = verbose >= 1 ? opt.interval : Math.max(60, opt.interval);
  const timer = setInterval(() => { watchDmesg(); if (++ticks % Math.round(every / opt.interval) === 0) status(); }, opt.interval * 1000);
  process.on("SIGINT", () => { interrupted = true; });

  for (let attempt = 0; ; attempt++) {
    const left = (end - Date.now()) / 1000;
    if (left < 2 || interrupted) break;
    const args = argv.filter((a, i) => !["--duration", "--seed"].includes(a) && !["--duration", "--seed"].includes(argv[i - 1]));
    const p = Bun.spawn([process.execPath, import.meta.path, "--runner", ...args, "--duration", `${left.toFixed(1)}s`,
      "--seed", String((opt.seed + attempt * 1000003) & 0x7fffffff)], { stdout: "pipe", stderr: "pipe" });
    runnerPid = p.pid;
    if (attempt) say(`  restart runner (pid ${p.pid}), ${clock(left)} left`);
    const err = new Response(p.stderr).text();
    const dec = new TextDecoder();
    let buf = "";
    for await (const chunk of p.stdout as any) {
      buf += dec.decode(chunk, { stream: true });
      const parts = buf.split("\n");
      buf = parts.pop()!;
      for (const l of parts) handle(l);
    }
    if (buf) handle(buf);
    await p.exited;
    const stderr = (await err).trim();
    if (p.exitCode === 0) break;
    if (interrupted) { say("  interrupted"); break; }
    c.crashes++;
    say(`\nRUNNER DIED: ${p.signalCode ? "signal " + p.signalCode : "exit " + p.exitCode} after ${clock((Date.now() - t0) / 1000)} (seed ${(opt.seed + attempt * 1000003) & 0x7fffffff})`);
    for (const [tid, l] of pending) say(`  ${tid} was in: ${l.slice(2)}`);
    for (const [tid, l] of lastOps) say(`  ${tid} last calls:\n${l.map((x) => "    " + x).join("\n")}`);
    if (stderr) say(`  stderr:\n${stderr.split("\n").slice(-12).map((x) => "    " + x).join("\n")}`);
    watchDmesg();
    failures.push(`runner died: ${p.signalCode ?? "exit " + p.exitCode}${pending.size ? " in " + [...pending.values()].map((l) => l.slice(2)).join("; ") : ""}`);
    pending.clear();
    lastOps.clear();
    callsOn.clear();    // a new process: new mappings, their warm-up starts again
    if (!opt.keepGoing) break;
    restarts++;
  }
  clearInterval(timer);
  watchDmesg();

  // ------------------------------------------------------------- summary
  const s1 = stats(), took = (Date.now() - t0) / 1000;
  say(`\nsummary: ${clock(took)}, seed ${opt.seed}${restarts ? `, ${restarts} restart(s)` : ""}`);
  say(`  rounds     ${Object.entries(rounds).map(([k, v]) => `${k} ${v}`).join(", ")}`);
  say(`  calls      ${fmt(c.ops)} kernel calls checked against core2, ${c.fails} mismatch(es)`);
  if (c.jit || opt.jit) say(`  jit        ${fmt(c.jit)} calls, ${fmt(c.jitRewrites)} rewrites, ${c.remaps} mappings, ${c.jitFails} mismatch(es)`);
  if (opt.churn) say(`  churn      ${c.loads} loads, ${c.unloads} unloads, ${c.rewrites} file rewrites`);
  if (opt.spawn) say(`  processes  ${c.bursts} short runs (${c.burstFails} failed), ${c.builtins} built-in comparisons (${c.builtinsDiff} differ)`);
  if (moduleLoaded) say(`  module     ${sdelta(s0, s1)}`);
  const slow = Object.entries(after).filter(([, a]) => a.traps / a.calls >= 0.1).sort((x, y) => y[1].traps / y[1].calls - x[1].traps / x[1].calls);
  if (moduleLoaded) {
    say(`  trapping   after ${WARM} calls on the same mapping (main thread, counted while no worker thread runs):`);
    if (!slow.length) say("             none: every kernel runs from patches and the code cache");
    for (const [k, a] of slow.slice(0, 20))
      say(`             ${k.padEnd(30)} ${(a.traps / a.calls).toFixed(2)} traps/call over ${a.calls} calls (n of some: ${a.trapN.join(", ")})`);
    const unp = [...readUnpatched()].filter(([k, u]) => k.includes("/build/") && (!unp0.has(k) || unp0.get(k)!.traps < u.traps));
    if (unp.length) {
      say("  unpatched  /proc/fakeavx/unpatched entries in the kernels that trapped during the run:");
      for (const [, u] of unp.slice(0, 15)) say(`             ${u.line}`);
    }
  }
  if (!dmesgOk) say("  dmesg      not readable (run as root to watch it)");
  const verdict = failures.length + c.crashes + c.workerErrors;
  say(`\n${verdict ? `FAIL: ${failures.length} failure(s), ${c.crashes} crash(es)` : "PASS: every result identical to the core2 build"}`);
  for (const f of failures.slice(0, 20)) say(`  ${f}`);
  if (opt.json) fs.writeFileSync(opt.json, JSON.stringify({ opt, seconds: took, counts: c, rounds, perKernel,
    trapping: Object.fromEntries(slow), module: Object.fromEntries(STATS.filter((s) => s1[s] !== undefined).map((s) => [s, s1[s] - s0[s]])),
    failures }, null, 2));
  process.exit(verdict ? 1 : 0);
}

// -------------------------------------------------------------------- main

if (typeof Bun === "undefined") throw new Error("run with bun: bun bench/fakeavx-stress.ts");
if (!isMainThread) workerMain();
else if (has("--builtins-child")) builtinsChild();
else if (has("--runner") || opt.burst) await runner();
else await supervisor();
