# Ayana: внешние и внутренние ограничения

Этот документ перечисляет все известные ограничения Ayana, разделяя их на
**внешние** (заданные Android, железом или политикой магазина — вне контроля
Ayana) и **внутренние** (архитектурные пределы, ёмкости и открытые шаги
дорожной карты), с указанием точных чисел и тестов, проверяющих
задокументированное поведение.

## Внешние ограничения (Android, железо, Google Play)

| Ограничение | Класс | Подробности | Проверка / тест |
|---|---|---|---|
| Нет `unshare(CLONE_NEWUSER)` в ядре Android (`EINVAL`) | Внешнее (Android / SELinux) | Android запрещает непривилегированные user namespaces; изоляция выполняется виртуальным движком Ayana. | `runtime/tests/host/test_step3b_host.c` (виртуальные учётные данные и capabilities). |
| Платформенный seccomp-фильтр Android (зависит от устройства) | Внешнее (Android) | Недопустимые платформой системные вызовы убивают процесс `SIGSYS`; Ayana определяет их per-device переписью (`ayana-census`) и перехватывает до ядра. | `runtime/tests/host/test_bpf_sim.c`, `runtime/tests/host/test_dispatch.c`, `ayana-census`. |
| Политика `targetSdk 37` для W^X (`mprotect`/`mremap`) и `exec` из `nativeLibraryDir` | Внешнее (Android / Google Play) | Базовые замеры выполнены на Galaxy S23 при `targetSdk 35`; после перехода на `targetSdk 37` требуется повторный замер W^X и `exec` на реальном устройстве. | Ручной прогон на устройстве (см. `docs/execution-model.md`, шапка). |
| 16 КБ выравнивание ELF-сегментов (Android 15+ / Google Play) | Внешнее (Android / Google Play) | Все нативные `.so` обязаны иметь `LOAD` `p_align >= 0x4000` (16384 Б). | CI-шаг `Verify 16 KB page alignment of arm64 runtime binaries` (`.github/workflows/ci.yml`). |
| Жёсткие лимиты файловой системы общего хранилища (`/sdcard` vfat/FUSE) и SELinux на `link(2)` в app storage | Внешнее (Android) | Нет Unix-прав/жёстких ссылок; жёсткие ссылки внутри rootfs эмулируются через `/.ayana/hl/` в keeper. | `runtime/tests/host/test_step4_host.c`, `runtime/tests/host/test_step8a_host.c`. |
| Минимальная версия ОС: Android 12+ (`minSdk = 31`, ядро 5.10+) | Внешнее (платформа) | Требуются `openat2`, `MAP_FIXED_NOREPLACE`, seccomp-теги и `clone3`. | `app/build.gradle.kts` (`minSdk = 31`), `runtime/build_android.sh` (`android31`). |

## Внутренние ограничения (архитектурные пределы и открытые шаги)

