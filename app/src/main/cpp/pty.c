/*
 * Native PTY bridge for Ayana.
 *
 * Allocates a pseudo-terminal via forkpty(), resets Android Zygote signal state
 * in the child, switches to the requested working directory, and execve()s the
 * container runtime (libayanart.so) directly with caller-supplied argv and envp.
 *
 * The child keeps nothing but its terminal: sockets and files of the app that
 * are open without close-on-exec would otherwise reach every program inside.
 *
 * Echo is disabled on the master side so Ayana's UI renders command bubbles
 * without duplicated input while interactive bash emits OSC 133/7 marks.
 */
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <pty.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

static void throw_io_exception(JNIEnv *env, const char *message) {
    jclass cls = (*env)->FindClass(env, "java/io/IOException");
    if (cls != NULL) {
        (*env)->ThrowNew(env, cls, message);
    }
}

static char **copy_string_array(JNIEnv *env, jobjectArray arr, jsize *out_len) {
    if (arr == NULL) {
        if (out_len) *out_len = 0;
        return (char **) calloc(1, sizeof(char *));
    }
    jsize n = (*env)->GetArrayLength(env, arr);
    if (n < 0) n = 0;
    char **vec = (char **) calloc((size_t) n + 1u, sizeof(char *));
    if (vec == NULL) return NULL;
    for (jsize i = 0; i < n; i++) {
        jstring js = (jstring) (*env)->GetObjectArrayElement(env, arr, i);
        if (js == NULL) {
            vec[i] = strdup("");
        } else {
            const char *utf = (*env)->GetStringUTFChars(env, js, NULL);
            vec[i] = utf ? strdup(utf) : strdup("");
            if (utf) (*env)->ReleaseStringUTFChars(env, js, utf);
            (*env)->DeleteLocalRef(env, js);
        }
        if (vec[i] == NULL) {
            for (jsize j = 0; j < i; j++) free(vec[j]);
            free(vec);
            return NULL;
        }
    }
    vec[n] = NULL;
    if (out_len) *out_len = n;
    return vec;
}

static void free_string_array(char **vec) {
    if (vec == NULL) return;
    for (size_t i = 0; vec[i] != NULL; i++) {
        free(vec[i]);
    }
    free(vec);
}

/*
 * Runs between fork and exec, so only plain system calls: close() of the C
 * library would check who owns the descriptor. Closing while reading the
 * directory is fine, entries are looked up by number.
 */
static void close_above_stderr(void) {
    int dir = open("/proc/self/fd", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir < 0) return;
    char buf[2048] __attribute__((aligned(8)));
    long n;
    while ((n = syscall(__NR_getdents64, dir, buf, sizeof(buf))) > 0) {
        for (long at = 0; at + 19 < n;) {
            unsigned short len;
            memcpy(&len, buf + at + 16, sizeof(len));
            const char *name = buf + at + 19;
            int fd = 0;
            int number = name[0] >= '0' && name[0] <= '9';
            for (const char *c = name; number && *c != '\0'; c++) fd = fd * 10 + (*c - '0');
            if (number && fd > STDERR_FILENO && fd != dir) syscall(__NR_close, fd);
            if (len == 0) break;
            at += len;
        }
    }
    syscall(__NR_close, dir);
}

JNIEXPORT jintArray JNICALL
Java_iatheiya_ayana_engine_PtyBridge_spawnPty(JNIEnv *env, jobject thiz,
                                              jint rows, jint cols,
                                              jstring exec_path,
                                              jobjectArray argv_arr,
                                              jobjectArray envp_arr,
                                              jstring work_dir) {
    (void) thiz;
    if (exec_path == NULL) {
        throw_io_exception(env, "execPath is null");
        return NULL;
    }

    const char *exec_utf = (*env)->GetStringUTFChars(env, exec_path, NULL);
    if (exec_utf == NULL) return NULL;
    char *exec_copy = strdup(exec_utf);
    (*env)->ReleaseStringUTFChars(env, exec_path, exec_utf);
    if (exec_copy == NULL) {
        throw_io_exception(env, "out of memory");
        return NULL;
    }

    char *cwd_copy = NULL;
    if (work_dir != NULL) {
        const char *cwd_utf = (*env)->GetStringUTFChars(env, work_dir, NULL);
        if (cwd_utf != NULL) {
            if (cwd_utf[0] != '\0') cwd_copy = strdup(cwd_utf);
            (*env)->ReleaseStringUTFChars(env, work_dir, cwd_utf);
        }
    }

    jsize argc = 0;
    jsize envc = 0;
    char **argv = copy_string_array(env, argv_arr, &argc);
    char **envp = copy_string_array(env, envp_arr, &envc);
    if (argv == NULL || envp == NULL || argc == 0) {
        free(exec_copy);
        free(cwd_copy);
        free_string_array(argv);
        free_string_array(envp);
        throw_io_exception(env, "invalid argv/envp");
        return NULL;
    }

    int master = -1;
    struct winsize ws;
    memset(&ws, 0, sizeof(ws));
    ws.ws_row = (unsigned short) (rows > 0 ? rows : 24);
    ws.ws_col = (unsigned short) (cols > 0 ? cols : 80);

    pid_t pid = forkpty(&master, NULL, NULL, &ws);
    if (pid < 0) {
        free(exec_copy);
        free(cwd_copy);
        free_string_array(argv);
        free_string_array(envp);
        throw_io_exception(env, "forkpty failed");
        return NULL;
    }

    if (pid == 0) {
        sigset_t empty;
        sigemptyset(&empty);
        sigprocmask(SIG_SETMASK, &empty, NULL);
        signal(SIGPIPE, SIG_DFL);
        signal(SIGCHLD, SIG_DFL);
        signal(SIGINT, SIG_DFL);
        signal(SIGQUIT, SIG_DFL);
        signal(SIGTSTP, SIG_DFL);
        signal(SIGTTIN, SIG_DFL);
        signal(SIGTTOU, SIG_DFL);

        if (cwd_copy != NULL && chdir(cwd_copy) != 0) {
            /* Runtime falls back to container root if workDir is absent. */
        }
        close_above_stderr();
        execve(exec_copy, argv, envp);
        _exit(127);
    }

    struct termios tio;
    if (tcgetattr(master, &tio) == 0) {
        tio.c_lflag &= ~(ECHO | ECHOE | ECHOK | ECHONL);
        tcsetattr(master, TCSANOW, &tio);
    }

    free(exec_copy);
    free(cwd_copy);
    free_string_array(argv);
    free_string_array(envp);

    jintArray out = (*env)->NewIntArray(env, 2);
    if (out == NULL) {
        close(master);
        kill(-pid, SIGKILL);
        return NULL;
    }
    jint vals[2];
    vals[0] = (jint) master;
    vals[1] = (jint) pid;
    (*env)->SetIntArrayRegion(env, out, 0, 2, vals);
    return out;
}

