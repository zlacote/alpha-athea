/*
 * Real aarch64 execution test for patched 64-byte stubs, ayana_stub_c_trampoline,
 * .Lstub_retry_site + 5-insn retry tail, and .Lstub_bad_sp (Unit 8).
 *
 * Built as a static aarch64 binary and executed under qemu-aarch64-static in CI.
 * Links the exact unmodified start_aarch64.S (with -DAYANA_TEST_NO_START so
 * glibc crt1 provides _start -> main) and patch.c / stacks.c / alloc.c.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <sys/wait.h>
#include <unistd.h>

#include "ayana/abi.h"
#include "ayana/alloc.h"
#include "ayana/patch.h"
#include "ayana/signals.h"
#include "ayana/stacks.h"

#if !defined(__aarch64__)
#error "test_aarch64_trampoline.c must be compiled for aarch64"
#endif

extern void ayana_stub_engine_entry(void);
extern void ayana_stub_gate_entry(void);
extern const char ayana_stub_exit_check[], ayana_stub_exit_check_end[], ayana_stub_exit_fault[];
extern void ayana_dcache_clean_pou(const void *start, uint64_t len);
extern void ayana_icache_inv_pou(const void *start, uint64_t len);

/* Global stack pool read directly by start_aarch64.S stub slot lookup. */
struct ayana_stack_pool ayana_g_stack_pool;

/* Unused signal/thread C entry points referenced by start_aarch64.S. */
void ayana_sigsys_c(int sig, void *si, void *uc, struct ayana_thread_slot *slot) {
  (void)sig; (void)si; (void)uc; (void)slot;
}
void ayana_sigfault_c(int sig, void *si, void *uc, struct ayana_thread_slot *slot) {
  (void)sig; (void)si; (void)uc; (void)slot;
}
void ayana_sig_trampoline_c(int sig, void *si, void *uc, struct ayana_thread_slot *slot) {
  (void)sig; (void)si; (void)uc; (void)slot;
}
uint64_t ayana_thread_child_start(struct ayana_thread_slot *slot) {
  (void)slot;
  return 0ULL;
}

struct reg_frame {
  uint64_t x[31]; /* offset 0..240 */
  uint64_t sp;    /* offset 248 */
  uint64_t nzcv;  /* offset 256 */
};

_Static_assert(offsetof(struct reg_frame, x) == 0, "x offset");
_Static_assert(offsetof(struct reg_frame, sp) == 248, "sp offset");
_Static_assert(offsetof(struct reg_frame, nzcv) == 256, "nzcv offset");

static int g_checks = 0;
static int g_failures = 0;

static void check(const char *name, int cond) {
  g_checks++;
  if (!cond) {
    g_failures++;
    fprintf(stderr, "  FAIL %s\n", name);
  }
}

/* Shared state between test harness and mock ayana_stub_dispatch_c. */
static struct ayana_patch_table g_pt;
static uint8_t *g_code_region = NULL;
static uint64_t g_site2_pc = 0ULL;
/* Written only from the inline asm in run_trampoline_probe: volatile + used keeps
 * GCC from folding the C reads to 0 and dropping the symbol the asm refers to. */
static volatile uint64_t g_probe_expected_sp __attribute__((used)) = 0ULL;

static int      g_disp_calls = 0;
static long     g_disp_last_nr = -1;
static uint64_t g_disp_last_kind = 99;
static uint64_t g_disp_last_orig_sp = 0;
static long     g_disp_last_args[6];
static int      g_disp_sp_in_rt_stack = 0;
static int      g_disp_retry_installed = 0;

#define SENTINEL_RET 0x4159414e41001234ULL

/* Position-independent 18-instruction register loader copied immediately before
 * site_pc on the executable code page so ALL 30 GPRs (x0..x29, incl. x16 & x17)
 * plus NZCV and x30=.Lprobe_after are live upon falling into site_pc. */
extern const uint8_t ayana_probe_loader_start[];
extern const uint8_t ayana_probe_loader_end[];
extern void run_trampoline_probe(uint64_t entry_pc,
                                 const struct reg_frame *in_regs,
                                 struct reg_frame *out_regs);
extern long call_stub_with_bad_sp(uint64_t bad_sp);