| Ограничение | Класс | Точные числа и поведение | Тест, проверяющий задокументированное поведение |
|---|---|---|---|
| Досягаемость перехода `b #imm26` для патченных сайтов | Внутреннее (ARM64 ABI, §4.8) | ±128 МБ от `site_pc` до 64-байтного стаба; если блок не удалось разместить рядом, сайт остаётся на seccomp-перехвате. | `runtime/tests/host/test_step8a_host.c` (`encode_b` reach & `-ERANGE`). |
| Окно рантайма 1 ГБ (`0x7f00000000`..`0x7f40000000`) | Внутреннее (архитектура, §4.5) | Фиксированный адрес `libayanart.so`; попытки гостя отобразить/изменить память внутри окна получают `-ENOMEM`. | `runtime/tests/host/test_step2a_host.c`, `runtime/tests/host/test_aarch64_trampoline.c` (`.Lstub_bad_sp` -> `-EFAULT`). |
| Пул стеков потоков: 3548 слотов на процесс | Внутреннее (архитектура, §4.5) | Слот 256 КБ (128 КБ стек + две guard-страницы по 16 КБ + метаданные) внутри оставшейся части 1 ГБ окна; при исчерпании `clone` возвращает `-EAGAIN`. При выходе потока слэбы арены возвращаются в пул. | `runtime/tests/host/test_step2a_host.c`, `runtime/tests/host/test_round_b_host.c` (10 000 циклов создания/выхода потока без OOM). |
| Резерв дескрипторов и виртуальный `RLIMIT_NOFILE` | Внутреннее (архитектура, §4.5) | `real_max >= 8192`: резерв `4096` (4088 keeper-fd >= 3548 слотов, гостевой `virt_max = real_max - 4096`, на потолке 65536 это `61440`); `32 <= real_max < 8192`: резерв `real_max / 2`; `real_max < 32`: отказ запуска (`rt_die`). При исчерпании битмапа keeper-fd клон возвращает `-EAGAIN`. | `runtime/tests/host/test_step2a_host.c`, `runtime/tests/host/test_round_a_host.c` (`u3`). |
| Пул Android engine-слотов: 8 процессов (`:engine0`..`:engine7`) | Внутреннее (Android Manifest, §2.2, E3) | Сессии сверх 8 делят наименее загруженный engine-процесс. | `app/src/main/AndroidManifest.xml`, `app/src/main/java/iatheiya/ayana/engine/EngineSlotService.kt`. |
| Сайты в Thumb-коде (32-бит ARM) | Внутреннее (дорожная карта, Шаг 9) | 32-битный Thumb `svc` (2 байта) не патчится и идёт через seccomp-ловушку; 32-битная сборка запланирована в Шаге 9. | `runtime/tests/host/test_bpf_sim.c` (`AYANA_TAG_ARCH32`). |
| Таблицы keeper и файл разделяемого состояния (`shared_state` ABI v2) | Внутреннее (архитектура, §4.5, D11) | Динамический рост удвоением до жёстких потолков: `procs` 16384, `vfds` 4096, `ports` 4096, `unix` 4096, `waiters` 4096; файл состояния до **16 МБ** (`AYANA_SHSTATE_MAX_SIZE`, in-place `MAP_FIXED` remap без `munmap`). Сверх предела — явный `-ENOMEM` и лог в `stderr`; `fork` при полной таблице процессов возвращает гостю `-EAGAIN` через двухфазную резервацию. | `runtime/tests/host/test_round_a_host.c` (`u5`: рост >128, `--max-procs`, v1->`-EINVAL`, >16 МБ->`-ENOMEM`). |
| Очередь отложенных realtime-сигналов | Внутреннее (архитектура, §4.4) | Стандартные сигналы (`1..31`) сливаются при повторе (как в Linux); realtime-сигналы (`32..64`) буферизуются до **16** на поток, 17-й возвращает `-EAGAIN` и логируется один раз. | `runtime/tests/host/test_round_a_host.c` (`u5`). |
| Фиксированные внутренние таблицы рантайма | Внутреннее (статический BSS) | `AYANA_PATCH_MAX_SITES` 2048, `BLOCKS` 64, `PAGES` 256, `UNPATCH` 512, `prepatch_offs` 1024, `AYANA_MAX_MOUNTS` 64, `AYANA_TOKEN_MAX_VFDS` 64, `AYANA_PROG_SECCOMP_MAX_FILTERS` 64, `g_filter_buf` 4096, пути VMA/кэша 4096 Б. При переполнении патчинга инкрементируются счётчики `ovf_*` в `AYANA_PATCH_STATS=1` и пишется однократный лог в `stderr`. | `runtime/tests/host/test_step8a_host.c`, `runtime/tests/host/test_round_a_host.c`, `runtime/tests/host/test_round_b_host.c`. |
| Открытые ограничения пространств имён: `unshare(NEWNS\|NEWNET\|NEWIPC)`, `CLONE_NEW*`, `setns(268)` | Внутреннее (открытое решение пользователя, Юнит 2 / §13) | `unshare` с `NEWNS\|NEWNET\|NEWIPC` возвращает `0` без изоляции; `CLONE_NEW*` в `clone` и `setns` проходят в ядро. Закрываются Шагами 3 (§3.1, §3.6) и 12 (§3.5). | Зафиксировано в `docs/execution-model.md` §13; проверка на устройстве: `unshare -n true` даёт `0`. |
| Швы §10 и незавершённые слои Вехи 4 (Шаги 9–13) | Внутреннее (дорожная карта, §10, §13) | Снимки/восстановление процессов (Шаг 10), виртуальный `ptrace` (Шаг 11), cgroup v2 / вложенная сеть / overlay / FUSE / systemd (Шаг 12), дисплей / GPU / аудио (Шаг 13). При совместной смерти keeper и engine список robust-мьютексов не обходится (§10). | Покрытие по мере реализации Шагов 9–13; `docs/execution-model.md` §10, §13. |