JNIEXPORT jboolean JNICALL
Java_iatheiya_ayana_engine_PtyBridge_writePty(JNIEnv *env, jobject thiz,
                                              jint fd, jbyteArray data) {
    (void) thiz;
    jsize len = (*env)->GetArrayLength(env, data);
    if (len <= 0) return JNI_TRUE;
    jbyte *buf = (*env)->GetByteArrayElements(env, data, NULL);
    if (buf == NULL) return JNI_FALSE;
    jsize off = 0;
    while (off < len) {
        ssize_t n = write((int) fd, buf + off, (size_t) (len - off));
        if (n < 0) {
            if (errno == EINTR) continue;
            (*env)->ReleaseByteArrayElements(env, data, buf, JNI_ABORT);
            throw_io_exception(env, "write failed");
            return JNI_FALSE;
        }
        off += (jsize) n;
    }
    (*env)->ReleaseByteArrayElements(env, data, buf, JNI_ABORT);
    return JNI_TRUE;
}

JNIEXPORT jint JNICALL
Java_iatheiya_ayana_engine_PtyBridge_readPty(JNIEnv *env, jobject thiz,
                                             jint fd, jbyteArray buffer) {
    (void) thiz;
    jsize cap = (*env)->GetArrayLength(env, buffer);
    if (cap <= 0) return -1;
    jbyte *buf = (*env)->GetByteArrayElements(env, buffer, NULL);
    if (buf == NULL) return -1;
    ssize_t n;
    do {
        n = read((int) fd, buf, (size_t) cap);
    } while (n < 0 && errno == EINTR);
    (*env)->ReleaseByteArrayElements(env, buffer, buf, 0);
    return (n < 0) ? -1 : (jint) n;
}

JNIEXPORT jint JNICALL
Java_iatheiya_ayana_engine_PtyBridge_readsLines(JNIEnv *env, jobject thiz, jint fd) {
    (void) env;
    (void) thiz;
    /* Asked of the master, the kernel answers for the program's side. */
    struct termios tio;
    if (fd < 0 || tcgetattr((int) fd, &tio) != 0) return -1;
    return (tio.c_lflag & ICANON) ? 1 : 0;
}

JNIEXPORT void JNICALL
Java_iatheiya_ayana_engine_PtyBridge_resizePty(JNIEnv *env, jobject thiz,
                                               jint fd, jint pid,
                                               jint rows, jint cols) {
    (void) env;
    (void) thiz;
    struct winsize ws;
    memset(&ws, 0, sizeof(ws));
    ws.ws_row = (unsigned short) (rows > 0 ? rows : 24);
    ws.ws_col = (unsigned short) (cols > 0 ? cols : 80);
    ioctl((int) fd, TIOCSWINSZ, &ws);
    if (pid > 0) {
        if (kill((pid_t) (-pid), SIGWINCH) != 0) {
            kill((pid_t) pid, SIGWINCH);
        }
    }
}

/* The process group that has the terminal now, or -1. */
JNIEXPORT jint JNICALL
Java_iatheiya_ayana_engine_PtyBridge_foregroundGroup(JNIEnv *env, jobject thiz, jint fd) {
    (void) env;
    (void) thiz;
    return (jint) tcgetpgrp((int) fd);
}

JNIEXPORT void JNICALL
Java_iatheiya_ayana_engine_PtyBridge_killProcessGroup(JNIEnv *env, jobject thiz,
                                                      jint pid, jint sig) {
    (void) env;
    (void) thiz;
    if (pid <= 0) return;
    kill((pid_t) (-pid), (int) sig);
    kill((pid_t) pid, (int) sig);
}

JNIEXPORT void JNICALL
Java_iatheiya_ayana_engine_PtyBridge_closePty(JNIEnv *env, jobject thiz, jint fd) {
    (void) env;
    (void) thiz;
    if (fd >= 0) close((int) fd);
}

JNIEXPORT jint JNICALL
Java_iatheiya_ayana_engine_PtyBridge_waitPid(JNIEnv *env, jobject thiz, jint pid) {
    (void) env;
    (void) thiz;
    if (pid <= 0) return -1;
    int status = 0;
    pid_t r;
    do {
        r = waitpid((pid_t) pid, &status, 0);
    } while (r < 0 && errno == EINTR);
    if (r < 0) return -1;
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return -WTERMSIG(status);
    return -1;
}
