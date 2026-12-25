/*
 * Round B host test suite covering Units 6 and 7.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "ayana/abi.h"
#include "ayana/alloc.h"
#include "ayana/keeper_ipc.h"
#include "ayana/patch.h"
#include "ayana/stacks.h"

static int g_checks = 0;
static int g_failures = 0;

static void check(const char *name, int cond) {
  g_checks++;
  if (!cond) {
    g_failures++;
    fprintf(stderr, "  FAIL %s\n", name);
  }
}

static long raw_host_gate(long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
  long r = syscall(nr, a0, a1, a2, a3, a4, a5);
  return (r == -1) ? -errno : r;
}

static void test_unit6_arena_reclamation(void) {
  const uint64_t pool_sz = 4ULL * 1024ULL * 1024ULL;
  void *pool_mem = mmap(NULL, (size_t)pool_sz, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  check("u6: mmap 4 MB pool", pool_mem != MAP_FAILED);
  if (pool_mem == MAP_FAILED) return;

  struct ayana_alloc_pool pool;
  ayana_alloc_pool_init(&pool, pool_mem, pool_sz);

  const uint64_t sp_raw_sz = AYANA_SLOT_STRIDE * 5ULL;
  void *sp_mem = mmap(NULL, (size_t)sp_raw_sz, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  check("u6: mmap stack pool", sp_mem != MAP_FAILED);
  if (sp_mem == MAP_FAILED) { munmap(pool_mem, (size_t)pool_sz); return; }

  uint64_t aligned_sp = ((uint64_t)(uintptr_t)sp_mem + AYANA_SLOT_STRIDE - 1ULL) &
                        ~(AYANA_SLOT_STRIDE - 1ULL);
  struct ayana_stack_pool sp;
  check("u6: stacks_init", ayana_stacks_init(&sp, aligned_sp, AYANA_SLOT_STRIDE * 4ULL, NULL, &pool) == 0);

  int alloc_ok = 1;
  uint64_t bump_after_warmup = 0ULL;
  for (int iter = 0; iter < 10000; iter++) {
    struct ayana_thread_slot *slot = ayana_stacks_alloc(&sp);
    if (!slot) { alloc_ok = 0; break; }
    for (int j = 0; j < 20; j++) {
      void *sm = ayana_arena_alloc(&slot->arena, 4000u);
      if (!sm) { alloc_ok = 0; break; }
      ((uint8_t *)sm)[0] = (uint8_t)(iter & 0xff);
    }
    void *lg1 = ayana_arena_alloc(&slot->arena, 12000u);
    void *lg2 = ayana_arena_alloc(&slot->arena, 30000u);
    if (!lg1 || !lg2) { alloc_ok = 0; break; }
    ((uint8_t *)lg1)[0] = 0x5a;
    ((uint8_t *)lg2)[0] = 0xa5;
    ayana_arena_free(&slot->arena, lg1, 12000u);
    ayana_arena_free(&slot->arena, lg2, 30000u);
    ayana_stacks_free(&sp, slot);
    if (iter == 10) {
      bump_after_warmup = __atomic_load_n(&pool.bump, __ATOMIC_ACQUIRE);
    }
  }
  uint64_t bump_final = __atomic_load_n(&pool.bump, __ATOMIC_ACQUIRE);
  check("u6: 10,000 thread create/exit cycles succeed with zero OOM and bounded flat arena bump",
        alloc_ok && bump_after_warmup > 0ULL && bump_final == bump_after_warmup &&
        bump_final <= 512ULL * 1024ULL &&
        pool.slabs_reused >= 19000ULL && pool.large_reused >= 19000ULL);

  /* A vfork child that becomes another program leaves its blocks behind: the slot gives them back. */
  uint64_t left_ok = 1u;
  for (int iter = 0; iter < 5000; iter++) {
    struct ayana_thread_slot *slot = ayana_stacks_alloc(&sp);
    uint8_t *a = slot ? (uint8_t *)ayana_arena_alloc(&slot->arena, 200000u) : NULL;
    uint8_t *b = slot ? (uint8_t *)ayana_arena_alloc(&slot->arena, 9000u) : NULL;
    if (!a || !b) { left_ok = 0u; break; }
    a[0] = a[199999] = b[0] = b[8999] = 1u;
    ayana_stacks_free(&sp, slot);
  }
  check("u6: 5,000 threads that free no large block of theirs do not use up the pool", left_ok);

  pool.lock = 1u;
  ayana_alloc_pool_post_fork(&pool);
  uint8_t *post_s = ayana_alloc_pool_get_slab(&pool);
  check("u6: alloc_pool_post_fork unlocks and safely serves new slabs",
        pool.lock == 0u && post_s != NULL);

  munmap(sp_mem, (size_t)sp_raw_sz);
  munmap(pool_mem, (size_t)pool_sz);
}

