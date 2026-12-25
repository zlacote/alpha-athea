/*
 * Guarded user memory copy (execution-model section 5, decision C22).
 *
 * A SIGSEGV or SIGBUS occurring inside [ayana_uaccess_start, ayana_uaccess_end)
 * is redirected by ayana_uaccess_recover() to ayana_uaccess_fault, which
 * immediately returns -EFAULT without touching any locks or crashing.
 */
#ifndef AYANA_UACCESS_H
#define AYANA_UACCESS_H

#include <stdint.h>

extern char ayana_uaccess_start[];
extern char ayana_uaccess_end[];
extern char ayana_uaccess_fault[];

/* Returns 0 on success, -EFAULT (-14) if a fault occurred. */
long ayana_uaccess_copy_from_user(void *dst, const void *src, uint64_t len);
long ayana_uaccess_copy_to_user(void *dst, const void *src, uint64_t len);

/* Copies a NUL-terminated string up to max_len bytes (including NUL).
 * Returns length excluding NUL, -ENAMETOOLONG (-36), or -EFAULT (-14). */
long ayana_uaccess_copy_str_from_user(char *dst, const char *src, uint64_t max_len);

/* If *pc lies inside the guarded copy section, rewrites *pc to
 * ayana_uaccess_fault and returns 1. Otherwise returns 0. */
int ayana_uaccess_recover(uint64_t *pc);

/*
 * Interruptible blocking wait. A thread that blocks in the kernel while the
 * keeper may get an event for it (a stop of a traced process) sets its word to
 * ARMED, asks the keeper, and enters ayana_wait_gate. The keeper wakes it with
 * a SIGSYS carrying AYANA_KEEPER_SIG_MAGIC; the handler calls ayana_wait_kick.
 * A kick that lands before the syscall cancels it, so no wakeup is lost. A
 * signal the runtime defers kicks the same way (ayana_sig_program_gate). The
 * SIGSYS handler has SA_RESTART: a wakeup that comes too late, during the
 * program's next syscall, must not make that one fail with EINTR.
 */
#define AYANA_WAIT_IDLE    0u
#define AYANA_WAIT_ARMED   1u
#define AYANA_WAIT_KICKED  2u
#define AYANA_WAIT_CALL    4u /* any other blocking call: only signals cancel it */

/* A syscall that was cancelled before it ran (never shown to the program). */
#define AYANA_E_RESTART    513

/* long syscall(nr, a0..a5), or -AYANA_E_RESTART when *word is or becomes KICKED
 * before the syscall runs. */
long ayana_wait_gate(uint32_t *word, long nr, long a0, long a1, long a2, long a3, long a4, long a5);
extern char ayana_wait_gate_begin[];
extern char ayana_wait_gate_end[];
extern char ayana_wait_gate_kicked[];

/* Signal handler part: marks an ARMED or CALL word KICKED and moves *pc out of a wait
 * whose syscall has not run. Returns 1 if the word was armed. */
int ayana_wait_kick(uint32_t *word, uint64_t *pc);

#endif /* AYANA_UACCESS_H */
