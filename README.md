# Ayana

Ayana is an Android terminal running unmodified Debian 13 (arm64) natively
without root, proot, or per-package patches.

## Architecture

- **`app/`**: Jetpack Compose Android application (`iatheiya.ayana`, version
  `1.0.0`), PTY bridge (`app/src/main/cpp/pty.c`), rootfs installer, network
  DNS bridge, and container runtime launcher.
- **`core/`**: Platform-free Kotlin terminal core (ANSI/OSC 133/OSC 7 parser,
  full-screen terminal router, transcript builder, append-only session journal,
  workspace state).
- **`runtime/`**: Freestanding arm64 container runtime (`libayanart.so` at fixed
  address `0x7f00000000`), native keeper daemon (`libayanakeeper.so`), platform
  seccomp census (`libayanacensus.so`), syscall/BPF generator, and host
  conformance test suites.
- **`docs/`**: Design specification (`docs/execution-model.md`) and decision
  log (`docs/decisions.md`).

## Build and test

```bash
# 1. Native runtime invariants, unit tests, keeper tests, and Linux conformance
bash runtime/tests/host/run.sh

# 2. Android arm64 runtime binaries (requires Android NDK)
bash runtime/build_android.sh

# 3. Kotlin unit tests and APK build (requires app/src/main/assets/rootfs.tar)
gradle :core:test :app:testDebugUnitTest :app:assembleDebug :app:assembleRelease
```