struct mock_write_ctx {
  int call_count;
  int fail_on_call;
  uint64_t written_pcs[64];
  uint32_t written_words[64];
};

static int mock_patch_write_cb(uint64_t page_addr, uint64_t page_size,
                               uint64_t page_off, const void *bytes,
                               uint32_t len, void *ctx_v) {
  (void)page_size;
  struct mock_write_ctx *m = (struct mock_write_ctx *)ctx_v;
  m->call_count++;
  if (m->fail_on_call > 0 && m->call_count == m->fail_on_call) {
    return -EIO;
  }
  if (m->call_count <= 64 && len >= 4u) {
    m->written_pcs[m->call_count - 1] = page_addr + page_off;
    memcpy(&m->written_words[m->call_count - 1], bytes, 4u);
  }
  return 0;
}

static void test_unit7_real_restore_range_and_retry_fail(void) {
  static struct ayana_patch_table pt;
  ayana_patch_table_init(&pt);
  uint64_t base_va = 0x5500100000ULL;
  check("u7.1: add stub block",
        ayana_patch_add_block(&pt, base_va + 0x20000ULL, 65536ULL, base_va, 0x10000ULL) >= 0);

  int reg_ok = 1;
  for (uint32_t i = 0; i < 20u; i++) {
    uint64_t spc = 0ULL;
    uint32_t br = 0u;
    uint32_t si[AYANA_PATCH_STUB_INSNS];
    if (ayana_patch_alloc_site(&pt, base_va + (uint64_t)i * 64ULL, &spc, &br, si) < 0) {
      reg_ok = 0;
    }
  }
  struct mock_write_ctx mw;
  memset(&mw, 0, sizeof(mw));
  int r_ok = ayana_patch_restore_range(&pt, base_va, 0x2000ULL, 4096ULL, mock_patch_write_cb, &mw);
  int all_svc = (mw.call_count == 20);
  for (int i = 0; i < mw.call_count && all_svc; i++) {
    if (mw.written_words[i] != AYANA_AARCH64_SVC0_INSN) all_svc = 0;
  }
  check("u7.1: real ayana_patch_restore_range restores all 20 sites across batches & untracks",
        reg_ok && r_ok == 0 && all_svc &&
        ayana_patch_has_site_in_range(&pt, base_va, 0x2000ULL) == 0);

  uint64_t sp1 = 0ULL, sp2 = 0ULL;
  uint32_t br1 = 0u, br2 = 0u;
  uint32_t si[AYANA_PATCH_STUB_INSNS];
  int a1 = ayana_patch_alloc_site(&pt, base_va + 0x3000ULL, &sp1, &br1, si);
  int a2 = ayana_patch_alloc_site(&pt, base_va + 0x3040ULL, &sp2, &br2, si);
  memset(&mw, 0, sizeof(mw));
  mw.fail_on_call = 2;
  int r_fail = ayana_patch_restore_range(&pt, base_va + 0x3000ULL, 0x1000ULL, 4096ULL, mock_patch_write_cb, &mw);
  check("u7.1: ayana_patch_restore_range fails closed (-ENOMEM) on write_cb error",
        a1 >= 0 && a2 >= 0 && r_fail == -ENOMEM && mw.call_count == 2);

  uint64_t stub_a = 0ULL, stub_b = 0ULL, stub_c = 0ULL;
  uint32_t bra = 0u, brb = 0u, brc = 0u;
  check("u7.6: alloc 3 sites for retry failure injection",
        ayana_patch_alloc_site(&pt, base_va + 0x4000ULL, &stub_a, &bra, si) >= 0 &&
        ayana_patch_alloc_site(&pt, base_va + 0x4040ULL, &stub_b, &brb, si) >= 0 &&
        ayana_patch_alloc_site(&pt, base_va + 0x4080ULL, &stub_c, &brc, si) >= 0);

  uint32_t used_before_urc = pt.blocks[0].used_stubs;
  memset(&mw, 0, sizeof(mw));
  mw.fail_on_call = 1;
  uint64_t ret_urc = ayana_patch_unpatch_and_make_retry(&pt, stub_a + 0x20ULL, 4096ULL, mock_patch_write_cb, &mw);
  check("u7.6: unpatch_and_make_retry urc!=0 returns 0, marks unpatchable, consumes 0 slots",
        ret_urc == 0ULL && mw.call_count == 1 &&
        ayana_patch_is_unpatchable(&pt, base_va + 0x4000ULL) == 1 &&
        pt.blocks[0].used_stubs == used_before_urc);

  uint32_t used_before_rrc = pt.blocks[0].used_stubs;
  memset(&mw, 0, sizeof(mw));
  mw.fail_on_call = 2;
  uint64_t ret_rrc = ayana_patch_unpatch_and_make_retry(&pt, stub_b + 0x20ULL, 4096ULL, mock_patch_write_cb, &mw);
  check("u7.6: unpatch_and_make_retry rrc!=0 returns 0 and rolls back retry slot",
        ret_rrc == 0ULL && mw.call_count == 2 &&
        pt.blocks[0].used_stubs == used_before_rrc);

  memset(&mw, 0, sizeof(mw));
  uint64_t ret_ok = ayana_patch_unpatch_and_make_retry(&pt, stub_c + 0x20ULL, 4096ULL, mock_patch_write_cb, &mw);
  check("u7.6: unpatch_and_make_retry success returns non-zero retry_pc",
        ret_ok != 0ULL && mw.call_count == 2 &&
        pt.blocks[0].used_stubs == used_before_rrc + 1u);
}