__asm__(
    ".text\n"
    ".balign 16\n"
    ".globl ayana_probe_loader_start\n"
    ".globl ayana_probe_loader_end\n"
    "ayana_probe_loader_start:\n"
    "  hint #38\n"                 /* bti jc */
    "  mov x30, x1\n"              /* return address = .Lprobe_after */
    "  ldr x16, [x0, #256]\n"      /* in_regs->nzcv */
    "  msr nzcv, x16\n"
    "  ldp x2,  x3,  [x0, #16]\n"
    "  ldp x4,  x5,  [x0, #32]\n"
    "  ldp x6,  x7,  [x0, #48]\n"
    "  ldp x8,  x9,  [x0, #64]\n"
    "  ldp x10, x11, [x0, #80]\n"
    "  ldp x12, x13, [x0, #96]\n"
    "  ldp x14, x15, [x0, #112]\n"
    "  ldp x16, x17, [x0, #128]\n"
    "  ldp x18, x19, [x0, #144]\n"
    "  ldp x20, x21, [x0, #160]\n"
    "  ldp x22, x23, [x0, #176]\n"
    "  ldp x24, x25, [x0, #192]\n"
    "  ldp x26, x27, [x0, #208]\n"
    "  ldp x28, x29, [x0, #224]\n"
    "  ldp x0,  x1,  [x0, #0]\n"
    "ayana_probe_loader_end:\n"

    ".balign 16\n"
    ".globl run_trampoline_probe\n"
    ".type run_trampoline_probe, %function\n"
    "run_trampoline_probe:\n"
    "  sub sp, sp, #128\n"
    "  stp x29, x30, [sp, #0]\n"
    "  stp x19, x20, [sp, #16]\n"
    "  stp x21, x22, [sp, #32]\n"
    "  stp x23, x24, [sp, #48]\n"
    "  stp x25, x26, [sp, #64]\n"
    "  stp x27, x28, [sp, #80]\n"
    "  stp x18, x2,  [sp, #96]\n"  /* [sp, #104] = out_regs */
    "  adrp x9, g_probe_expected_sp\n"
    "  add  x9, x9, :lo12:g_probe_expected_sp\n"
    "  mov  x10, sp\n"
    "  str  x10, [x9]\n"
    "  mov  x17, x0\n"             /* entry_pc */
    "  mov  x0,  x1\n"             /* in_regs */
    "  adr  x1,  .Lprobe_after\n"
    "  br   x17\n"
    ".balign 16\n"
    ".Lprobe_after:\n"
    "  sub sp, sp, #32\n"
    "  stp x0, x1, [sp, #0]\n"
    "  ldr x0, [sp, #136]\n"       /* out_regs (32 + 104) */
    "  stp x2,  x3,  [x0, #16]\n"
    "  stp x4,  x5,  [x0, #32]\n"
    "  stp x6,  x7,  [x0, #48]\n"
    "  stp x8,  x9,  [x0, #64]\n"
    "  stp x10, x11, [x0, #80]\n"
    "  stp x12, x13, [x0, #96]\n"
    "  stp x14, x15, [x0, #112]\n"
    "  stp x16, x17, [x0, #128]\n"
    "  stp x18, x19, [x0, #144]\n"
    "  stp x20, x21, [x0, #160]\n"
    "  stp x22, x23, [x0, #176]\n"
    "  stp x24, x25, [x0, #192]\n"
    "  stp x26, x27, [x0, #208]\n"
    "  stp x28, x29, [x0, #224]\n"
    "  str x30,      [x0, #240]\n"
    "  add x1, sp, #32\n"
    "  str x1,       [x0, #248]\n" /* out_regs->sp */
    "  mrs x1, nzcv\n"
    "  str x1,       [x0, #256]\n" /* out_regs->nzcv */
    "  ldp x1, x2, [sp, #0]\n"
    "  stp x1, x2, [x0, #0]\n"     /* out_regs->x[0..1] */
    "  add sp, sp, #32\n"
    "  ldp x18, x2,  [sp, #96]\n"
    "  ldp x27, x28, [sp, #80]\n"
    "  ldp x25, x26, [sp, #64]\n"
    "  ldp x23, x24, [sp, #48]\n"
    "  ldp x21, x22, [sp, #32]\n"
    "  ldp x19, x20, [sp, #16]\n"
    "  ldp x29, x30, [sp, #0]\n"
    "  add sp, sp, #128\n"
    "  ret\n"

    ".balign 16\n"
    ".globl call_stub_with_bad_sp\n"
    ".type call_stub_with_bad_sp, %function\n"
    "call_stub_with_bad_sp:\n"
    "  stp x19, x30, [sp, #-16]!\n"
    "  mov x19, sp\n"
    "  mov sp, x0\n"
    "  bl  ayana_stub_engine_entry\n"
    "  mov sp, x19\n"
    "  ldp x19, x30, [sp], #16\n"
    "  ret\n"
);

