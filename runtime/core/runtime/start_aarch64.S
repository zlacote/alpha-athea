/*
 * Ayana aarch64 freestanding runtime shell assembly (sections 4.2-4.4, 4.8, 5).
 *
 * Provides:
 *   - _start entry into ayana_rt_main(orig_sp)
 *   - ayana_gate & ayana_sigreturn_gate: sole svc instructions allowed by filter
 *   - ayana_uaccess_*: guarded copy_from_user / copy_to_user / copy_str
 *   - ayana_sigsys_entry: O(1) slot lookup -> ayana_sigsys_c
 *   - ayana_sigfault_entry: O(1) slot lookup -> ayana_sigfault_c
 *   - ayana_sig_trampoline_entry: O(1) slot lookup -> ayana_sig_trampoline_c
 *   - ayana_sig_return_stub: syncs edited uc_sigmask & restores real 128 KB
 *     sigaltstack before branching to ayana_sigreturn_gate
 *   - ayana_jump_to_program: clean register handoff to loaded ELF
 *
 * Built with BTI landing pads (hint #34 = bti c) and GNU BTI property note,
 * and without PAC return-address signing (decision B26, section 4.3).
 */

#include "../include/ayana/stacks.h"

.section .note.gnu.property,"a",%note
.balign 8
  .long 4                 /* n_namesz */
  .long 16                /* n_descsz */
  .long 5                 /* NT_GNU_PROPERTY_TYPE_0 */
  .asciz "GNU"
  .balign 8
  .long 0xc0000000        /* GNU_PROPERTY_AARCH64_FEATURE_1_AND */
  .long 4                 /* pr_datasz */
  .long 1                 /* GNU_PROPERTY_AARCH64_FEATURE_1_BTI */
  .long 0                 /* padding */

/* Syscall gate section: [ayana_gate_start, ayana_gate_end) is allowed by
 * both our seccomp filter and every gate-prefixed program seccomp filter. */
.section .text.ayana_gate,"ax",%progbits
.balign 16
.globl ayana_gate_start
.globl ayana_gate_end
.globl ayana_gate
.globl ayana_sigreturn_gate
.globl ayana_clone_thread_gate
.type ayana_gate, %function
.type ayana_sigreturn_gate, %function
.type ayana_clone_thread_gate, %function
ayana_gate_start:
ayana_gate:
  hint #34                /* bti c */
  mov x8, x0
  mov x0, x1
  mov x1, x2
  mov x2, x3
  mov x3, x4
  mov x4, x5
  mov x5, x6
.globl ayana_gate_svc
ayana_gate_svc:           /* a thread waiting in the kernel has pc here or after it */
  svc #0
  ret

.balign 16
ayana_sigreturn_gate:
  hint #34                /* bti c */
  mov x8, #139            /* __NR_rt_sigreturn */
  svc #0
  brk #0

/*
 * Thread / vfork clone gate (execution-model 4.8, decision B21).
 * long ayana_clone_thread_gate(flags, child_boot_sp, ptid, tls, ctid, child_slot)
 */
.balign 16
ayana_clone_thread_gate:
  hint #34                /* bti c */
  sub x1, x1, #16
  str x5, [x1]
  mov x8, #220            /* __NR_clone */
  svc #0
  cbnz x0, 1f
  ldr x0, [sp]
  add sp, sp, #16
  b ayana_thread_child_trampoline
1:
  ret
/* Fixed-syscall gettid leaf for stackless stub slot lookup (no BTI landing pad,
 * hardcoded NR_GETTID=178 so it can never be used as an arbitrary syscall gadget). */
.balign 16
ayana_gettid_leaf:
  mov x8, #178            /* __NR_gettid */
  svc #0
  ret

/* long ayana_wait_gate(uint32_t *word, long nr, long a0, .., long a5): a
 * syscall the keeper can cancel up to the svc itself (ayana/uaccess.h). */
