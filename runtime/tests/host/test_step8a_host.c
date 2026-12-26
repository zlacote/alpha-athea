/*
 * Host unit & integration test suite for Milestone 3, Step 8a (section 4.8)
 * plus Milestone 2 hardening regressions (hl_recount_store post-flock &
 * incomplete-walk preservation).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "ayana/abi.h"
#include "ayana/dispatch.h"
#include "ayana/keeper_ipc.h"
#include "ayana/patch.h"
#include "ayana/stacks.h"
#include "ayana/engine_min.h"

static int g_checks = 0;
static int g_failures = 0;

static void check(const char *label, int cond) {
  g_checks++;
  if (!cond) {
    if (g_failures < 25) fprintf(stderr, "  FAIL %s\n", label);
    g_failures++;
  }
}

static long host_gate(long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
  long r = syscall(nr, a0, a1, a2, a3, a4, a5);
  return (r == -1) ? -errno : r;
}

static struct ayana_header_page g_bell_hdr;
static uint64_t g_bell_winners = 0;
static uint64_t g_bell_cb_calls = 0;
static void doorbell_test_cb(uint64_t w, void *ctx) {
  (void)ctx;
  if (w == AYANA_DOORBELL_PAGEOUT) __atomic_fetch_add(&g_bell_cb_calls, 1ULL, __ATOMIC_RELAXED);
}
static pthread_barrier_t g_bar;

static void *doorbell_racer(void *arg) {
  (void)arg;
  pthread_barrier_wait(&g_bar);
  uint64_t w = ayana_doorbell_handle(&g_bell_hdr, doorbell_test_cb, NULL);
  if (w == AYANA_DOORBELL_PAGEOUT) {
    __atomic_fetch_add(&g_bell_winners, 1ULL, __ATOMIC_RELAXED);
  }
  return NULL;
}

static struct ayana_patch_table *g_host_restore_pt = NULL;
static long g_host_restore_ps = 4096;

static long host_mremap_gate(long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
  long host_nr = (nr == 216) ? __NR_mremap : nr;
  long r = syscall(host_nr, a0, a1, a2, a3, a4, a5);
  return (r == -1) ? -errno : r;
}

static int host_patch_write_cb(uint64_t page_addr, uint64_t page_size,
                               uint64_t page_off, const void *bytes,
                               uint32_t len, void *ctx) {
  (void)ctx;
  if (mprotect((void *)(uintptr_t)page_addr, (size_t)page_size, PROT_READ | PROT_WRITE) != 0) {
    return -ENOMEM;
  }
  memcpy((uint8_t *)(uintptr_t)page_addr + page_off, bytes, len);
  if (mprotect((void *)(uintptr_t)page_addr, (size_t)page_size, PROT_READ | PROT_EXEC) != 0) {
    return -ENOMEM;
  }
  return 0;
}

static int host_patch_restore_range(uint64_t addr, uint64_t len) {
  if (!g_host_restore_pt || len == 0ULL) return 0;
  return ayana_patch_restore_range(g_host_restore_pt, addr, len,
                                   (uint64_t)g_host_restore_ps,
                                   host_patch_write_cb, NULL);
}

int main(void) {
  alarm(30);

  /* 1. AArch64 svc #0 recognition & +/-128 MB branch encoding. */
  check("patch: recognizes 0xd4000001 as svc #0",
        ayana_patch_is_svc0(0xd4000001u) == 1 && ayana_patch_is_svc0(0xd503201fu) == 0);

  uint32_t insn = 0u;
  check("patch: encodes forward +16 B branch",
        ayana_patch_encode_b(0x100000ULL, 0x100010ULL, &insn) == 0 && insn == 0x14000004u);
  check("patch: encodes backward -16 B branch",
        ayana_patch_encode_b(0x100010ULL, 0x100000ULL, &insn) == 0 && insn == 0x17fffffcu);
  check("patch: rejects out-of-range +128 MB branch",
        ayana_patch_encode_b(0x100000ULL, 0x100000ULL + (128ULL << 20), &insn) == -34);
  check("patch: accepts max backward -128 MB branch",
        ayana_patch_encode_b(0x20000000ULL, 0x20000000ULL - (128ULL << 20), &insn) == 0 &&
        insn == 0x16000000u);

  /* 2. Exact 16-instruction (64-byte) stub emitter invariants. */
  uint32_t stub[AYANA_PATCH_STUB_INSNS];
  uint64_t site_pc = 0x5500010000ULL;
  uint64_t stub_pc = 0x5500100000ULL;
  int erc = ayana_patch_emit_stub(stub_pc, site_pc, stub);
  uint32_t expected_b = 0u;
  ayana_patch_encode_b(stub_pc + 60ULL, site_pc + 4ULL, &expected_b);
  check("patch: 16-insn stub encodes header addr 0x7f00800000, dispatch load, blr x17, and b site+4",
        erc == 0 &&
        stub[0] == 0xd10283ffu &&
        stub[3] == (0xd2a00010u | (0x0080u << 5)) &&
        stub[4] == (0xf2c00010u | (0x007fu << 5)) &&
        stub[5] == 0xd349fd1eu &&
        stub[7] == 0xf9400611u &&
        stub[10] == 0xf9401a11u &&
        stub[11] == 0xd63f0220u &&
        stub[14] == 0x910283ffu &&
        stub[15] == expected_b);

  /* 3. Stub block allocation, nearest-block selection, reverse stub->site lookup, retirement. */
  struct ayana_patch_table pt;
  ayana_patch_table_init(&pt);
  int b0 = ayana_patch_add_block(&pt, 0x5500100000ULL, 4096ULL, 0x5500000000ULL, 0x100000ULL);
  int b1 = ayana_patch_add_block(&pt, 0x5510000000ULL, 4096ULL, 0x5500000000ULL, 0x10000000ULL);
  uint64_t got_stub = 0ULL;
  uint32_t got_br = 0u;
  int s0 = ayana_patch_alloc_site(&pt, 0x5500010000ULL, &got_stub, &got_br, stub);
  int s0_dup = ayana_patch_alloc_site(&pt, 0x5500010000ULL, &got_stub, &got_br, stub);
  uint64_t rev_site = 0ULL;
  int rev_ret = -1;
  int found_mid = ayana_patch_stub_to_site(&pt, got_stub + 28ULL, &rev_site, &rev_ret);
  check("patch_tbl: allocates in nearest block, deduplicates site, reverses mid-stub PC",
        b0 == 0 && b1 == 1 && s0 >= 0 && s0_dup == s0 &&
        got_stub == 0x5500100000ULL && found_mid == 1 && rev_site == 0x5500010000ULL && rev_ret == 0);

  struct ayana_header_page hdr;
  memset(&hdr, 0, sizeof(hdr));
  check("patch_tbl: overlap check strips arm64 TBI tag",
        ayana_patch_overlaps_block(&pt, 0xb400005500100000ULL, 4096ULL) == 1);
  int ret_n = ayana_patch_retire_range(&pt, &hdr, 0x5500100000ULL, 4096ULL);
  ayana_patch_stub_to_site(&pt, got_stub + 44ULL, &rev_site, &rev_ret);
  check("patch_tbl: retire marks block retired, bumps hdr->retired_blocks, skips overlap",
        ret_n == 1 && hdr.retired_blocks == 1ULL && rev_ret == 1 &&
        ayana_patch_overlaps_block(&pt, 0x5500100000ULL, 4096ULL) == 0);
  int b2 = ayana_patch_add_block(&pt, 0x5500200000ULL, 4096ULL, 0x5500000000ULL, 0x200000ULL);
  int s0_re = ayana_patch_alloc_site(&pt, 0x5500010000ULL, &got_stub, &got_br, stub);
  check("patch_tbl: re-allocating retired site reuses existing slot without leaking count",
        b2 >= 0 && s0_re == s0 && pt.site_count == 1u && got_stub == 0x5500200000ULL);

  /* 4. Doorbell: 8 threads race consume(), exactly ONE claims AYANA_DOORBELL_PAGEOUT. */
  memset(&g_bell_hdr, 0, sizeof(g_bell_hdr));
  g_bell_hdr.own_dispatch_table = 0x7f00808000ULL;
  g_bell_hdr.dispatch_table = 0x7f00808000ULL;
  ayana_doorbell_arm(&g_bell_hdr, AYANA_DOORBELL_PAGEOUT, 0x7f0080c000ULL);
  int armed_ok = (g_bell_hdr.dispatch_table == 0x7f0080c000ULL &&
                  g_bell_hdr.doorbell_work == AYANA_DOORBELL_PAGEOUT);
  g_bell_winners = 0;
  g_bell_cb_calls = 0;
  pthread_barrier_init(&g_bar, NULL, 8);
  pthread_t ths[8];
  for (int i = 0; i < 8; i++) pthread_create(&ths[i], NULL, doorbell_racer, NULL);
  for (int i = 0; i < 8; i++) pthread_join(ths[i], NULL);
  pthread_barrier_destroy(&g_bar);
  check("doorbell: 8 concurrent threads -> exactly 1 winner & dispatch_table restored",
        armed_ok && g_bell_winners == 1ULL && g_bell_cb_calls == 1ULL &&
        g_bell_hdr.dispatch_table == 0x7f00808000ULL && g_bell_hdr.doorbell_work == 0ULL);

  /* 5. Keeper integration: AYANA_KOP_PATCH_LEARN + post-flock incomplete-walk HL safety. */
  char tmpdir[] = "/tmp/ayana-step8a-XXXXXX";
  check("step8a: mkdtemp", mkdtemp(tmpdir) != NULL);

  char d_ay[256], d_hl[280], f_keep[320], d_unr[280];
  snprintf(d_ay, sizeof(d_ay), "%s/.ayana", tmpdir);
  snprintf(d_hl, sizeof(d_hl), "%s/.ayana/hl", tmpdir);
  snprintf(f_keep, sizeof(f_keep), "%s/0001_00000001", d_hl);
  snprintf(d_unr, sizeof(d_unr), "%s/unreadable_dir", tmpdir);
  mkdir(d_ay, 0700);
  mkdir(d_hl, 0700);
  int kf = open(f_keep, O_CREAT | O_RDWR, 0600);
  if (kf >= 0) { ssize_t w = write(kf, "keep", 4); (void)w; close(kf); }
  mkdir(d_unr, 0000);

  char lock_p[256], state_p[256], sock_p[108];
  snprintf(lock_p, sizeof(lock_p), "%s/keeper.lock", tmpdir);
  snprintf(state_p, sizeof(state_p), "%s/state", tmpdir);
  snprintf(sock_p, sizeof(sock_p), "/tmp/ayana-s8a-%d.sock", (int)getpid());
  unlink(sock_p);

  pid_t kp = fork();
  if (kp == 0) {
    execl("./build/bin/ayana-keeper", "ayana-keeper",
          "--lock", lock_p, "--state", state_p, "--sock", sock_p,
          "--root", tmpdir, "--container-id", "9", (char *)NULL);
    _exit(127);
  }

  struct ayana_keeper_conn kc;
  ayana_keeper_conn_init(&kc);
  struct ayana_keeper_syscalls knrs = { __NR_socket, __NR_connect, __NR_sendto, __NR_recvfrom, __NR_close };
  struct ayana_keeper_msg_syscalls mnrs = { __NR_sendmsg, __NR_recvmsg };
  int conn_ok = 0;
  for (int w = 0; w < 60; w++) {
    if (ayana_keeper_conn_connect(&kc, sock_p, (uint32_t)strlen(sock_p), host_gate, &knrs) == 0) {
      conn_ok = 1;
      break;
    }
    usleep(25000);
  }

  struct stat st_k;
  int preserved = 1;
  for (int rw = 0; rw < 25; rw++) {
    preserved = (lstat(f_keep, &st_k) == 0);
    if (geteuid() == 0 && !preserved) break;
    usleep(20000);
  }
  if (geteuid() == 0) {
    check("hl_recount (root): complete walk cleans genuine orphan entry", conn_ok && !preserved);
    char tmp_nr[] = "/tmp/ayana-hl-nr-XXXXXX";
    int nr_preserved = 0;
    if (mkdtemp(tmp_nr) != NULL) {
      if (chown(tmp_nr, 65534, 65534) == 0 && chmod(tmp_nr, 0755) == 0) {
        char nr_ay[256], nr_hl[280], nr_fk[320], nr_unr[280], nr_lk[280], nr_st[280], nr_sk[108];
        snprintf(nr_ay, sizeof(nr_ay), "%s/.ayana", tmp_nr);
        snprintf(nr_hl, sizeof(nr_hl), "%s/.ayana/hl", tmp_nr);
        snprintf(nr_fk, sizeof(nr_fk), "%s/0001_00000001", nr_hl);
        snprintf(nr_unr, sizeof(nr_unr), "%s/unreadable_dir", tmp_nr);
        snprintf(nr_lk, sizeof(nr_lk), "%s/keeper.lock", tmp_nr);
        snprintf(nr_st, sizeof(nr_st), "%s/state", tmp_nr);
        snprintf(nr_sk, sizeof(nr_sk), "/tmp/ayana-hlnr-%d.sock", (int)getpid());
        unlink(nr_sk);
        int ch_ok = (mkdir(nr_ay, 0700) == 0 && chown(nr_ay, 65534, 65534) == 0 &&
                     mkdir(nr_hl, 0700) == 0 && chown(nr_hl, 65534, 65534) == 0);
        int fkf = open(nr_fk, O_CREAT | O_RDWR, 0600);
        if (fkf >= 0) {
          ssize_t w = write(fkf, "keep", 4);
          close(fkf);
          if (w != 4 || chown(nr_fk, 65534, 65534) != 0) ch_ok = 0;
        } else { ch_ok = 0; }
        if (mkdir(nr_unr, 0000) != 0 || chown(nr_unr, 65534, 65534) != 0) ch_ok = 0;
        (void)ch_ok;
        pid_t k_nr = fork();
        if (k_nr == 0) {
          if (setgid(65534) != 0 || setuid(65534) != 0) _exit(126);
          execl("./build/bin/ayana-keeper", "ayana-keeper",
                "--lock", nr_lk, "--state", nr_st, "--sock", nr_sk,
                "--root", tmp_nr, "--container-id", "10", (char *)NULL);
          _exit(127);
        }
        struct ayana_keeper_conn knr_c;
        ayana_keeper_conn_init(&knr_c);
        int nr_conn = 0;
        for (int w = 0; w < 60; w++) {
          if (ayana_keeper_conn_connect(&knr_c, nr_sk, (uint32_t)strlen(nr_sk), host_gate, &knrs) == 0) {
            nr_conn = 1; break;
          }
          usleep(20000);
        }
        usleep(120000);
        struct stat st_nr;
        nr_preserved = (nr_conn && lstat(nr_fk, &st_nr) == 0);
        ayana_keeper_conn_close(&knr_c, host_gate, __NR_close);
        if (k_nr > 0) { kill(k_nr, SIGTERM); waitpid(k_nr, NULL, 0); }
        chmod(nr_unr, 0700); rmdir(nr_unr); unlink(nr_fk); rmdir(nr_hl); rmdir(nr_ay);
        unlink(nr_sk); unlink(nr_lk); unlink(nr_st); rmdir(tmp_nr);
      }
    }
    check("hl_recount (chmod 0000): incomplete walk never unlinks store entry", nr_preserved);
  } else {
    check("hl_recount (chmod 0000): incomplete walk never unlinks store entry", conn_ok && preserved);
    printf("  hl_recount (root): SKIP (geteuid != 0; complete-walk orphan cleanup requires root)\n");
  }

  struct ayana_keeper_req req;
  struct ayana_keeper_rep rep;
  uint64_t ctime_s = 1766200000ULL;
  memset(&req, 0, sizeof(req));
  req.op = AYANA_KOP_PATCH_LEARN;
  req.arg0 = 0xfd01ULL;
  req.arg1 = 12345ULL;
  req.arg2 = 65536ULL;
  req.arg3 = 0x1040ULL;
  long lr1 = ayana_keeper_conn_rpc_io(&kc, &req, &ctime_s, sizeof(ctime_s), &rep,
                                      NULL, 0u, NULL, NULL, host_gate, &mnrs);
  uint64_t c1 = rep.val0;
  long lr1_dup = ayana_keeper_conn_rpc_io(&kc, &req, &ctime_s, sizeof(ctime_s), &rep,
                                          NULL, 0u, NULL, NULL, host_gate, &mnrs);
  uint64_t c1_dup = rep.val0;
  req.arg3 = 0x2080ULL;
  long lr2 = ayana_keeper_conn_rpc_io(&kc, &req, &ctime_s, sizeof(ctime_s), &rep,
                                      NULL, 0u, NULL, NULL, host_gate, &mnrs);
  uint64_t c2 = rep.val0;

  char cfile[360];
  snprintf(cfile, sizeof(cfile), "%s/.ayana/cache/fd01_3039_10000_%llx.sites",
           tmpdir, (unsigned long long)ctime_s);
  struct stat st_cf;
  check("code_cache: AYANA_KOP_PATCH_LEARN persists & deduplicates sites atomically",
        conn_ok && lr1 == 0 && c1 == 1ULL && lr1_dup == 0 && c1_dup == 1ULL &&
        lr2 == 0 && c2 == 2ULL && stat(cfile, &st_cf) == 0 && st_cf.st_size == 48 + 16);

  unlink(cfile);
  char d_cc_chk[280];
  snprintf(d_cc_chk, sizeof(d_cc_chk), "%s/.ayana/cache", tmpdir);
  rmdir(d_cc_chk);
  int sl_rc = symlink("/tmp", d_cc_chk);
  long lr_eloop = (sl_rc == 0)
                      ? ayana_keeper_conn_rpc_io(&kc, &req, &ctime_s, sizeof(ctime_s), &rep,
                                                 NULL, 0u, NULL, NULL, host_gate, &mnrs)
                      : -1L;
  unlink(d_cc_chk);
  check("code_cache: symlinked /.ayana/cache rejected with -ELOOP", lr_eloop == -ELOOP);

  ayana_keeper_conn_close(&kc, host_gate, __NR_close);
  if (kp > 0) { kill(kp, SIGTERM); waitpid(kp, NULL, 0); }
  chmod(d_unr, 0700);
  rmdir(d_unr);
  unlink(cfile);
  char d_cc[280];
  snprintf(d_cc, sizeof(d_cc), "%s/.ayana/cache", tmpdir);
  rmdir(d_cc);
  unlink(f_keep);
  rmdir(d_hl);
  rmdir(d_ay);
  unlink(sock_p);
  unlink(lock_p);
  unlink(state_p);
  rmdir(tmpdir);

  /* 6. Strict ayana_stacks_find_by_tid returns NULL for unknown tid (no cross-thread fallback). */
  void *sp_mem = mmap(NULL, AYANA_SLOT_STRIDE * 2u, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (sp_mem != MAP_FAILED) {
    uint64_t aligned_base = ((uint64_t)(uintptr_t)sp_mem + AYANA_SLOT_STRIDE - 1ULL) & ~(AYANA_SLOT_STRIDE - 1ULL);
    struct ayana_stack_pool sp;
    struct ayana_alloc_pool ap;
    uint8_t ap_buf[4096];
    ayana_alloc_pool_init(&ap, ap_buf, sizeof(ap_buf));
    int sir = ayana_stacks_init(&sp, aligned_base, AYANA_SLOT_STRIDE, NULL, &ap);
    struct ayana_thread_slot *sl0 = (sir == 0) ? ayana_stacks_alloc(&sp) : NULL;
    if (sl0) sl0->thread.tid_real = 4242u;
    check("stacks: find_by_tid matches exact tid and returns NULL on unknown tid",
          sir == 0 && sl0 != NULL &&
          ayana_stacks_find_by_tid(&sp, 4242u) == sl0 &&
          ayana_stacks_find_by_tid(&sp, 9999u) == NULL);
    munmap(sp_mem, AYANA_SLOT_STRIDE * 2u);
  }

  /* 7. Double-mapped memfd RO/RW dispatch alias: RO view stays permanently
   *    PROT_READ while engine condition transitions update through RW alias. */
  {
    int mfd = (int)syscall(__NR_memfd_create, "ayana-disp-t", 1u /* MFD_CLOEXEC */);
    long ps = sysconf(_SC_PAGESIZE);
    if (ps < 4096) ps = 4096;
    int alias_ok = 0;
    if (mfd >= 0 && ftruncate(mfd, (off_t)ps) == 0) {
      uint64_t *rw_tbl = (uint64_t *)mmap(NULL, (size_t)ps, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
      uint64_t *ro_tbl = (uint64_t *)mmap(NULL, (size_t)ps, PROT_READ, MAP_SHARED, mfd, 0);
      close(mfd);
      if (rw_tbl != MAP_FAILED && ro_tbl != MAP_FAILED) {
        struct ayana_dispatch_targets tgts = { 0x1010ULL, 0x2020ULL, 0x3030ULL, 0x4040ULL, 0x5050ULL, 0x6060ULL };
        ayana_dispatch_fill(rw_tbl, 0u, NULL, &tgts);
        uint64_t before_ro = ro_tbl[63 /* read */];
        ayana_dispatch_update(rw_tbl, 0u, AYANA_COND_VFD, NULL, &tgts);
        uint64_t after_ro = ro_tbl[63 /* read */];
        alias_ok = (before_ro == 0x1010ULL && after_ro == 0x5050ULL);
      }
      if (rw_tbl != MAP_FAILED) munmap(rw_tbl, (size_t)ps);
      if (ro_tbl != MAP_FAILED) munmap(ro_tbl, (size_t)ps);
    }
    check("dispatch_alias: memfd RO view reflects RW updates with zero mprotect", alias_ok);
  }

  /* 8. Step 8b: ayana_patch_can_patch_nr policy + live W^X atomic mremap page swap. */
  {
    int pol_ok = (ayana_patch_can_patch_nr(63 /* read */) == 1 &&
                  ayana_patch_can_patch_nr(172 /* getpid */) == 1 &&
                  ayana_patch_can_patch_nr(56 /* openat */) == 1 &&
                  ayana_patch_can_patch_nr(220 /* clone */) == 0 &&
                  ayana_patch_can_patch_nr(435 /* clone3 */) == 0 &&
                  ayana_patch_can_patch_nr(221 /* execve */) == 0 &&
                  ayana_patch_can_patch_nr(93 /* exit */) == 0 &&
                  ayana_patch_can_patch_nr(135 /* rt_sigprocmask */) == 1 &&
                  ayana_patch_can_patch_nr(133 /* rt_sigsuspend */) == 0 &&
                  ayana_patch_can_patch_nr(139 /* rt_sigreturn */) == 0);
    check("step8b: ayana_patch_can_patch_nr permits normal syscalls & blocks clone/exec/exit/sigreturn", pol_ok);

    /* Live W^X atomic page swap via mremap(MREMAP_MAYMOVE | MREMAP_FIXED). */
    long ps = sysconf(_SC_PAGESIZE);
    if (ps < 4096) ps = 4096;
    void *orig_pg = mmap(NULL, (size_t)ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    int swap_ok = 0;
    if (orig_pg != MAP_FAILED) {
      uint32_t *w_orig = (uint32_t *)orig_pg;
      w_orig[16] = AYANA_AARCH64_SVC0_INSN;
      if (mprotect(orig_pg, (size_t)ps, PROT_READ | PROT_EXEC) == 0) {
        void *tmp_pg = mmap(NULL, (size_t)ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (tmp_pg != MAP_FAILED) {
          memcpy(tmp_pg, orig_pg, (size_t)ps);
          ((uint32_t *)tmp_pg)[16] = 0x14000010u; /* b +64 */
          if (mprotect(tmp_pg, (size_t)ps, PROT_READ | PROT_EXEC) == 0) {
            void *mr = mremap(tmp_pg, (size_t)ps, (size_t)ps, MREMAP_MAYMOVE | MREMAP_FIXED, orig_pg);
            if (mr == orig_pg) {
              swap_ok = (((uint32_t *)orig_pg)[16] == 0x14000010u);
            } else {
              munmap(tmp_pg, (size_t)ps);
            }
          } else {
            munmap(tmp_pg, (size_t)ps);
          }
        }
      }
      munmap(orig_pg, (size_t)ps);
    }
    check("step8b: live strict W^X mremap(MREMAP_FIXED) atomically swaps executable page", swap_ok);

    /* engine_min stub block invisibility: mprotect->-ENOMEM, munmap->0, MAP_FIXED->retire. */
    struct ayana_patch_table ept;
    ayana_patch_table_init(&ept);
    ayana_patch_add_block(&ept, 0x5500500000ULL, 65536ULL, 0x5500400000ULL, 65536ULL);
    struct ayana_header_page ehdr;
    memset(&ehdr, 0, sizeof(ehdr));
    struct ayana_alloc_pool eap;
    struct ayana_arena ear;
    static uint8_t eap_mem[524288];
    ayana_alloc_pool_init(&eap, eap_mem, sizeof(eap_mem));
    ayana_arena_init(&ear, &eap);
    struct ayana_runtime_ops eops = { host_gate, NULL, NULL, NULL, NULL };
    struct ayana_thread et;
    memset(&et, 0, sizeof(et));
    et.ops = &eops;
    et.header = &ehdr;
    et.arena = &ear;
    et.page_size = (uint32_t)ps;
    struct ayana_min_setup_cfg ecfg;
    memset(&ecfg, 0, sizeof(ecfg));
    ecfg.pool = &eap;
    ecfg.arena = &ear;
    ecfg.patch_table = &ept;
    ayana_min_engine_setup(&et, &ecfg);
    long a_mp[6] = { (long)0x5500500000ULL, 4096, PROT_READ, 0, 0, 0 };
    long a_mu[6] = { (long)0x5500500000ULL, 4096, 0, 0, 0, 0 };
    long r_mp = ayana_engine_syscall(&et, 226 /* mprotect */, a_mp, 0);
    long r_mu = ayana_engine_syscall(&et, 215 /* munmap */, a_mu, 0);
    check("step8b: engine hides stub block from guest mprotect (-ENOMEM) and munmap (0)",
          r_mp == -ENOMEM && r_mu == 0 && ayana_patch_overlaps_block(&ept, 0x5500500000ULL, 4096ULL) == 1);
    /* 9. Step 8b-fix: patched-page origin cache + unpatchable cache + untrack_range. */
    ayana_patch_record_page(&ept, 0x5500401000ULL, 0x5500400000ULL, 0x5500420000ULL,
                            0x1000ULL, 9999ULL, 8u, 1u, 131072ULL, 1700000000ULL, 1u);
    struct ayana_patched_page pp;
    int got_pp = ayana_patch_find_page(&ept, 0x5500401000ULL, &pp);
    ayana_patch_mark_unpatchable(&ept, 0x5500401200ULL);
    int is_unp = ayana_patch_is_unpatchable(&ept, 0x5500401200ULL);
    ayana_patch_untrack_range(&ept, 0x5500400000ULL, 0x20000ULL);
    int cleared_ok = (ayana_patch_find_page(&ept, 0x5500401000ULL, NULL) == 0 &&
                      ayana_patch_is_unpatchable(&ept, 0x5500401200ULL) == 0);
    check("step8b: patched_page origin cache, unpatchable cache, and untrack_range",
          got_pp == 1 && pp.ino == 9999ULL && pp.vma_start == 0x5500400000ULL &&
          is_unp == 1 && cleared_ok == 1);

    /* 10. BTI-safe retry tail preserves x16/x17/x30 and branches directly to site_pc. */
    uint64_t retry_pc = 0ULL;
    uint32_t rinsns[AYANA_PATCH_STUB_INSNS];
    uint32_t want_b = 0u;
    int rrc = ayana_patch_alloc_retry_tail(&ept, 0x5500401040ULL, &retry_pc, rinsns);
    int brc2 = (rrc == 0) ? ayana_patch_encode_b(retry_pc + 16ULL, 0x5500401040ULL, &want_b) : -1;
    check("step8b: retry_tail emits bti c + x16/x17/x30 restore + direct b <site_pc>",
          rrc == 0 && brc2 == 0 &&
          rinsns[0] == 0xd503245fu && rinsns[1] == 0xa94047f0u &&
          rinsns[2] == 0xf9400bfeu && rinsns[3] == 0x910283ffu &&
          rinsns[4] == want_b);

    /* 11. engine_min NR_MREMAP: protects stub block, untracks old & MREMAP_FIXED dst,
     *     and retires stub block when overwritten by MREMAP_FIXED. */
    ayana_patch_record_page(&ept, 0x5500402000ULL, 0x5500400000ULL, 0x5500420000ULL,
                            0x2000ULL, 7777ULL, 8u, 1u, 131072ULL, 1700000001ULL, 1u);
    ayana_patch_record_page(&ept, 0x5500408000ULL, 0x5500400000ULL, 0x5500420000ULL,
                            0x8000ULL, 7778ULL, 8u, 1u, 131072ULL, 1700000002ULL, 1u);
    long a_mr_blk[6] = { (long)0x5500500000ULL, 4096, 4096, 0, 0, 0 };
    long r_mr_blk = ayana_engine_syscall(&et, 216 /* mremap */, a_mr_blk, 0);
    long a_mr_mov[6] = { (long)0x5500402000ULL, 4096, 4096, 3 /* MAYMOVE|FIXED */, (long)0x5500408000ULL, 0 };
    (void)ayana_engine_syscall(&et, 216 /* mremap */, a_mr_mov, 0);
    int mr_untracked = (ayana_patch_find_page(&ept, 0x5500402000ULL, NULL) == 0 &&
                        ayana_patch_find_page(&ept, 0x5500408000ULL, NULL) == 0);
    long a_mr_ret[6] = { (long)0x5500404000ULL, 4096, 4096, 3 /* MAYMOVE|FIXED */, (long)0x5500500000ULL, 0 };
    (void)ayana_engine_syscall(&et, 216 /* mremap */, a_mr_ret, 0);
    int mr_retired = (ayana_patch_overlaps_block(&ept, 0x5500500000ULL, 4096ULL) == 0 &&
                      ehdr.retired_blocks >= 1ULL);
    check("step8b: engine NR_MREMAP guards stub block, untracks src/dst pages, and retires on FIXED",
          r_mr_blk == -ENOMEM && mr_untracked == 1 && mr_retired == 1);

    /* 12. Live mremap of a page containing a patched site restores svc #0 BEFORE move,
     *     and fail-closed -ENOMEM triggers when no restore callback is wired. */
    void *code_pg = mmap(NULL, (size_t)ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    void *dst_pg  = mmap(NULL, (size_t)ps, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    int live_restore_ok = 0;
    int fail_closed_ok = 0;
    if (code_pg != MAP_FAILED && dst_pg != MAP_FAILED) {
      uint64_t code_va = (uint64_t)(uintptr_t)code_pg;
      uint64_t site_va = code_va + 64ULL;
      static struct ayana_patch_table rpt;
      ayana_patch_table_init(&rpt);
      ayana_patch_add_block(&rpt, code_va + (uint64_t)ps * 4ULL, 65536ULL, code_va, (uint64_t)ps);
      uint64_t spc_out = 0ULL;
      uint32_t br_out = 0u;
      uint32_t si_out[AYANA_PATCH_STUB_INSNS];
      int s_i = ayana_patch_alloc_site(&rpt, site_va, &spc_out, &br_out, si_out);
      ((uint32_t *)code_pg)[16] = br_out; /* simulate live patched branch */
      mprotect(code_pg, (size_t)ps, PROT_READ | PROT_EXEC);

      /* First: fail-closed -ENOMEM when patch_restore_range == NULL. */
      struct ayana_thread et_fc;
      memset(&et_fc, 0, sizeof(et_fc));
      struct ayana_runtime_ops eops_mr = { host_mremap_gate, NULL, NULL, NULL, NULL };
      et_fc.ops = &eops_mr; et_fc.header = &ehdr; et_fc.arena = &ear; et_fc.page_size = (uint32_t)ps;
      struct ayana_min_setup_cfg ecfg_fc;
      memset(&ecfg_fc, 0, sizeof(ecfg_fc));
      ecfg_fc.pool = &eap; ecfg_fc.arena = &ear; ecfg_fc.patch_table = &rpt;
      ecfg_fc.patch_restore_range = NULL;
      ayana_min_engine_setup(&et_fc, &ecfg_fc);
      long a_fc[6] = { (long)code_va, ps, ps, MREMAP_MAYMOVE | MREMAP_FIXED, (long)(uintptr_t)dst_pg, 0 };
      long r_fc = ayana_engine_syscall(&et_fc, 216 /* mremap */, a_fc, 0);
      fail_closed_ok = (s_i >= 0 && r_fc == -ENOMEM && ((uint32_t *)code_pg)[16] == br_out);

      /* Second: wired patch_restore_range restores svc #0 BEFORE mremap moves the page! */
      g_host_restore_pt = &rpt;
      g_host_restore_ps = ps;
      ecfg_fc.patch_restore_range = host_patch_restore_range;
      ayana_min_engine_setup(&et_fc, &ecfg_fc);
      long r_mv = ayana_engine_syscall(&et_fc, 216 /* mremap */, a_fc, 0);
      if (r_mv == (long)(uintptr_t)dst_pg) {
        live_restore_ok = (((uint32_t *)dst_pg)[16] == AYANA_AARCH64_SVC0_INSN &&
                           ayana_patch_has_site_in_range(&rpt, code_va, (uint64_t)ps) == 0);
      }
      g_host_restore_pt = NULL;

      /* Also check ayana_patch_rollback_last_slot reclaims a failed retry slot. */
      uint32_t used_before = rpt.blocks[0].used_stubs;
      uint64_t tmp_rpc = 0ULL;
      int rr_ok = ayana_patch_alloc_retry_tail(&rpt, site_va, &tmp_rpc, si_out);
      ayana_patch_rollback_last_slot(&rpt, tmp_rpc);
      if (rr_ok != 0 || rpt.blocks[0].used_stubs != used_before) {
        live_restore_ok = 0;
      }
    }
    if (dst_pg != MAP_FAILED) munmap(dst_pg, (size_t)ps);
    if (code_pg != MAP_FAILED) munmap(code_pg, (size_t)ps);
    check("step8c: NR_MREMAP fails closed without restore_cb and restores svc #0 before move with cb + slot rollback",
          fail_closed_ok == 1 && live_restore_ok == 1);
  }

  printf("  step8a_host: %d checks, %d failures\n", g_checks, g_failures);
  printf("test_step8a_host: %s\n", g_failures == 0 ? "OK" : "FAIL");
  return g_failures == 0 ? 0 : 1;
}