/* Deliberately clobber caller-saved GPRs and NZCV to prove trampoline restores them. */
static void clobber_caller_regs_and_flags(void) {
  __asm__ volatile(
      "mov x9,  #0xdead\n"
      "mov x10, #0xbeef\n"
      "mov x11, #0xcafe\n"
      "mov x12, #0xbabe\n"
      "mov x13, #0x1111\n"
      "mov x14, #0x2222\n"
      "mov x15, #0x3333\n"
      "mov x16, #0x4444\n"
      "mov x17, #0x5555\n"
      "cmp x9, x10\n"
      ::: "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "cc");
}

static struct ayana_thread_slot *g_disp_slot;
long ayana_stub_dispatch_c(struct ayana_thread_slot *slot, long nr, long *args6,
                           uint64_t stub_ret_pc, uint64_t kind, uint64_t orig_user_sp) {
  g_disp_slot = slot;
  (void)stub_ret_pc;
  uint64_t cur_sp = 0ULL;
  __asm__ volatile("mov %0, sp" : "=r"(cur_sp));

  g_disp_calls++;
  g_disp_last_nr = nr;
  g_disp_last_kind = kind;
  g_disp_last_orig_sp = orig_user_sp;
  for (int i = 0; i < 6; i++) g_disp_last_args[i] = args6[i];
  g_disp_sp_in_rt_stack = (cur_sp >= slot->alt_stack_base &&
                           cur_sp <= slot->rt_stack_top &&
                           (slot->rt_stack_top - cur_sp) < 4096ULL) ? 1 : 0;

  clobber_caller_regs_and_flags();

  /* Test 2 trigger: trap-only syscall NR_CLONE (220) -> unpatch site2_pc to NOP
   * (simulating restored instruction in qemu-user without seccomp) and install
   * the REAL 5-instruction retry tail via ayana_patch_alloc_retry_tail(). */
  if (!ayana_patch_can_patch_nr(nr) && g_site2_pc != 0ULL) {
    uint64_t retry_pc = 0ULL;
    uint32_t retry_insns[AYANA_PATCH_STUB_INSNS];
    if (ayana_patch_alloc_retry_tail(&g_pt, g_site2_pc, &retry_pc, retry_insns) == 0) {
      mprotect(g_code_region, 131072u, PROT_READ | PROT_WRITE);
      *(uint32_t *)(uintptr_t)g_site2_pc = 0xd503201fu; /* nop -> falls through to ret */
      memcpy((void *)(uintptr_t)retry_pc, retry_insns, AYANA_PATCH_STUB_BYTES);
      ayana_dcache_clean_pou((const void *)(uintptr_t)g_site2_pc, 4u);
      ayana_dcache_clean_pou((const void *)(uintptr_t)retry_pc, AYANA_PATCH_STUB_BYTES);
      mprotect(g_code_region, 131072u, PROT_READ | PROT_EXEC);
      ayana_icache_inv_pou((const void *)(uintptr_t)g_site2_pc, 4u);
      ayana_icache_inv_pou((const void *)(uintptr_t)retry_pc, AYANA_PATCH_STUB_BYTES);
      slot->saved_ret_pc = retry_pc;
      g_disp_retry_installed = 1;
      return 0; /* MUST be discarded by .Lstub_retry_site in favour of original guest x0! */
    }
  }
  return (long)SENTINEL_RET;
}

static void fill_canaries(struct reg_frame *f, long nr, uint64_t nzcv) {
  memset(f, 0, sizeof(*f));
  for (int i = 0; i < 30; i++) {
    f->x[i] = 0x1000000000000000ULL + ((uint64_t)i << 40) + ((uint64_t)i * 0x01010101ULL);
  }
  f->x[8] = (uint64_t)nr;
  f->x[16] = 0x1616161616161616ULL;
  f->x[17] = 0x1717171717171717ULL;
  f->x[18] = 0x1818181818181818ULL;
  f->nzcv = nzcv;
}

/* The place of ayana_sigfault_c: a waiting signal makes the stub's exit fault. */
static struct reg_frame g_exit_regs;
static int g_exit_faults;

static void on_exit_fault(int sig, siginfo_t *si, void *uc_v) {
  (void)sig; (void)si;
  ucontext_t *uc = (ucontext_t *)uc_v;
  if (uc->uc_mcontext.pc != (uint64_t)(uintptr_t)ayana_stub_exit_fault) _exit(86);
  for (int i = 0; i < 31; i++) g_exit_regs.x[i] = uc->uc_mcontext.regs[i];
  g_exit_regs.sp = uc->uc_mcontext.sp;
  g_exit_regs.nzcv = uc->uc_mcontext.pstate & 0xf0000000ULL;
  g_exit_faults++;
  uc->uc_mcontext.pc = uc->uc_mcontext.regs[30]; /* on to the end of the stub */
}

/* ---- Cold restore: every register out of a prepared signal frame ------------- */

extern void ayana_cold_enter(uint64_t frame_sp, uint64_t tls);
extern void run_cold_probe(uint64_t frame_sp, uint64_t tls);
extern void ayana_cold_land(void);
extern void ayana_cold_switch_stack(uint64_t sp, void (*fn)(void *), void *arg);

static volatile uint64_t g_cold_sp __attribute__((used)) = 0ULL;

struct cold_seen {
  uint64_t x[31];
  uint64_t nzcv;
  uint64_t tls;
  uint64_t fpcr;
  uint8_t  v[32][16];
};
_Static_assert(offsetof(struct cold_seen, nzcv) == 248, "nzcv");
_Static_assert(offsetof(struct cold_seen, v) == 272, "v");

__asm__(
    ".text\n"
    ".balign 16\n"
    ".globl run_cold_probe\n"
    ".type run_cold_probe, %function\n"
    "run_cold_probe:\n"
    "  sub sp, sp, #192\n"
    "  stp x29, x30, [sp, #0]\n"
    "  stp x19, x20, [sp, #16]\n"
    "  stp x21, x22, [sp, #32]\n"
    "  stp x23, x24, [sp, #48]\n"
    "  stp x25, x26, [sp, #64]\n"
    "  stp x27, x28, [sp, #80]\n"
    "  mrs x9, tpidr_el0\n"
    "  mrs x10, fpcr\n"
    "  stp x9, x10, [sp, #96]\n"
    "  stp d8, d9, [sp, #112]\n"
    "  stp d10, d11, [sp, #128]\n"
    "  stp d12, d13, [sp, #144]\n"
    "  stp d14, d15, [sp, #160]\n"
    "  mov x9, sp\n"
    "  adrp x10, g_cold_sp\n"
    "  str x9, [x10, :lo12:g_cold_sp]\n"
    "  b ayana_cold_enter\n"
    /* The restored pc. sp is the save area, so no register is lost. */
    ".globl ayana_cold_land\n"
    "ayana_cold_land:\n"
    "  stp x0, x1, [sp, #0]\n"
    "  stp x2, x3, [sp, #16]\n"
    "  stp x4, x5, [sp, #32]\n"
    "  stp x6, x7, [sp, #48]\n"
    "  stp x8, x9, [sp, #64]\n"
    "  stp x10, x11, [sp, #80]\n"
    "  stp x12, x13, [sp, #96]\n"
    "  stp x14, x15, [sp, #112]\n"
    "  stp x16, x17, [sp, #128]\n"
    "  stp x18, x19, [sp, #144]\n"
    "  stp x20, x21, [sp, #160]\n"
    "  stp x22, x23, [sp, #176]\n"
    "  stp x24, x25, [sp, #192]\n"
    "  stp x26, x27, [sp, #208]\n"
    "  stp x28, x29, [sp, #224]\n"
    "  str x30, [sp, #240]\n"
    "  mrs x0, nzcv\n"
    "  mrs x1, tpidr_el0\n"
    "  mrs x2, fpcr\n"
    "  stp x0, x1, [sp, #248]\n"
    "  str x2, [sp, #264]\n"
    "  add x3, sp, #272\n"
    "  stp q0, q1, [x3], #32\n"
    "  stp q2, q3, [x3], #32\n"
    "  stp q4, q5, [x3], #32\n"
    "  stp q6, q7, [x3], #32\n"
    "  stp q8, q9, [x3], #32\n"
    "  stp q10, q11, [x3], #32\n"
    "  stp q12, q13, [x3], #32\n"
    "  stp q14, q15, [x3], #32\n"
    "  stp q16, q17, [x3], #32\n"
    "  stp q18, q19, [x3], #32\n"
    "  stp q20, q21, [x3], #32\n"
    "  stp q22, q23, [x3], #32\n"
    "  stp q24, q25, [x3], #32\n"
    "  stp q26, q27, [x3], #32\n"
    "  stp q28, q29, [x3], #32\n"
    "  stp q30, q31, [x3], #32\n"
    "  adrp x10, g_cold_sp\n"
    "  ldr x9, [x10, :lo12:g_cold_sp]\n"
    "  mov sp, x9\n"
    "  ldp x9, x10, [sp, #96]\n"
    "  msr tpidr_el0, x9\n"
    "  msr fpcr, x10\n"
    "  ldp d8, d9, [sp, #112]\n"
    "  ldp d10, d11, [sp, #128]\n"
    "  ldp d12, d13, [sp, #144]\n"
    "  ldp d14, d15, [sp, #160]\n"
    "  ldp x19, x20, [sp, #16]\n"
    "  ldp x21, x22, [sp, #32]\n"
    "  ldp x23, x24, [sp, #48]\n"
    "  ldp x25, x26, [sp, #64]\n"
    "  ldp x27, x28, [sp, #80]\n"
    "  ldp x29, x30, [sp, #0]\n"
    "  add sp, sp, #192\n"
    "  ret\n");

static struct cold_seen g_cold_seen __attribute__((aligned(16)));
static uint8_t g_cold_frame[AYANA_AARCH64_RT_SIGFRAME_SIZE] __attribute__((aligned(16)));
static uint8_t g_cold_stack[16384] __attribute__((aligned(16)));

static void cold_on_new_stack(void *arg) {
  uint64_t here = (uint64_t)(uintptr_t)__builtin_frame_address(0);
  int ok = arg == (void *)g_cold_stack && here > (uint64_t)(uintptr_t)g_cold_stack &&
           here <= (uint64_t)(uintptr_t)g_cold_stack + sizeof(g_cold_stack);
  _exit(ok ? 0 : 1);
}

static void test_cold_enter(void) {
  uint64_t g[34];
  uint8_t fp[528];
  sigset_t was, now;
  for (uint32_t i = 0; i < 31u; i++) g[i] = 0xc01d000000000000ULL + i * 0x0101010101ULL;
  g[31] = (uint64_t)(uintptr_t)&g_cold_seen;
  g[32] = (uint64_t)(uintptr_t)ayana_cold_land;
  g[33] = 0xa0000000ULL; /* N and C */
  for (uint32_t i = 0; i < 512u; i++) fp[i] = (uint8_t)(i * 13u + 7u);
  uint32_t status[2] = { 0u, 0x01000000u /* fpcr.FZ */ };
  memcpy(fp + 512, status, sizeof(status));
  uint64_t mask = (1ULL << (SIGUSR1 - 1)) | (1ULL << (SIGSYS - 1)) | (1ULL << (SIGKILL - 1));
  memset(&g_cold_seen, 0, sizeof(g_cold_seen));
  sigprocmask(SIG_SETMASK, NULL, &was);
  ayana_sig_frame_from_regs(g_cold_frame, g, fp, 0u, 0u, mask);
  uint32_t ss_off = 2u; /* SS_DISABLE: this test has no alternate stack */
  memcpy(g_cold_frame + 128 + AYANA_AARCH64_UC_STACK_OFF + 8, &ss_off, sizeof(ss_off));
  run_cold_probe((uint64_t)(uintptr_t)g_cold_frame, 0x7715aa00ULL);
  sigprocmask(SIG_SETMASK, &was, &now);
  check("qemu: cold enter loads x0..x30", memcmp(g_cold_seen.x, g, sizeof(g_cold_seen.x)) == 0);
  check("qemu: cold enter loads the flags", g_cold_seen.nzcv == 0xa0000000ULL);
  check("qemu: cold enter loads the thread pointer", g_cold_seen.tls == 0x7715aa00ULL);
  check("qemu: cold enter loads v0..v31 and fpcr",
        memcmp(g_cold_seen.v, fp, 512) == 0 && g_cold_seen.fpcr == 0x01000000ULL);
  check("qemu: cold enter sets the program's mask but keeps SIGSYS open",
        sigismember(&now, SIGUSR1) == 1 && sigismember(&now, SIGSYS) == 0);
  fflush(NULL);
  pid_t c = fork();
  if (c == 0) {
    ayana_cold_switch_stack((uint64_t)(uintptr_t)g_cold_stack + sizeof(g_cold_stack),
                            cold_on_new_stack, g_cold_stack);
  }
  int st = -1;
  waitpid(c, &st, 0);
  check("qemu: the restore runs on the stack it is given", st == 0);
}

int main(void) {
  /* 1. Map fixed AYANA_HEADER_ADDR_64 (0x7f00800000) and dispatch table. */
  void *hdr_mem = mmap((void *)(uintptr_t)AYANA_HEADER_ADDR_64, 65536u,
                       PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
  check("qemu: mmap AYANA_HEADER_ADDR_64 (0x7f00800000)",
        hdr_mem == (void *)(uintptr_t)AYANA_HEADER_ADDR_64);
  if (hdr_mem != (void *)(uintptr_t)AYANA_HEADER_ADDR_64) {
    fprintf(stderr, "  mmap header failed: errno=%d\n", errno);
    return 1;
  }

  struct ayana_header_page *hdr = (struct ayana_header_page *)hdr_mem;
  uint64_t *disp = (uint64_t *)((uint8_t *)hdr_mem + 16384u);
  memset(hdr, 0, sizeof(*hdr));
  hdr->magic = AYANA_HEADER_MAGIC;
  hdr->version = AYANA_HEADER_VERSION;
  hdr->dispatch_table = (uint64_t)(uintptr_t)disp;
  hdr->own_dispatch_table = (uint64_t)(uintptr_t)disp;
  hdr->gate_entry = (uint64_t)(uintptr_t)ayana_stub_gate_entry;
  hdr->engine_entry = (uint64_t)(uintptr_t)ayana_stub_engine_entry;
  for (uint32_t i = 0; i < AYANA_MAX_SYSCALL_NR; i++) {
    disp[i] = hdr->engine_entry;
  }

  /* 2. Initialise 1-slot stack pool  + alloc pool. */
  void *sp_raw = mmap(NULL, AYANA_SLOT_STRIDE * 3u, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  check("qemu: mmap stack pool", sp_raw != MAP_FAILED);
  uint64_t sp_aligned = ((uint64_t)(uintptr_t)sp_raw + AYANA_SLOT_STRIDE - 1ULL) &
                        ~(AYANA_SLOT_STRIDE - 1ULL);
  static uint8_t arena_backing[256 * 1024];
  struct ayana_alloc_pool apool;
  ayana_alloc_pool_init(&apool, arena_backing, sizeof(arena_backing));
  check("qemu: stacks_init + alloc slot0",
        ayana_stacks_init(&ayana_g_stack_pool, sp_aligned, AYANA_SLOT_STRIDE * 2u, NULL, &apool) == 0);
  struct ayana_thread_slot *slot0 = ayana_stacks_alloc(&ayana_g_stack_pool);
  check("qemu: slot0 allocated (the only one)", slot0 != NULL && ayana_g_stack_pool.carved == 1u);
  slot0->thread.tid_real = (uint32_t)syscall(__NR_gettid);

  /* 3. Map 128 KB code+stub region (64 KB guest sites + 64 KB stub block). */
  g_code_region = (uint8_t *)mmap(NULL, 131072u, PROT_READ | PROT_WRITE,
                                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  check("qemu: mmap 128 KB code+stub region", g_code_region != MAP_FAILED);

  uint64_t code_base = (uint64_t)(uintptr_t)g_code_region;
  uint64_t stub_blk  = code_base + 65536ULL;
  ayana_patch_table_init(&g_pt);
  check("qemu: add stub block",
        ayana_patch_add_block(&g_pt, stub_blk, 65536ULL, code_base, 65536ULL) >= 0);

  size_t loader_len = (size_t)(ayana_probe_loader_end - ayana_probe_loader_start);
  check("qemu: loader_len 4-byte aligned", loader_len > 0u && (loader_len & 3u) == 0u);

  /* Install Test 1 site (normal round-trip) at +0x0100. */
  uint64_t entry1_pc = code_base + 0x0100ULL;
  uint64_t site1_pc  = entry1_pc + loader_len;
  uint64_t stub1_pc  = 0ULL;
  uint32_t br1 = 0u, stub1_insns[AYANA_PATCH_STUB_INSNS];
  check("qemu: alloc site1 stub",
        ayana_patch_alloc_site(&g_pt, site1_pc, &stub1_pc, &br1, stub1_insns) >= 0);
  memcpy((void *)(uintptr_t)entry1_pc, ayana_probe_loader_start, loader_len);
  *(uint32_t *)(uintptr_t)site1_pc = br1;
  *(uint32_t *)(uintptr_t)(site1_pc + 4ULL) = 0xd65f03c0u; /* ret */
  memcpy((void *)(uintptr_t)stub1_pc, stub1_insns, AYANA_PATCH_STUB_BYTES);

  /* Install Test 2 site (retry tail .Lstub_retry_site) at +0x0400. */
  uint64_t entry2_pc = code_base + 0x0400ULL;
  uint64_t site2_pc  = entry2_pc + loader_len;
  g_site2_pc = site2_pc;
  uint64_t stub2_pc  = 0ULL;
  uint32_t br2 = 0u, stub2_insns[AYANA_PATCH_STUB_INSNS];
  check("qemu: alloc site2 stub",
        ayana_patch_alloc_site(&g_pt, site2_pc, &stub2_pc, &br2, stub2_insns) >= 0);
  memcpy((void *)(uintptr_t)entry2_pc, ayana_probe_loader_start, loader_len);
  *(uint32_t *)(uintptr_t)site2_pc = br2;
  *(uint32_t *)(uintptr_t)(site2_pc + 4ULL) = 0xd65f03c0u; /* ret */
  memcpy((void *)(uintptr_t)stub2_pc, stub2_insns, AYANA_PATCH_STUB_BYTES);

  ayana_dcache_clean_pou(g_code_region, 131072u);
  check("qemu: mprotect code+stub RX", mprotect(g_code_region, 131072u, PROT_READ | PROT_EXEC) == 0);
  ayana_icache_inv_pou(g_code_region, 131072u);

  /* ---- Test 1: Stub round-trip preserves x1..x15, x16, x17, x18, x19..x30, sp, NZCV ---- */
  struct reg_frame in1, out1;
  fill_canaries(&in1, 172 /* getpid */, 0xa0000000ULL /* N=1, Z=0, C=1, V=0 */);
  memset(&out1, 0, sizeof(out1));
  g_disp_calls = 0;
  run_trampoline_probe(entry1_pc, &in1, &out1);

  int rt_regs_ok = (out1.x[0] == SENTINEL_RET);
  for (int i = 1; i < 30; i++) {
    if (out1.x[i] != in1.x[i]) {
      fprintf(stderr, "  Test 1 mismatch x%d: got=0x%llx want=0x%llx\n",
              i, (unsigned long long)out1.x[i], (unsigned long long)in1.x[i]);
      rt_regs_ok = 0;
    }
  }
  check("qemu: stub round-trip returns x0 and preserves x1..x29, sp, NZCV",
        g_disp_calls == 1 && g_disp_last_nr == 172 && g_disp_last_kind == 4u &&
        g_disp_sp_in_rt_stack == 1 && g_disp_last_orig_sp == g_probe_expected_sp &&
        rt_regs_ok && out1.sp == g_probe_expected_sp && out1.nzcv == in1.nzcv);

  int args_ok = 1;
  for (int i = 0; i < 6; i++) {
    if ((uint64_t)g_disp_last_args[i] != in1.x[i]) args_ok = 0;
  }
  check("qemu: stub dispatch receives exact guest x0..x5 syscall arguments", args_ok);

  /* ---- Test 1b: with a second slot in use this thread's is found, however well it was remembered ---- */
  struct ayana_thread_slot *slot1 = ayana_stacks_alloc(&ayana_g_stack_pool);
  uint32_t *hint = &ayana_g_stack_pool.slot_hint[slot0->thread.tid_real & ((1u << AYANA_SLOT_HINT_BITS) - 1u)];
  for (uint32_t h = 0u; slot1 && h < 5u; h++) {
    *hint = h; /* nothing, this slot, the other one, none so high */
    g_disp_slot = NULL;
    memset(&out1, 0, sizeof(out1));
    run_trampoline_probe(entry1_pc, &in1, &out1);
    int same = 1;
    for (int i = 1; i < 30; i++) same &= (out1.x[i] == in1.x[i]);
    check("qemu: the thread's slot among several",
          g_disp_slot == slot0 && same && out1.x[0] == SENTINEL_RET && out1.nzcv == in1.nzcv);
  }
  ayana_stacks_free(&ayana_g_stack_pool, slot1);
  ayana_stacks_found(&ayana_g_stack_pool, slot0);
  check("qemu: alone again", slot1 && ayana_g_stack_pool.only == slot0->index + 1u);

  /* ---- Test 2: Retry tail (.Lstub_retry_site) restores ALL regs incl. x0, x16, x17, x30, sp, NZCV ---- */
  struct reg_frame in2, out2;
  fill_canaries(&in2, 220 /* NR_CLONE: trap-only */, 0x50000000ULL /* N=0, Z=1, C=0, V=1 */);
  memset(&out2, 0, sizeof(out2));
  g_disp_calls = 0;
  g_disp_retry_installed = 0;
  run_trampoline_probe(entry2_pc, &in2, &out2);

  int retry_regs_ok = 1;
  for (int i = 0; i < 30; i++) {
    if (out2.x[i] != in2.x[i]) {
      fprintf(stderr, "  Test 2 retry mismatch x%d: got=0x%llx want=0x%llx\n",
              i, (unsigned long long)out2.x[i], (unsigned long long)in2.x[i]);
      retry_regs_ok = 0;
    }
  }
  check("qemu: .Lstub_retry_site + retry tail restores ALL x0..x29 (incl. x0, x16, x17), sp, NZCV",
        g_disp_calls == 1 && g_disp_retry_installed == 1 && g_disp_sp_in_rt_stack == 1 &&
        slot0->saved_ret_pc == 0ULL && retry_regs_ok &&
        out2.sp == g_probe_expected_sp && out2.nzcv == in2.nzcv);

  /* ---- Test 2b: a signal is waiting: fault at the exit check, program state complete ---- */
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_sigaction = on_exit_fault;
  sa.sa_flags = SA_SIGINFO;
  sigaction(SIGSEGV, &sa, NULL);
  struct reg_frame in4, out4;
  fill_canaries(&in4, 172, 0xa0000000ULL);
  memset(&out4, 0, sizeof(out4));
  hdr->pending_exit_work = AYANA_EXIT_DEFERRED_SIG;
  run_trampoline_probe(entry1_pc, &in4, &out4);
  hdr->pending_exit_work = 0ULL;
  int fault_regs_ok = (g_exit_regs.x[0] == SENTINEL_RET && g_exit_regs.x[17] == 0ULL);
  int back_regs_ok = (out4.x[0] == SENTINEL_RET);
  for (int i = 1; i < 30; i++) {
    if (i != 16 && i != 17 && g_exit_regs.x[i] != in4.x[i]) fault_regs_ok = 0;
    if (out4.x[i] != in4.x[i]) back_regs_ok = 0;
  }
  check("qemu: a waiting signal faults at the stub's exit, all program registers in place",
        g_exit_faults == 1 && fault_regs_ok && g_exit_regs.nzcv == in4.nzcv &&
        g_exit_regs.sp == g_probe_expected_sp - AYANA_PATCH_STUB_FRAME_SZ);
  uint32_t tail_insn = 0u;
  memcpy(&tail_insn, (const void *)(uintptr_t)(g_exit_regs.x[30] + 12ULL), sizeof(tail_insn));
  check("qemu: x30 is the stub's tail, its fourth instruction the branch back",
        (tail_insn >> 26) == 0x05u && back_regs_ok && out4.sp == g_probe_expected_sp && out4.nzcv == in4.nzcv);
  check("qemu: the exit check is restartable (its range ends before the fault)",
        &ayana_stub_exit_check[0] < &ayana_stub_exit_check_end[0] &&
        &ayana_stub_exit_check_end[0] <= &ayana_stub_exit_fault[0]);
  signal(SIGSEGV, SIG_DFL);

  /* ---- Test 3: Bad guest SP inside [0x7f00000000, 0x7f40000000) returns -EFAULT ---- */
  g_disp_calls = 0;
  long bad_sp_r = call_stub_with_bad_sp(AYANA_HEADER_ADDR_64 + 0x10000ULL);
  check("qemu: .Lstub_bad_sp rejects runtime-window sp with -EFAULT without calling C",
        bad_sp_r == -EFAULT && g_disp_calls == 0);

  test_cold_enter();

  munmap(g_code_region, 131072u);
  munmap(sp_raw, AYANA_SLOT_STRIDE * 3u);
  munmap(hdr_mem, 65536u);

  printf("  aarch64_trampoline (qemu-user): %d checks, %d failures\n", g_checks, g_failures);
  if (g_failures != 0) {
    printf("test_aarch64_trampoline: FAIL\n");
    return 1;
  }
  printf("test_aarch64_trampoline: OK\n");
  return 0;
}
