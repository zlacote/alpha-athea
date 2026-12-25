/*
 * Invisible stop of whole processes through ptrace (execution-model 9,
 * "Freezing"): PTRACE_SEIZE + PTRACE_INTERRUPT of every thread, no signal, no
 * SIGCHLD to the parent, nothing visible to waitpid in the container.
 *
 * Every process has a set of reasons to be stopped. It runs again only when the
 * last reason is gone, so a cgroup freeze, a CPU quota and a snapshot never undo
 * each other. Debugger stops, job control stops and cleanup tracing that
 * exist at the same time keep their state: what happens to a held thread is
 * recorded and handled after the release exactly as if it happened then.
 *
 * Only the tracer thread may call these functions.
 */
#ifndef AYANA_KEEPER_HOLD_H
#define AYANA_KEEPER_HOLD_H

#include <stdint.h>
#include <sys/types.h>

#define HOLD_R_FREEZE    (1u << 0)      /* cgroup.freeze */
#define HOLD_R_CPU       (1u << 1)      /* cpu.max */
#define HOLD_R_SNAPSHOT  (1u << 2)      /* snapshot being taken */

/* States reported through hold_env.notify. */
#define HOLD_S_NONE      0u             /* released or gone */
#define HOLD_S_HELD      1u             /* every thread is stopped */
#define HOLD_S_JOBCTL    2u             /* held while in a job control stop */
#define HOLD_S_RELEASED  3u             /* sent once per completed release command */

/* What the owner of the trace table knows about a thread. */
#define HOLD_L_UNKNOWN   0
#define HOLD_L_TRACED    1              /* attached and running */
#define HOLD_L_STOPPED   2              /* stopped, a debugger has seen it */

struct hold_env {
  void *ud;
  int  (*lookup)(void *ud, uint32_t tid);
  void (*notify)(void *ud, uint32_t pid, uint32_t state);
};

struct hold_set;

struct hold_set *hold_new(const struct hold_env *env);
void hold_free(struct hold_set *hs);

/* Start time (field 22 of /proc/<pid>/stat) guards against a reused pid; 0
 * skips the check. Returns 0 once every present thread has been interrupted. */
int  hold_add(struct hold_set *hs, uint32_t pid, uint64_t starttime, uint32_t reasons);
void hold_drop(struct hold_set *hs, uint32_t pid, uint32_t reasons);
/* HOLD_S_HELD or HOLD_S_JOBCTL once every thread is stopped, 0 before that,
 * -ESRCH when the process is not held (any more). */
int  hold_state(struct hold_set *hs, uint32_t pid);
/* Release everything before the tracer thread ends. Bounded. */
void hold_drain(struct hold_set *hs);

/* Next recorded wait status to run through the normal handler, or 0. */
pid_t hold_replay(struct hold_set *hs, int *status);
/* Offer a new wait status. 1 = it belongs to a held thread and was recorded. */
int  hold_event(struct hold_set *hs, pid_t tid, int status);
/* 1 = the hold alone caused this stop, new or replayed. Ask once per status that
 * goes to the normal handler; a debugger must not see it, just resume. */
int  hold_own_stop(struct hold_set *hs, pid_t tid, int status);
/* Look for new threads and vanished ones, which report no stop. Returns the
 * milliseconds after which it wants to be called again, 0 = there are records to
 * replay, -1 = nothing to do before the next wait status or command. */
int  hold_tick(struct hold_set *hs);
/* A wait status was consumed elsewhere and handed to a debugger. */
void hold_note_debug_stop(struct hold_set *hs, pid_t tid);

/* Replacements for direct ptrace calls that respect held threads. They return
 * 0 or -1 with errno like ptrace itself and never wait. hold_interrupt returns 1
 * when the thread is already held: its stop comes from hold_replay. */
long hold_seize(struct hold_set *hs, pid_t tid, unsigned long options);
long hold_setoptions(struct hold_set *hs, pid_t tid, unsigned long options);
long hold_interrupt(struct hold_set *hs, pid_t tid);
long hold_resume(struct hold_set *hs, long req, pid_t tid, unsigned long sig);
long hold_detach(struct hold_set *hs, pid_t tid, unsigned long sig);

#endif /* AYANA_KEEPER_HOLD_H */