static void test_unit7_ro_alias_sigsegv(void) {
  long ps = sysconf(_SC_PAGESIZE);
  if (ps <= 0) ps = 4096;
  int mfd = (int)syscall(__NR_memfd_create, "ayana-ro-test", 1u);
  int ft_ok = (mfd >= 0 && ftruncate(mfd, (off_t)ps) == 0);
  uint64_t *rw = ft_ok ? (uint64_t *)mmap(NULL, (size_t)ps, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0) : MAP_FAILED;
  uint64_t *ro = ft_ok ? (uint64_t *)mmap(NULL, (size_t)ps, PROT_READ, MAP_SHARED, mfd, 0) : MAP_FAILED;
  int alias_ok = (rw != MAP_FAILED && ro != MAP_FAILED);
  if (alias_ok) {
    rw[0] = 0x1122334455667788ULL;
    alias_ok = (ro[0] == 0x1122334455667788ULL);
  }
  int killed_sigsegv = 0;
  if (alias_ok) {
    pid_t ch = fork();
    if (ch == 0) {
      volatile uint64_t *vp = (volatile uint64_t *)ro;
      *vp = 0xdeadbeefULL;
      _exit(0);
    }
    int st = 0;
    if (ch > 0 && waitpid(ch, &st, 0) == ch) {
      killed_sigsegv = (WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV);
    }
  }
  if (ro != MAP_FAILED) munmap(ro, (size_t)ps);
  if (rw != MAP_FAILED) munmap(rw, (size_t)ps);
  if (mfd >= 0) close(mfd);
  check("u7.2: double-mapped memfd RO-alias reflects RW writes and kills RO writes with SIGSEGV",
        ft_ok && alias_ok && killed_sigsegv);
}