.balign 16
.globl ayana_wait_gate
.globl ayana_wait_gate_begin
.globl ayana_wait_gate_end
.globl ayana_wait_gate_kicked
.type ayana_wait_gate, %function
ayana_wait_gate:
  hint #34                /* bti c */
  mov x9, x0
  mov x8, x1
  mov x0, x2
  mov x1, x3
  mov x2, x4
  mov x3, x5
  mov x4, x6
  mov x5, x7
ayana_wait_gate_begin:
  ldr w10, [x9]
  tbnz w10, #1, ayana_wait_gate_kicked   /* AYANA_WAIT_KICKED */
.globl ayana_wait_gate_svc
ayana_wait_gate_svc:      /* as ayana_gate_svc, for calls a signal can cancel */
  svc #0
ayana_wait_gate_end:
  ret
ayana_wait_gate_kicked:
  hint #38                /* bti jc */
  mov x0, #-513           /* -AYANA_E_RESTART */
  ret
ayana_gate_end:

.text
.balign 16
#ifndef AYANA_TEST_NO_START
.globl _start
.type _start, %function
_start:
  mov x0, sp
  bl ayana_rt_main
  brk #0
#endif

/* Guarded user memory copy leaf functions (touch no stack). */
.balign 16
.globl ayana_uaccess_start
.globl ayana_uaccess_end
.globl ayana_uaccess_fault
.globl ayana_uaccess_copy_from_user
.globl ayana_uaccess_copy_to_user
.globl ayana_uaccess_copy_str_from_user
.type ayana_uaccess_copy_from_user, %function
.type ayana_uaccess_copy_to_user, %function
.type ayana_uaccess_copy_str_from_user, %function

ayana_uaccess_start:

ayana_uaccess_copy_from_user:
ayana_uaccess_copy_to_user:
  hint #34                /* bti c */
  subs x2, x2, #16
  b.lo 2f
1:
  ldp x3, x4, [x1], #16
  stp x3, x4, [x0], #16
  subs x2, x2, #16
  b.hs 1b
2:                        /* the low four bits of x2 are what is left */
  tbz x2, #3, 3f
  ldr x3, [x1], #8
  str x3, [x0], #8
3:
  tbz x2, #2, 4f
  ldr w3, [x1], #4
  str w3, [x0], #4
4:
  tbz x2, #1, 5f
  ldrh w3, [x1], #2
  strh w3, [x0], #2
5:
  tbz x2, #0, 6f
  ldrb w3, [x1]
  strb w3, [x0]
6:
  mov x0, xzr
  ret

ayana_uaccess_copy_str_from_user:
  hint #34                /* bti c */
  cbz x2, 3f
  mov x3, xzr
1:
  ldrb w4, [x1, x3]
  strb w4, [x0, x3]
  cbz w4, 2f
  add x3, x3, #1
  cmp x3, x2
  b.lo 1b
3:
  mov x0, #-36            /* -ENAMETOOLONG */
  ret
2:
  mov x0, x3
  ret

ayana_uaccess_end:

ayana_uaccess_fault:
  hint #38                /* bti jc */
  mov x0, #-14            /* -EFAULT */
  ret

