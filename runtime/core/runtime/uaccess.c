/*
 * Portable program-counter checks for guarded user memory copies (section 5,
 * C22) and for the interruptible wait.
 */
#include "ayana/uaccess.h"

int ayana_uaccess_recover(uint64_t *pc) {
  if (!pc) return 0;
  uint64_t p = *pc;
  uint64_t lo = (uint64_t)(uintptr_t)ayana_uaccess_start;
  uint64_t hi = (uint64_t)(uintptr_t)ayana_uaccess_end;
  if (p >= lo && p < hi) {
    *pc = (uint64_t)(uintptr_t)ayana_uaccess_fault;
    return 1;
  }
  return 0;
}

int ayana_wait_kick(uint32_t *word, uint64_t *pc) {
  if (!word || !pc) return 0;
  /* Only this thread and its own signal handlers write the word. */
  uint32_t st = __atomic_load_n(word, __ATOMIC_ACQUIRE);
  if (st != AYANA_WAIT_ARMED && st != AYANA_WAIT_CALL) return 0;
  __atomic_store_n(word, AYANA_WAIT_KICKED, __ATOMIC_RELEASE);
  if (*pc >= (uint64_t)(uintptr_t)ayana_wait_gate_begin &&
      *pc < (uint64_t)(uintptr_t)ayana_wait_gate_end) {
    *pc = (uint64_t)(uintptr_t)ayana_wait_gate_kicked;
  }
  return 1;
}