static uint32_t g_test_cache_io_lock = 0u;
static volatile int g_holder_ready = 0;
static volatile int g_holder_release = 0;

static void *lock_holder_thread(void *arg) {
  (void)arg;
  ayana_patch_spin_lock(&g_test_cache_io_lock);
  __atomic_store_n(&g_holder_ready, 1, __ATOMIC_RELEASE);
  while (!__atomic_load_n(&g_holder_release, __ATOMIC_ACQUIRE)) {
    usleep(1000);
  }
  ayana_patch_spin_unlock(&g_test_cache_io_lock);
  return NULL;
}

static void test_unit7_fork_under_cache_io_lock(void) {
  g_test_cache_io_lock = 0u;
  g_holder_ready = 0;
  g_holder_release = 0;
  pthread_t th;
  int pc_ok = (pthread_create(&th, NULL, lock_holder_thread, NULL) == 0);
  while (pc_ok && !__atomic_load_n(&g_holder_ready, __ATOMIC_ACQUIRE)) {
    usleep(1000);
  }

  int child_ok = 0;
  if (pc_ok) {
    pid_t ch = fork();
    if (ch == 0) {
      alarm(2);
      if (__atomic_load_n(&g_test_cache_io_lock, __ATOMIC_ACQUIRE) != 1u) _exit(2);
      ayana_patch_spin_post_fork(&g_test_cache_io_lock);
      ayana_patch_spin_lock(&g_test_cache_io_lock);
      ayana_patch_spin_unlock(&g_test_cache_io_lock);
      _exit(0);
    }
    int st = 0;
    if (ch > 0 && waitpid(ch, &st, 0) == ch) {
      child_ok = (WIFEXITED(st) && WEXITSTATUS(st) == 0);
    }
    __atomic_store_n(&g_holder_release, 1, __ATOMIC_RELEASE);
    pthread_join(th, NULL);
  }
  check("u7.3: fork while sibling holds cache_io_lock resets lock in child without deadlock",
        pc_ok && child_ok && g_test_cache_io_lock == 0u);
}

static void test_unit7_maps_and_statx_validation(void) {
  struct ayana_vma_info vma;
  char path[256];
  int trunc = 0;

  const char *del_line = "7f10000000-7f10020000 r-xp 00001000 08:01 54321 /usr/lib/libc.so.6 (deleted)";
  int p_del = ayana_patch_parse_maps_line(del_line, 0x7f10001040ULL, &vma, path, sizeof(path), &trunc);
  int statx_called = 0;
  if (p_del && vma.is_file_backed && path[0] == '/' && !ayana_patch_is_deleted_path(path)) {
    statx_called = 1;
  }
  check("u7.4: maps line with ' (deleted)' suffix is detected and skips statx",
        p_del == 1 && vma.ino == 54321ULL && ayana_patch_is_deleted_path(path) == 1 &&
        statx_called == 0 && vma.cache_valid == 0u);

  const char *ok_line = "7f20000000-7f20040000 r-xp 00002000 fd:02 987654 /usr/lib/aarch64-linux-gnu/libc.so.6";
  int p_ok = ayana_patch_parse_maps_line(ok_line, 0x7f20004080ULL, &vma, path, sizeof(path), &trunc);
  uint8_t stx[256];
  memset(stx, 0, sizeof(stx));
  uint64_t ino_v = 987654ULL;
  uint64_t sz_v = 1851392ULL;
  int64_t ct_v = 1766212345LL;
  memcpy(stx + 32u, &ino_v, 8u);
  memcpy(stx + 40u, &sz_v,  8u);
  memcpy(stx + 96u, &ct_v,  8u);
  int app_ok = ayana_patch_apply_statx_buf(&vma, stx);
  check("u7.4: statx offsets 32/40/96 populate ino/size/ctime and set cache_valid=1",
        p_ok == 1 && !ayana_patch_is_deleted_path(path) && app_ok == 1 &&
        vma.dev_maj == 0xfdu && vma.dev_min == 0x02u &&
        vma.file_size == sz_v && vma.ctime_sec == (uint64_t)ct_v && vma.cache_valid == 1u);

  uint64_t bad_ino = 111111ULL;
  memcpy(stx + 32u, &bad_ino, 8u);
  int app_bad_ino = ayana_patch_apply_statx_buf(&vma, stx);
  memcpy(stx + 32u, &ino_v, 8u);
  uint64_t zero_sz = 0ULL;
  memcpy(stx + 40u, &zero_sz, 8u);
  int app_zero_sz = ayana_patch_apply_statx_buf(&vma, stx);
  check("u7.4: statx rejects mismatched stx_ino and zero stx_size",
        app_bad_ino == 0 && app_zero_sz == 0 && vma.cache_valid == 0u);
}