/* SIGSYS entry: passes struct ayana_thread_slot * (slot_base + 0x28000) in x3. */
.balign 16
.globl ayana_sigsys_entry
.type ayana_sigsys_entry, %function
ayana_sigsys_entry:
  hint #34                    /* bti c */
  mov x9, sp
  bic x10, x9, #0x3ffff
  add x3, x10, #0x28, lsl #12
  stp x29, x30, [sp, #-16]!
  bl ayana_sigsys_c
  ldp x29, x30, [sp], #16
  ret

/* SIGSEGV / SIGBUS entry: passes struct ayana_thread_slot * in x3. */
.balign 16
.globl ayana_sigfault_entry
.type ayana_sigfault_entry, %function
ayana_sigfault_entry:
  hint #34                    /* bti c */
  mov x9, sp
  bic x10, x9, #0x3ffff
  add x3, x10, #0x28, lsl #12
  stp x29, x30, [sp, #-16]!
  bl ayana_sigfault_c
  ldp x29, x30, [sp], #16
  ret

/* Runtime trampoline for all program-installed signal handlers. */
.balign 16
.globl ayana_sig_trampoline_entry
.type ayana_sig_trampoline_entry, %function
ayana_sig_trampoline_entry:
  hint #34                    /* bti c */
  mov x9, sp
  bic x10, x9, #0x3ffff
  add x3, x10, #0x28, lsl #12
  stp x29, x30, [sp, #-16]!
  bl ayana_sig_trampoline_c
  ldp x29, x30, [sp], #16
  ret

/*
 * Return stub placed in x30 (LR) when entering a program signal handler.
 * On return, sp points to struct rt_sigframe (4688 B) followed by our 16 B
 * trailer { AYANA_SIGFRAME_MAGIC, slot_ptr } at sp + 0x1250.
 *
 * Updates slot->sig.virt_mask from uc.uc_sigmask (honouring handler edits),
 * strips protected signals from uc.uc_sigmask, restores the thread's real
 * 128 KB sigaltstack into uc.uc_stack so kernel restore_altstack() never
 * disables it, and jumps to ayana_sigreturn_gate (rt_sigreturn).
 */
.balign 16
.globl ayana_sig_return_stub
.type ayana_sig_return_stub, %function
ayana_sig_return_stub:
  hint #34                    /* bti c */
  add x9, sp, #0x1, lsl #12
  add x9, x9, #0x250
  ldp x10, x11, [x9]          /* x10 = magic, x11 = slot */
  movz x12, #0x4d45
  movk x12, #0x5241, lsl #16
  movk x12, #0x5346, lsl #32
  movk x12, #0x4159, lsl #48
  cmp x10, x12
  b.ne ayana_sigreturn_gate

  /* Sync virtual signal mask from program's edited ucontext.uc_sigmask (+0xa8). */
  ldr x12, [sp, #0xa8]
  movz x13, #0x0100           /* bit 8: SIGKILL */
  movk x13, #0x0004, lsl #16  /* bit 18: SIGSTOP */
  bic x12, x12, x13
  str x12, [x11, #0x30]       /* slot->sig.virt_mask */

  /* Never let kernel rt_sigreturn block SIGBUS (6), SIGSEGV (10), SIGSYS (30). */
  movz x13, #0x0440
  movk x13, #0x4000, lsl #16
  bic x12, x12, x13
  str x12, [sp, #0xa8]

  /* Keep real 128 KB runtime sigaltstack intact across kernel restore_altstack(). */
  ldr x14, [x11, #0x18]       /* slot->alt_stack_base */
  ldr x15, [x11, #0x20]       /* slot->alt_stack_size */
  str x14, [sp, #0x90]        /* uc.uc_stack.ss_sp */
  str xzr, [sp, #0x98]        /* uc.uc_stack.ss_flags = 0 */
  str x15, [sp, #0xa0]        /* uc.uc_stack.ss_size */
  b ayana_sigreturn_gate

.balign 16
.globl ayana_jump_to_program
.type ayana_jump_to_program, %function
ayana_jump_to_program:
  hint #34                /* bti c */
  mov sp, x0
  mov x17, x1
  /* Linux starts a program with every register zero; x17 has to carry the entry. */
  .irp r, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,18,19,20,21,22,23,24,25,26,27,28,29,30
  mov x\r, xzr
  .endr
  br x17

/*
 * Cold restore (section 9): leave the launcher's own stack, which is about to
 * be unmapped, for the runtime stack of the slot; fn(arg) does not return.
 * void ayana_cold_switch_stack(uint64_t sp, void (*fn)(void *), void *arg)
 */
.balign 16
.globl ayana_cold_switch_stack
.type ayana_cold_switch_stack, %function
ayana_cold_switch_stack:
  hint #34                /* bti c */
  mov sp, x0
  mov x16, x1
  mov x0, x2
  mov x29, xzr
  mov x30, xzr
  blr x16
  brk #0

/*
 * Last step of a cold restore: thread pointer, then rt_sigreturn from the
 * prepared frame, which loads every other register at once.
 * void ayana_cold_enter(uint64_t frame_sp, uint64_t tls)
 */
.balign 16
.globl ayana_cold_enter
.type ayana_cold_enter, %function
ayana_cold_enter:
  hint #34                /* bti c */
  msr tpidr_el0, x1
  mov sp, x0
  b ayana_sigreturn_gate

/*
 * Child entry trampoline for threads and vfork children (4.8, B6, B21).
 */
.balign 16
.globl ayana_thread_child_trampoline
.type ayana_thread_child_trampoline, %function
ayana_thread_child_trampoline:
  hint #34                /* bti c */
  mov x29, xzr
  bl ayana_thread_child_start
  mov sp, x0
  b ayana_sigreturn_gate

/*
 * The end of a thread (4.3, B26):
 * void ayana_thread_exit(long code, struct ayana_stack_pool *pool, struct ayana_thread_slot *slot)
 * Gives the slot back as ayana_stacks_free does, but in registers alone: once the slot is in the
 * list another thread may stand on this stack, and the program's own may be gone already (a
 * detached thread of musl unmaps it as the last thing before it exits).
 */
.balign 16
.globl ayana_thread_exit
.type ayana_thread_exit, %function
ayana_thread_exit:
  hint #34                /* bti c */
  mov x19, x0
  mov x21, x1
  mov x22, x2

  sub sp, sp, #16
  mvn x9, xzr
  str x9, [sp]
  mov x0, #135            /* __NR_rt_sigprocmask */
  mov x1, #2              /* SIG_SETMASK */
  mov x2, sp
  mov x3, xzr
  mov x4, #8
  mov x5, xzr
  mov x6, xzr
  bl ayana_gate

  add  x9, x22, #0x0c           /* &slot->in_use */
  stlr wzr, [x9]
  add  x9, x21, #AYANA_POOL_LIVE_OFF
3:
  ldaxr w10, [x9]
  sub  w10, w10, #1
  stlxr w11, w10, [x9]
  cbnz w11, 3b
  ldr  w10, [x22, #0x04]        /* slot->index */
  add  x11, x21, #0x18          /* &pool->free_head */
1:
  ldar x12, [x11]
  str  w12, [x22, #0x08]        /* slot->next_free = index in the head */
  lsr  x13, x12, #32
  add  x13, x13, #1             /* the head's generation, one on */
  orr  x13, x10, x13, lsl #32
2:
  ldaxr x14, [x11]
  cmp  x14, x12
  b.ne 1b
  stlxr w15, x13, [x11]
  cbnz w15, 2b

  mov x0, #93             /* __NR_exit */
  mov x1, x19
  mov x2, xzr
  mov x3, xzr
  mov x4, xzr
  mov x5, xzr
  mov x6, xzr
  bl ayana_gate
  brk #0

/*
 * BTI-marked dispatch entries for patched 64-byte stubs (execution-model 4.8).
 * Every C-backed path passes through ayana_stub_c_trampoline, which saves and
 * restores x1..x15, x18, x29, x30, NZCV, and q0..q31 so C code obeying AAPCS64
 * can never clobber registers that Linux's svc #0 guarantees to preserve.
 */
.globl ayana_stub_desc_limit_entry
.globl ayana_stub_desc_mgmt_entry
.globl ayana_stub_sock_fast_entry
.globl ayana_stub_engine_entry
.globl ayana_stub_prog_seccomp_entry
.globl ayana_stub_doorbell_entry
.type ayana_stub_desc_limit_entry, %function
.type ayana_stub_desc_mgmt_entry, %function
.type ayana_stub_sock_fast_entry, %function
.type ayana_stub_engine_entry, %function
.type ayana_stub_prog_seccomp_entry, %function
.type ayana_stub_doorbell_entry, %function

.balign 16
ayana_stub_desc_limit_entry:
  hint #34                /* bti c */
  mov x16, #1
  b ayana_stub_c_trampoline

.balign 16
ayana_stub_desc_mgmt_entry:
  hint #34                /* bti c */
  mov x16, #2
  b ayana_stub_c_trampoline

.balign 16
ayana_stub_sock_fast_entry:
  hint #34                /* bti c */
  mov x16, #3
  b ayana_stub_c_trampoline

.balign 16
ayana_stub_engine_entry:
  hint #34                /* bti c */
  mov x16, #4
  b ayana_stub_c_trampoline

.balign 16
ayana_stub_prog_seccomp_entry:
  hint #34                /* bti c */
  mov x16, #5
  b ayana_stub_c_trampoline

.balign 16
ayana_stub_doorbell_entry:
  hint #34                /* bti c */
  mov x16, #6
  b ayana_stub_c_trampoline

/* gate_entry for patched stubs: routed through the C policy path like every
 * other entry. The raw svc gadget is deliberately NOT published in the header,
 * so guest code cannot reach the gate-IP range (which seccomp allows) directly. */
.globl ayana_stub_gate_entry
.type ayana_stub_gate_entry, %function
.balign 16
ayana_stub_gate_entry:
  hint #34                /* bti c */
  mov x16, #0
  b ayana_stub_c_trampoline

.balign 16
ayana_stub_c_trampoline:
  /* Guard guest sp against runtime window [0x7f00000000, 0x7f40000000) without
   * clobbering NZCV or touching [sp]. 0x7f00000000 >> 30 == 0x1fc (1 GB aligned). */
  mov  x17, sp
  ubfx x17, x17, #30, #26
  sub  x17, x17, #0x1fc
  cbz  x17, .Lstub_bad_sp
  sub  x17, sp, #0xf0
  ubfx x17, x17, #30, #26
  sub  x17, x17, #0x1fc
  cbz  x17, .Lstub_bad_sp

  /* Core runtime is built with -mgeneral-regs-only, so q0..q31/FPCR/FPSR are
   * never touched by C code and need no save/restore (240 B frame vs 752 B).
   * x19..x28 are all in the frame, although C code preserves them, because a
   * snapshot reads the program's registers from here (cold.h, section 9). */
  sub sp, sp, #0xf0
  stp x0,  x1,  [sp, #0x00]
  stp x2,  x3,  [sp, #0x10]
  stp x4,  x5,  [sp, #0x20]
  stp x6,  x7,  [sp, #0x30]
  stp x8,  x9,  [sp, #0x40]
  stp x10, x11, [sp, #0x50]
  stp x12, x13, [sp, #0x60]
  stp x14, x15, [sp, #0x70]
  mrs x17, nzcv
  stp x18, x17, [sp, #0x80]
  stp x29, x30, [sp, #0x90]
  stp x19, x20, [sp, #0xa0]
  stp x21, x22, [sp, #0xb0]
  stp x23, x24, [sp, #0xc0]
  stp x25, x26, [sp, #0xd0]
  stp x27, x28, [sp, #0xe0]

  mov x19, sp
  mov x20, x16

  /* Which slot is this thread's? One that is alone need not ask the kernel who it is. */
  adrp x1, ayana_g_stack_pool
  add  x1, x1, :lo12:ayana_g_stack_pool
  ldr  x2, [x1, #0x00]          /* pool->base */
  add  x3, x1, #AYANA_POOL_ONLY_OFF
  ldar w5, [x3]
  cbz  w5, .Lstub_multi_slot
  sub  w5, w5, #1
  lsl  x5, x5, #18              /* AYANA_SLOT_SHIFT */
  add  x5, x2, x5
  add  x5, x5, #0x28, lsl #12   /* slot = base + (i << 18) + AYANA_SLOT_META_OFF */
  b    .Lstub_slot_found

.Lstub_multi_slot:
  /* ZERO C calls on the guest stack: a leaf, then where the slot was last time, then all slots. */
  bl   ayana_gettid_leaf
  cbz  w0, .Lstub_no_slot
  adrp x1, ayana_g_stack_pool
  add  x1, x1, :lo12:ayana_g_stack_pool
  ldr  x2, [x1, #0x00]          /* pool->base */
  add  x3, x1, #0x14            /* &pool->carved */
  ldar w3, [x3]                 /* atomic acquire carved count */
  ubfx x4, x0, #0, #AYANA_SLOT_HINT_BITS
  add  x4, x1, x4, lsl #2
  ldr  w4, [x4, #AYANA_POOL_HINT_OFF]
  sub  w4, w4, #1               /* none: a number that is too high */
  cmp  w4, w3
  b.hs .Lstub_all_slots
  lsl  x5, x4, #18
  add  x5, x2, x5
  add  x5, x5, #0x28, lsl #12
  add  x6, x5, #0x0c            /* &slot->in_use */
  ldar w6, [x6]
  cbz  w6, .Lstub_all_slots
  ldr  w6, [x5, #AYANA_SLOT_TID_REAL_OFF]
  cmp  w6, w0
  b.eq .Lstub_slot_found
.Lstub_all_slots:
  mov  w4, wzr                  /* i = 0 */
.Lstub_slot_loop:
  cmp  w4, w3
  b.hs .Lstub_no_slot
  lsl  x5, x4, #18              /* i << AYANA_SLOT_SHIFT (18) */
  add  x5, x2, x5
  add  x5, x5, #0x28, lsl #12   /* slot = base + (i << 18) + AYANA_SLOT_META_OFF */
  add  x6, x5, #0x0c            /* &slot->in_use */
  ldar w6, [x6]
  cbz  w6, .Lstub_slot_next
  ldr  w6, [x5, #AYANA_SLOT_TID_REAL_OFF]          /* slot->thread.tid_real */
  cmp  w6, w0
  b.eq .Lstub_slot_found
.Lstub_slot_next:
  add  w4, w4, #1
  b    .Lstub_slot_loop

.Lstub_no_slot:
  mov  x0, #-38                 /* -ENOSYS */
  b    2f

.Lstub_slot_found:
  mov  x21, x5                  /* preserve slot across C call */
  mov  x0, x5                   /* slot */
  /* Switch onto this thread's 128 KB runtime stack (slot->rt_stack_top at +0x28). */
  ldr  x9, [x0, #0x28]
  mov  sp, x9

  /* Call long ayana_stub_dispatch_c(slot, nr, args6_ptr, stub_ret_pc, kind, orig_user_sp). */
  ldr  x1, [x19, #0x40]         /* x8 (syscall nr) */
  mov  x2, x19                  /* args6_ptr (&saved x0..x5) */
  ldr  x3, [x19, #0x98]         /* saved x30 (stub_ret_pc) */
  mov  x4, x20                  /* entry kind */
  add  x5, x19, #0x190          /* orig_user_sp (frame 0xf0 + stub 160 B) */
  bl   ayana_stub_dispatch_c

  /* If a shared syscall() site invoked a trap-only syscall (clone/exit/etc.),
   * dispatch restored `svc #0` at site_pc and installed a 5-insn retry tail
   * in the stub block whose address is in slot->saved_ret_pc. */
  ldr  x9, [x21, #AYANA_SLOT_SAVED_RET_PC_OFF]
  cbnz x9, .Lstub_retry_site

  mov  sp, x19

2:
  ldp x21, x22, [sp, #0xb0]
  ldp x19, x20, [sp, #0xa0]
  ldp x29, x30, [sp, #0x90]
  /* Guest x16/x17/x30 are saved by the 64-byte stub and restored upon ret;
   * restore NZCV via x16 and zero x17 so NZCV never leaks. */
  ldp x18, x16, [sp, #0x80]
  msr nzcv, x16
  mov x17, xzr
  ldp x14, x15, [sp, #0x70]
  ldp x12, x13, [sp, #0x60]
  ldp x10, x11, [sp, #0x50]
  ldp x8,  x9,  [sp, #0x40]
  ldp x6,  x7,  [sp, #0x30]
  ldp x4,  x5,  [sp, #0x20]
  ldp x2,  x3,  [sp, #0x10]
  ldr x1,       [sp, #0x08]
  add sp, sp, #0xf0

  /* Everything but x16/x17/x30 (the stub restores those) is the program's again.
   * If a signal is waiting, fault: ayana_sigfault_c delivers it like any trap
   * exit does. The signal trampoline moves a pc in [check, check_end) back to
   * the check, so a signal that arrives at the last moment is not missed. */
.globl ayana_stub_exit_check
.globl ayana_stub_exit_check_end
.globl ayana_stub_exit_fault
ayana_stub_exit_check:
  movz x16, #0x0080, lsl #16    /* AYANA_HEADER_ADDR_64 */
  movk x16, #0x007f, lsl #32
  ldr  x16, [x16, #0x20]        /* pending_exit_work */
  cbnz x16, 3f
  ret
ayana_stub_exit_check_end:
3:
  mov  x16, xzr
ayana_stub_exit_fault:
  ldr  x16, [x16]

.Lstub_retry_site:
  /* Unwind trampoline frame (0xf0), restore ALL saved regs (including x0),
   * and jump via BTI-safe `ret x17` to the 5-insn retry tail in the stub block.
   * The retry tail restores original guest x16, x17, x30 from the 160 B stub
   * frame, releases sp (+160), and executes direct `b <site_pc>` -> ZERO regs lost. */
  str xzr, [x21, #AYANA_SLOT_SAVED_RET_PC_OFF]
  mov sp, x19
  mov x17, x9
  ldp x21, x22, [sp, #0xb0]
  ldp x19, x20, [sp, #0xa0]
  ldp x29, x30, [sp, #0x90]
  ldp x18, x16, [sp, #0x80]
  msr nzcv, x16
  ldp x14, x15, [sp, #0x70]
  ldp x12, x13, [sp, #0x60]
  ldp x10, x11, [sp, #0x50]
  ldp x8,  x9,  [sp, #0x40]
  ldp x6,  x7,  [sp, #0x30]
  ldp x4,  x5,  [sp, #0x20]
  ldp x2,  x3,  [sp, #0x10]
  ldp x0,  x1,  [sp, #0x00]
  add sp, sp, #0xf0
  ret x17

.Lstub_bad_sp:
  mov  x0, #-14                 /* -EFAULT */
  ret

/*
 * ARMv8-A instruction/data cache coherency for live code patching (section 4.8).
 * Reads CTR_EL0 dynamically to honour DminLine / IminLine on all arm64 cores.
 */
.globl ayana_dcache_clean_pou
.globl ayana_icache_inv_pou
.type ayana_dcache_clean_pou, %function
.type ayana_icache_inv_pou, %function

.balign 16
ayana_dcache_clean_pou:
  hint #34                /* bti c */
  cbz x1, 2f
  mrs x3, ctr_el0
  ubfx x3, x3, #16, #4    /* DminLine (log2 words) */
  mov x4, #4
  lsl x3, x4, x3          /* dcache line bytes */
  add x1, x0, x1
  sub x4, x3, #1
  bic x0, x0, x4
1:
  dc cvau, x0
  add x0, x0, x3
  cmp x0, x1
  b.lo 1b
  dsb ish
2:
  ret

.balign 16
ayana_icache_inv_pou:
  hint #34                /* bti c */
  cbz x1, 2f
  mrs x3, ctr_el0
  and x3, x3, #0xf        /* IminLine (log2 words) */
  mov x4, #4
  lsl x3, x4, x3          /* icache line bytes */
  add x1, x0, x1
  sub x4, x3, #1
  bic x0, x0, x4
1:
  ic ivau, x0
  add x0, x0, x3
  cmp x0, x1
  b.lo 1b
  dsb ish
  isb
2:
  ret
