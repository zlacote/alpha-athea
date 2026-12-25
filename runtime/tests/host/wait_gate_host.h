/*
 * Host counterpart of the runtime's interruptible wait: the x86_64/aarch64
 * ayana_wait_gate plus the SIGSYS part of ayana_sigsys_c. The including test
 * defines WAIT_GATE_NR(nr), its map from container to host syscall numbers.
 */
#ifndef WAIT_GATE_HOST_H
#define WAIT_GATE_HOST_H

#include <signal.h>
#include <string.h>
#include <ucontext.h>

#include "ayana/engine.h"
#include "ayana/signals.h"
#include "ayana/uaccess.h"

static __thread uint32_t *g_wait_word;
static volatile sig_atomic_t g_wait_kicks;
/* The runtime finds the word through its thread slot. Here it is known only from
 * the gate on, so a kick that comes earlier waits in this flag. */
static volatile sig_atomic_t g_wait_early;

static int wait_gate_on_sigsys(siginfo_t *si, void *uc_v) {
  if (!ayana_sig_from_keeper((const struct ayana_siginfo_raw *)si, NULL)) return 0;
  ucontext_t *uc = (ucontext_t *)uc_v;
#if defined(__x86_64__)
  uint64_t pc = (uint64_t)uc->uc_mcontext.gregs[REG_RIP];
  int hit = ayana_wait_kick(g_wait_word, &pc);
  uc->uc_mcontext.gregs[REG_RIP] = (greg_t)pc;
#else
  uint64_t pc = uc->uc_mcontext.pc;
  int hit = ayana_wait_kick(g_wait_word, &pc);
  uc->uc_mcontext.pc = pc;
#endif
  g_wait_kicks += hit;
  if (!hit) g_wait_early = 1;
  return 1;
}

static void wait_gate_handler(int sig, siginfo_t *si, void *uc_v) {
  (void)sig;
  (void)wait_gate_on_sigsys(si, uc_v);
}

static void wait_gate_install(void) {
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_sigaction = wait_gate_handler;
  sa.sa_flags = SA_SIGINFO | SA_NODEFER | SA_RESTART;
  (void)sigaction(SIGSYS, &sa, NULL);
}

static long host_wait_gate(uint32_t *word, long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
  g_wait_word = word;
  if (g_wait_early) {
    g_wait_early = 0;
    __atomic_store_n(word, AYANA_WAIT_KICKED, __ATOMIC_RELEASE);
  }
  return ayana_wait_gate(word, WAIT_GATE_NR(nr), a0, a1, a2, a3, a4, a5);
}

#endif /* WAIT_GATE_HOST_H */