static void test_unit7_cache_parser_and_fault_rollback(void) {
  struct ayana_cache_file_hdr good;
  memset(&good, 0, sizeof(good));
  good.magic = AYANA_CACHE_FILE_MAGIC;
  good.version = AYANA_CACHE_FILE_VERSION;
  good.dev = 0xfd02ULL;
  good.ino = 987654ULL;
  good.size = 65536ULL;
  good.ctime_sec = 1766200000ULL;
  good.site_count = 12u;

  check("u7.5: valid AYCC header accepted",
        ayana_patch_validate_cache_hdr(&good, 0xfd02ULL, 987654ULL, 65536ULL, 1766200000ULL) == 1);

  struct ayana_cache_file_hdr bad = good;
  bad.magic = 0x12345678u;
  int rej_magic = (ayana_patch_validate_cache_hdr(&bad, 0xfd02ULL, 987654ULL, 65536ULL, 1766200000ULL) == 0);
  bad = good; bad.version = 2u;
  int rej_ver = (ayana_patch_validate_cache_hdr(&bad, 0xfd02ULL, 987654ULL, 65536ULL, 1766200000ULL) == 0);
  bad = good; bad.dev = 0x9999ULL;
  int rej_dev = (ayana_patch_validate_cache_hdr(&bad, 0xfd02ULL, 987654ULL, 65536ULL, 1766200000ULL) == 0);
  bad = good; bad.ino = 1ULL;
  int rej_ino = (ayana_patch_validate_cache_hdr(&bad, 0xfd02ULL, 987654ULL, 65536ULL, 1766200000ULL) == 0);
  bad = good; bad.size = 4096ULL;
  int rej_sz = (ayana_patch_validate_cache_hdr(&bad, 0xfd02ULL, 987654ULL, 65536ULL, 1766200000ULL) == 0);
  bad = good; bad.ctime_sec = 1ULL;
  int rej_ct = (ayana_patch_validate_cache_hdr(&bad, 0xfd02ULL, 987654ULL, 65536ULL, 1766200000ULL) == 0);
  bad = good; bad.site_count = 0u;
  int rej_cnt = (ayana_patch_validate_cache_hdr(&bad, 0xfd02ULL, 987654ULL, 65536ULL, 1766200000ULL) == 0);
  check("u7.5: AYCC parser rejects bad magic/version/dev/ino/size/ctime/site_count=0",
        rej_magic && rej_ver && rej_dev && rej_ino && rej_sz && rej_ct && rej_cnt);

  struct ayana_vma_info vma;
  memset(&vma, 0, sizeof(vma));
  vma.start = 0x7f30000000ULL;
  vma.end = 0x7f30002000ULL;
  vma.file_off = 0x1000ULL;
  uint64_t out_pc = 0ULL;
  check("u7.5: site_off_to_pc validates lower bound, alignment, upper bound, and valid mapping",
        ayana_patch_site_off_to_pc(&vma, 0x0ffcULL, &out_pc) == 0 &&
        ayana_patch_site_off_to_pc(&vma, 0x1002ULL, &out_pc) == 0 &&
        ayana_patch_site_off_to_pc(&vma, 0x3000ULL, &out_pc) == 0 &&
        ayana_patch_site_off_to_pc(&vma, 0x2ffcULL, &out_pc) == 1 && out_pc == 0x7f30001ffcULL &&
        ayana_patch_site_off_to_pc(&vma, 0x1040ULL, &out_pc) == 1 && out_pc == 0x7f30000040ULL);

  static struct ayana_patch_table pt;
  ayana_patch_table_init(&pt);
  uint64_t site_va = 0x5500501040ULL;
  uint64_t stub_va = 0ULL;
  uint32_t br = 0u, si[AYANA_PATCH_STUB_INSNS];
  ayana_patch_add_block(&pt, 0x5500520000ULL, 65536ULL, 0x5500500000ULL, 0x10000ULL);
  int ai = ayana_patch_alloc_site(&pt, site_va, &stub_va, &br, si);
  uint64_t s0 = 0ULL, sp0 = 0ULL, s4 = 0ULL, sp4 = 0ULL, s8 = 0ULL, sp8 = 0ULL, s12 = 0ULL, sp12 = 0ULL;
  int r0  = ayana_patch_fault_rollback(&pt, stub_va + 0ULL,  0x7fff0000ULL, &s0,  &sp0);
  int r4  = ayana_patch_fault_rollback(&pt, stub_va + 4ULL,  0x7fff0000ULL, &s4,  &sp4);
  int r8  = ayana_patch_fault_rollback(&pt, stub_va + 8ULL,  0x7fff0000ULL, &s8,  &sp8);
  int r12 = ayana_patch_fault_rollback(&pt, stub_va + 12ULL, 0x7fff0000ULL, &s12, &sp12);
  check("u7.5: fault_rollback handles offsets 0 (no sp add), 4/8 (+160 sp), and rejects offset 12",
        ai >= 0 &&
        r0 == 1 && s0 == site_va && sp0 == 0x7fff0000ULL &&
        r4 == 1 && s4 == site_va && sp4 == 0x7fff0000ULL + AYANA_PATCH_STUB_FRAME_SZ &&
        r8 == 1 && s8 == site_va && sp8 == 0x7fff0000ULL + AYANA_PATCH_STUB_FRAME_SZ &&
        r12 == 0);
}

