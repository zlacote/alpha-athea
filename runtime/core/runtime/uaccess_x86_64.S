/*
 * Guarded user memory copy for x86_64 host tests (section 5, C22).
 *
 * Leaf functions touching no stack: if SIGSEGV or SIGBUS occurs inside
 * [ayana_uaccess_start, ayana_uaccess_end), ayana_uaccess_recover() redirects
 * RIP to ayana_uaccess_fault, returning -EFAULT (-14).
 */
.text
.balign 16
.globl ayana_uaccess_start
.globl ayana_uaccess_end
.globl ayana_uaccess_fault
.globl ayana_uaccess_copy_from_user
.globl ayana_uaccess_copy_to_user
.globl ayana_uaccess_copy_str_from_user

ayana_uaccess_start:

/* long ayana_uaccess_copy_from_user(void *dst, const void *src, uint64_t len) */
/* long ayana_uaccess_copy_to_user(void *dst, const void *src, uint64_t len) */
ayana_uaccess_copy_from_user:
ayana_uaccess_copy_to_user:
  xorl %eax, %eax
  testq %rdx, %rdx
  jz 2f
  xorq %rcx, %rcx
1:
  movb (%rsi,%rcx,1), %r8b
  movb %r8b, (%rdi,%rcx,1)
  incq %rcx
  cmpq %rdx, %rcx
  jb 1b
2:
  ret

/* long ayana_uaccess_copy_str_from_user(char *dst, const char *src, uint64_t max_len) */
ayana_uaccess_copy_str_from_user:
  testq %rdx, %rdx
  jz 3f
  xorq %rcx, %rcx
1:
  movb (%rsi,%rcx,1), %r8b
  movb %r8b, (%rdi,%rcx,1)
  testb %r8b, %r8b
  jz 2f
  incq %rcx
  cmpq %rdx, %rcx
  jb 1b
3:
  movq $-36, %rax   /* -ENAMETOOLONG */
  ret
2:
  movq %rcx, %rax
  ret

ayana_uaccess_end:

ayana_uaccess_fault:
  movq $-14, %rax   /* -EFAULT */
  ret

/* long ayana_wait_gate(uint32_t *word, long nr, long a0, .., long a5) */
.balign 16
.globl ayana_wait_gate
.globl ayana_wait_gate_begin
.globl ayana_wait_gate_end
.globl ayana_wait_gate_kicked
ayana_wait_gate:
  movq %rsi, %rax
  movq %rdi, %r11
  movq %rdx, %rdi
  movq %rcx, %rsi
  movq %r8, %rdx
  movq %r9, %r10
  movq 8(%rsp), %r8
  movq 16(%rsp), %r9
ayana_wait_gate_begin:
  cmpl $2, (%r11)          /* AYANA_WAIT_KICKED */
  je ayana_wait_gate_kicked
  syscall
ayana_wait_gate_end:
  ret
ayana_wait_gate_kicked:
  movq $-513, %rax         /* -AYANA_E_RESTART */
  ret

.section .note.GNU-stack,"",@progbits