static int dir_has_tmp_entry(const char *dirpath) {
  DIR *d = opendir(dirpath);
  if (!d) return 0;
  int found = 0;
  struct dirent *de;
  while ((de = readdir(d)) != NULL) {
    if (strstr(de->d_name, ".tmp.") != NULL) { found = 1; break; }
  }
  closedir(d);
  return found;
}

static void test_unit7_keeper_cache_rename_failure(void) {
  char tmpdir[] = "/tmp/ayana-u7-ren-XXXXXX";
  check("u7.7: mkdtemp", mkdtemp(tmpdir) != NULL);

  char lock_p[256], state_p[256], sock_p[108];
  snprintf(lock_p, sizeof(lock_p), "%s/keeper.lock", tmpdir);
  snprintf(state_p, sizeof(state_p), "%s/state", tmpdir);
  snprintf(sock_p, sizeof(sock_p), "/tmp/ayana-u7ren-%d.sock", (int)getpid());
  unlink(sock_p);

  pid_t kp = fork();
  if (kp == 0) {
    execl("./build/bin/ayana-keeper", "ayana-keeper",
          "--lock", lock_p, "--state", state_p, "--sock", sock_p,
          "--root", tmpdir, "--container-id", "77", (char *)NULL);
    _exit(127);
  }

  struct ayana_keeper_conn kc;
  ayana_keeper_conn_init(&kc);
  struct ayana_keeper_syscalls knrs = { __NR_socket, __NR_connect, __NR_sendto, __NR_recvfrom, __NR_close };
  struct ayana_keeper_msg_syscalls mnrs = { __NR_sendmsg, __NR_recvmsg };
  int conn_ok = 0;
  for (int w = 0; w < 60; w++) {
    if (ayana_keeper_conn_connect(&kc, sock_p, (uint32_t)strlen(sock_p), raw_host_gate, &knrs) == 0) {
      conn_ok = 1; break;
    }
    usleep(20000);
  }

  struct ayana_keeper_req req;
  struct ayana_keeper_rep rep;
  uint64_t ct = 1766200001ULL;
  memset(&req, 0, sizeof(req));
  req.op = AYANA_KOP_PATCH_LEARN;
  req.arg0 = 0x801ULL; req.arg1 = 1001ULL; req.arg2 = 4096ULL; req.arg3 = 0x40ULL;
  long lr_good = conn_ok ? ayana_keeper_conn_rpc_io(&kc, &req, &ct, sizeof(ct), &rep,
                                                    NULL, 0u, NULL, NULL, raw_host_gate, &mnrs) : -1;

  char cdir[300], bad_dir[360], good_file[360];
  snprintf(cdir, sizeof(cdir), "%s/.ayana/cache", tmpdir);
  snprintf(good_file, sizeof(good_file), "%s/801_3e9_1000_%llx.sites", cdir, (unsigned long long)ct);
  snprintf(bad_dir, sizeof(bad_dir), "%s/801_3ea_1000_%llx.sites", cdir, (unsigned long long)ct);
  int mk_ok = (mkdir(bad_dir, 0700) == 0);

  memset(&req, 0, sizeof(req));
  req.op = AYANA_KOP_PATCH_LEARN;
  req.arg0 = 0x801ULL; req.arg1 = 1002ULL; req.arg2 = 4096ULL; req.arg3 = 0x80ULL;
  long lr_ren_fail = (conn_ok && mk_ok) ? ayana_keeper_conn_rpc_io(&kc, &req, &ct, sizeof(ct), &rep,
                                                                    NULL, 0u, NULL, NULL, raw_host_gate, &mnrs) : 0;

  int no_tmp = !dir_has_tmp_entry(cdir);
  int good_intact = 0;
  int gfd = open(good_file, O_RDONLY);
  if (gfd >= 0) {
    struct ayana_cache_file_hdr ch;
    uint64_t off0 = 0ULL;
    if (read(gfd, &ch, sizeof(ch)) == (ssize_t)sizeof(ch) &&
        read(gfd, &off0, sizeof(off0)) == (ssize_t)sizeof(off0) &&
        ayana_patch_validate_cache_hdr(&ch, 0x801ULL, 1001ULL, 4096ULL, ct) == 1 &&
        ch.site_count == 1u && off0 == 0x40ULL) {
      good_intact = 1;
    }
    close(gfd);
  }
  check("u7.7: keeper cache rename failure returns -EISDIR, unlinks tmp file, preserves valid cache",
        conn_ok && lr_good == 0 && mk_ok && lr_ren_fail == -EISDIR && no_tmp && good_intact);

  ayana_keeper_conn_close(&kc, raw_host_gate, __NR_close);
  if (kp > 0) { kill(kp, SIGTERM); waitpid(kp, NULL, 0); }
  rmdir(bad_dir);
  unlink(good_file);
  rmdir(cdir);
  char aydir[280];
  snprintf(aydir, sizeof(aydir), "%s/.ayana", tmpdir);
  rmdir(aydir);
  unlink(sock_p);
  unlink(lock_p);
  unlink(state_p);
  rmdir(tmpdir);
}

int main(void) {
  test_unit6_arena_reclamation();
  test_unit7_real_restore_range_and_retry_fail();
  test_unit7_ro_alias_sigsegv();
  test_unit7_fork_under_cache_io_lock();
  test_unit7_maps_and_statx_validation();
  test_unit7_cache_parser_and_fault_rollback();
  test_unit7_keeper_cache_rename_failure();

  printf("  round_b_host: %d checks, %d failures\n", g_checks, g_failures);
  if (g_failures != 0) {
    printf("test_round_b_host: FAIL\n");
    return 1;
  }
  printf("test_round_b_host: OK\n");
  return 0;
}
