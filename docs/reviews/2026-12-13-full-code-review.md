# LinuxCamPAM Full Security, Stability & C++17 Code Review

<!-- markdownlint-disable MD029 -->

- **Date:** 2026-12-13 (Cross-Checked, Debated & Adjudicated 2026-12-14)
- **Branch:** `feat/ir-camera-pipeline-fixes` (`HEAD` at `8033836`)
- **Scope:** Full repository audit (~6,000 LOC of C++17 production code across 35 source/header files, plus `CMakeLists.txt`, `Makefile`, systemd unit, Debian/Arch packaging, shell scripts, CI workflows, and test suite hygiene; third-party `include/json.hpp` excluded)
- **Method:** 6-agent adversarial review swarm (initial 5-domain audit -> rotated Round 1 cross-domain verification -> Round 2 peer debate on 14 contested docket items -> coordinator adjudication with direct source, kernel, and compiler/runtime proofs)
- **Status:** Review only; no production code, tests, scripts, or configs were modified

---

## 1. Executive Summary & Verification Baseline

LinuxCamPAM has stronger security primitives than typical Linux PAM biometric utilities:

- **Process separation:** `pam_linuxcampam.so` links zero OpenCV/AI dependencies; `linuxcampamd` isolates verification inside an exec'd `DeadlineWorker` subprocess with `PR_SET_PDEATHSIG` double-checked against `getppid()` and process-group reaping (`kill(-pid, SIGKILL)`).
- **IPC boundaries:** Framed messages with a 1 MiB receive cap, `MSG_NOSIGNAL`, `SOCK_CLOEXEC`, monotonic deadlines, `SO_PEERCRED` verification before biometric/camera work on user-scoped commands, and zero raw embeddings sent over IPC.
- **Biometric storage & hygiene:** Atomic staged writes (`mkostemp(..., O_CLOEXEC)` + `fchmod(0600)` + `fsync` + `rename` + parent-dir `fsync`), volatile zeroing in `PamResponseDeleter`, and 128-dim finite-value checks on embeddings.
- **C++17 & RAII discipline:** Almost all resource-owning classes explicitly implement Rule of Five (`FileDescriptor`, `AuthEngine`, `Camera`, `DefaultCameraSession`, `ExposureRestoreGuard`, `DeadlineWorker`, `HardwareManager`, `PresenceTripwire`, `ScopedWorker`, `VirtualKeyboard`, `SpawnFileActionsGuard`, `SpawnAttrGuard`, `SyslogLogger`).

The main remaining gaps cluster around installer supply-chain integrity (**C-01**, **C-02**), daemon availability and exception boundaries (**H-01**–**H-06**), root service containment (**H-07**), dead static-analysis gates (**H-08**, **M-15**), and inconsistent config validation across PAM and the daemon (**M-03**, **M-09**).

### Automated & Empirical Verification Baseline

| Check | Command / Probe | Verified Result |
| :--- | :--- | :--- |
| Unit & integration tests | `ctest --test-dir build --output-on-failure` | **3/3 passed** (`SetupConfig`, `UnitTests`, `PamIntegration`, `9.69s`) |
| `cppcheck` | `cppcheck --project=build/compile_commands.json ...` | **Clean** across 46 translation units |
| `clang-tidy` (repo default) | `run-clang-tidy -p build` | **0 errors** — masked by invalid POSIX ERE `(?!json\.hpp)` in `.clang-tidy:14` (**M-15**) |
| `clang-tidy` (POSIX ERE fix) | `clang-tidy -p build -header-filter='(^\|/)(src/\|include/(constants\|SensorParser)\.hpp)' src/pam/pam_linuxcampam.cpp` | **5 suppressed warnings-as-errors exposed** (`resources.hpp:11`, `socket_client.hpp:17,20`, `user_lookup.hpp:15,16`) |
| Strict ISO C++17 check | `g++`/`clang++ -std=c++17 -pedantic-errors -fsyntax-only src/pam/pam_linuxcampam.cpp` | **Hard error** on C++20 designated initializers (`:172-175, 237-240`, **M-06**); GCC also flags GNU `%m` in `syslog()` (`:207, 217`, **M-01**) |
| ELF binary hardening | `readelf`/`nm` on `linuxcampamd`, `pam_linuxcampam.so`, `linuxcampam` | **PIE, Full RELRO (`BIND_NOW`), NX stack, stack canary & `_FORTIFY_SOURCE`** active |
| Kernel `dup2(fd, fd)` probe | `socketpair(..., SOCK_CLOEXEC)` + `dup2(fd, fd)` | **Confirmed** `FD_CLOEXEC` remains set on `dup2(fd, fd)` and clears only when `oldfd != newfd` (**H-04**) |
| `ScopedWorker` non-const copy | `g++`/`clang++` compiling `ScopedWorker b(a);` | **Confirmed** unconstrained forwarding ctor hijacks copy into `std::thread` static_assert (**L-16**) |
| OpenCV zero-vector normalize | `cv::normalize` on `old_emb + new_emb == 0` | **Confirmed** returns finite all-zero vector accepted by `isValidEmbedding()` (**L-12**) |

### Adjudicated Finding Summary

Severity calibration was tightened during the peer debate: six initial High findings and seven initial Medium findings in the PAM/common and presence layers were re-bucketed to Medium or Low after confirming actual exploitability and caller contracts, while newly discovered defects (notably **H-06** partial model-load poisoning, **M-08** non-credential lockout accounting, **M-11**–**M-12** OpenCL/enrollment edge cases, and **M-13** 2s connect-without-send DoS) were folded in. Seven refuted or withdrawn claims are logged transparently in Section 8.

| Severity | Count | Key Risk Themes |
| :--- | :---: | :--- |
| **Critical** | 2 | Unverified ONNX model downloads; root RCE and `/tmp` `PATH` hijacking in `install_ir_emitter.sh` |
| **High** | 8 | Unbounded `waitpid` lock-command hang, unauthenticated camera/subprocess DoS (`TEST_AUTH`/`GET_VERSION`/`GET_CONFIG`), uncaught `std::filesystem` throws at startup/init, `DeadlineWorker` `dup2(3,3)` CLOEXEC trap & FD leaks, `umask()` race + symlink write in diagnostic images, partial `loadModels()` permanently bricking `ensureModelsLoaded()`, unhardened root systemd unit, missing CI sanitizers & `clang-tidy` |
| **Medium** | 19 | PAM `openlog`/`closelog` host audit corruption, substring `AUTH_SUCCESS`, inconsistent PAM/INI config parsing (silent fallbacks, last-wins duplicates, alphabetical section scan), IPC `EINTR`/`kMaxFrameSize`/`ETIMEDOUT`, `PresenceTripwire` `noexcept` throws & restart API, C++20 designated initializers, post-expiry lockout counter stickiness, non-credential lockout accounting, CWD fallbacks + unvalidated `Camera.id`/`Camera.type` + `threshold=0`, biometric JSON/dir hardening, OpenCL failed-load flag, unvalidated `_pending_*` & zero-camera enroll, daemon socket/`select()`/2s connect-without-send DoS, `HardwareManager` `i2c_address` & stuck `seized_`, `.clang-tidy` POSIX ERE lookahead bug, negative V4L2 exposure restore, `Ite8353Parser` confidence bounds, missing `URL_HASH` & destructive `Makefile uninstall`, `RealCameraBackend` `O_CLOEXEC`/`V4L2_CAP_DEVICE_CAPS` |
| **Low** | 25 | PAM null-guard & `pam_sm_acct_mgmt` hardening, `FileDescriptor::operator int()`, `kde::scan_file` & `load_pam_config` file checks, `Request::serialize` delimiter hygiene, `parse_float_strict` `±inf`, `connectUnixSocket`/`getUidForUsername` edge cases, `Spawn*Guard` misuse guards, root `config.ini` owner check, camera `O_NOFOLLOW`/`lstat`, `best_camera_score`/zero-vector/`detectFaces` fallback, `AuthEngine` hygiene (`model_version`, `gpuSync`, deep copies, dead `matchFace`, `switch` default), `logger.hpp` `constexpr` IFNDR, `utils.cpp` `isspace`/`ArgvGuard`/`getHomeDir`, `ScopedWorker` ctor & `noexcept` move-assign, `VirtualKeyboard` RAII & error recovery, `getActiveProvider()` stale state, `main.cpp` label truncation/`new_socket`/`active_client`, CLI `SUDO_USER` & substring label check, PAM format specifier/`argv`, `Camera` dtor/retry/`NaN`, header `fs` aliases, `install.sh`/`CMakeLists.txt` nits, unused headers & test `sleep_for` |
| **Info** | 6 | `kde::scan_text` `@include` limitation, uncached per-auth KDE stack scan, host-endian IPC length, `SensorFactory` `string_view` key, `#pragma pack` portability, release `SHA256SUMS` & workflow permissions |
| **Total Verified** | **60** | *(Plus 7 refuted/withdrawn claims documented in Section 8)* |

---

## 2. Critical Findings

### C-01: Security-critical ONNX biometric models downloaded without SHA-256 verification or commit pinning

- **Files:** `scripts/download_models.sh:7-8, 18-19`, `scripts/install.sh:77-86`, `.github/workflows/ci.yml`
- **Category:** Supply-Chain Security / Biometric Integrity
- **Issue:** YuNet (`face_detection_yunet_2023mar.onnx`) and SFace (`face_recognition_sface_2021dec.onnx`) are downloaded from moving `main` branches (`raw/main`, `resolve/main`) with zero checksum verification. `scripts/install.sh:81,85` writes directly to the live path (`sudo wget -O <dest>`), bypassing even the `.tmp` staging used in `download_models.sh`, so an interrupted download leaves a truncated model in `/usr/share/linuxcampam/models/`. In addition, the skip-if-exists guard (`if [ ! -s ... ]` / `if [ ! -f ... ]`) never re-verifies existing files, so a previously truncated or tampered model is trusted forever. `arch/PKGBUILD:17-30` already pins commit `47534e27c9851bb1128ccc0102f1145e27f23f98` and both SHA-256 digests.
- **Fix:** Pin immutable revision URLs, verify SHA-256 on both existing and newly downloaded files before atomically installing staged files, and call `download_models.sh` from `install.sh`:

```bash
#!/bin/bash
set -euo pipefail

MODELS_REV="47534e27c9851bb1128ccc0102f1145e27f23f98"
YUNET_URL="https://media.githubusercontent.com/media/opencv/opencv_zoo/${MODELS_REV}/models/face_detection_yunet/face_detection_yunet_2023mar.onnx"
YUNET_SHA256="8f2383e4dd3cfbb4553ea8718107fc0423210dc964f9f4280604804ed2552fa4"

SFACE_URL="https://media.githubusercontent.com/media/opencv/opencv_zoo/${MODELS_REV}/models/face_recognition_sface/face_recognition_sface_2021dec.onnx"
SFACE_SHA256="0ba9fbfa01b5270c96627c4ef784da859931e02f04419c829e83484087c34e79"

verify_sha256() {
    local file=$1 expected=$2
    printf '%s  %s\n' "$expected" "$file" | sha256sum -c --status
}

ensure_verified_model() {
    local url=$1 dest=$2 sha=$3
    if [ -f "$dest" ] && verify_sha256 "$dest" "$sha"; then
        return 0
    fi
    local tmp="${dest}.tmp.$$"
    trap 'rm -f "$tmp"' RETURN
    wget -q --https-only --timeout=30 --tries=3 -O "$tmp" "$url"
    if ! verify_sha256 "$tmp" "$sha"; then
        echo "ERROR: SHA-256 mismatch for $(basename "$dest")" >&2
        return 1
    fi
    install -m 0644 "$tmp" "$dest"
    rm -f "$tmp"
}
```

### C-02: Root RCE, unpinned fork branch, `curl | sh`, and `/tmp/cargo/bin` `PATH` hijacking in `install_ir_emitter.sh`

- **File:** `scripts/install_ir_emitter.sh:5, 20-23, 62-72, 106-111, 128-131, 178-182`
- **Category:** Security / Supply Chain / Local Privilege Escalation (runs as `root`)
- **Issue:**
  1. Clones an unpinned branch (`DEFAULT_VERSION="feat/tweak-controls"`) from a personal fork with no tag or commit verification and compiles/installs it as `root`.
  2. Executes `curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs | sh -s -- -y` directly as `root`.
  3. Operates in predictable world-writable `/tmp` paths (`cd /tmp; rm -rf linux-enable-ir-emitter`, `/tmp/rustup`, `/tmp/cargo`) and exports `PATH="/tmp/cargo/bin:$PATH"` (`:106-110`). Any unprivileged local user can pre-create `/tmp/cargo/bin/cargo` (or `/tmp/linux-enable-ir-emitter`) to achieve direct arbitrary code execution as `root`.
  4. Lines `178-181` delete `/tmp/rustup` and `/tmp/cargo` whenever `$RUSTUP_HOME` is non-empty, even if inherited from the caller's environment.
- **Fix:** Use a private `0700` `mktemp -d` directory with `trap cleanup EXIT`, never prepend any shared `/tmp` directory to `PATH` (place temporary toolchains inside `$WORKDIR`), pin an exact upstream commit or release tarball with SHA-256 verification, avoid `curl | sh`, and build unprivileged before installing only the verified binary:

```bash
set -euo pipefail
WORKDIR="$(mktemp -d /tmp/linuxcampam-ir.XXXXXX)"
chmod 0700 "$WORKDIR"
cleanup() {
    rm -rf "$WORKDIR"
}
trap cleanup EXIT

cd "$WORKDIR"
# Pin exact upstream EmixamPP/linux-enable-ir-emitter commit SHA or release tarball + SHA-256.
# Keep temporary RUSTUP_HOME/CARGO_HOME inside "$WORKDIR" and drop privileges for cargo build.
```

---

## 3. High Severity Findings

### H-01: Unbounded blocking `waitpid()` on walk-away lock command can wedge daemon and shutdown

- **Files:** `src/service/presence_actions.hpp:19-23, 64`, `src/service/utils.cpp:450-465` *(Draft H-06 + P5-MISSED-1)*
- **Category:** Stability / Subprocess Isolation
- **Issue:** `execute_command_spawn(cfg.lock_command)` calls `posix_spawnp(..., nullptr, nullptr, ...)` with no file actions, no `POSIX_SPAWN_SETPGROUP`, and an unbounded `waitpid(pid, &wait_status, 0)` without `EINTR` handling (returning `-1` without reaping on `EINTR` leaks a zombie). If the lock command hangs (e.g., waiting on a dead display session), `PresenceActions::run()` blocks forever at line 64, future walk-away locks never fire, and `~PresenceActions()` hangs daemon shutdown at `worker_.join()`. Violates `AGENTS.md §2.6` and `§6`.
- **Fix:** Add a monotonic deadline (`kDefaultLockCommandTimeoutMs = 10000`), redirect stdio to `/dev/null`, call `spawn::addCloseFrom()`, set `POSIX_SPAWN_SETPGROUP`, and reuse `waitForChildWithDeadline()` + `reapProcessGroup()` already defined in `src/service/utils.cpp:167-226`:

```cpp
[[nodiscard]] int execute_command_spawn(const std::string &command_line,
                                        int timeout_ms = 10000) {
  // Validate & tokenize into std::vector<std::string> args (reject unterminated quotes,
  // cast static_cast<unsigned char>(c) in std::isspace; see L-15).
  linuxcampam::spawn::SpawnFileActionsGuard actions;
  linuxcampam::spawn::SpawnAttrGuard attr;
  if (!actions.init() || !attr.init()) return -1;

  int err = posix_spawn_file_actions_addopen(actions.get(), STDIN_FILENO, "/dev/null", O_RDONLY, 0);
  if (err == 0) err = posix_spawn_file_actions_addopen(actions.get(), STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
  if (err == 0) err = posix_spawn_file_actions_addopen(actions.get(), STDERR_FILENO, "/dev/null", O_WRONLY, 0);
  if (err == 0) err = linuxcampam::spawn::addCloseFrom(actions.get(), STDERR_FILENO + 1);
  if (err == 0) err = posix_spawnattr_setflags(attr.get(), POSIX_SPAWN_SETPGROUP);
  if (err == 0) err = posix_spawnattr_setpgroup(attr.get(), 0);
  if (err != 0) return -1;

  std::vector<char *> argv;
  argv.reserve(args.size() + 1);
  for (auto &a : args) argv.push_back(a.data());
  argv.push_back(nullptr);

  pid_t pid = -1;
  const int spawn_rc = posix_spawnp(&pid, argv.front(), actions.get(), attr.get(),
                                    argv.data(), environ);
  if (spawn_rc != 0 || pid <= 0) return spawn_rc != 0 ? spawn_rc : -1;

  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  int wait_status = 0;
  if (!waitForChildWithDeadline(pid, deadline, wait_status)) {
    reapProcessGroup(pid);
    return -1;
  }
  return WIFEXITED(wait_status) ? WEXITSTATUS(wait_status) : -1;
}
```

### H-02: Unprivileged local DoS via `TEST_AUTH` (empty user), `GET_VERSION`, and `GET_CONFIG`

- **Files:** `src/service/main.cpp:145-175, 238-240`, `src/service/config.cpp:471-472` *(Draft H-07)*
- **Category:** Security / Local DoS / Privilege Verification (`SO_PEERCRED`)
- **Issue:** `/run/linuxcampam/socket` is `0666` and `linuxcampamd` services clients serially on a single event loop:
  1. `TEST_AUTH` with an empty username (`main.cpp:171`) invokes `engine.testCameraAndAuth()` with zero permission check, letting any local user hold camera hardware and starve concurrent `sudo`/lockscreen authentication.
  2. `GET_VERSION` (`main.cpp:146`) and `GET_CONFIG` (`main.cpp:239`, delegating to `engine.getConfigString()` -> `config.cpp:472`) both spawn `linux-enable-ir-emitter -V` synchronously as `root` on every IPC call without checking `cred.uid == 0` or caching the result. Any local user can spam root subprocesses (~2s per IR camera) and also read daemon config paths/thresholds via `GET_CONFIG`.
- **Fix:** Gate hardware-only `TEST_AUTH` and `GET_CONFIG` to `cred.uid == 0`, and cache `getIREmitterVersion()` at daemon startup (or refresh on a bounded TTL):

```cpp
case Command::TEST_AUTH: {
  if (!req.args.empty()) {
    if (!check_permission(req.args.front())) {
      response = "ERROR Permission Denied";
      break;
    }
    // ... existing user path ...
  } else if (cred.uid == 0) {
    response = engine.testCameraAndAuth() ? "HW_OK" : "HW_FAIL";
  } else {
    response = "ERROR Permission Denied";
  }
  break;
}
case Command::GET_CONFIG: {
  if (cred.uid != 0) {
    response = "ERROR Permission Denied";
    break;
  }
  response = engine.getConfigString();
  break;
}
```

### H-03: Uncaught throwing `std::filesystem` calls in daemon startup, `AuthEngine::init()`, and camera enumeration

- **Files:** `src/service/main.cpp:380, 393, 402-403, 406`, `src/service/auth_engine.cpp:128-135`, `src/service/utils.cpp:41, 44`, `src/service/config.cpp:122-128` *(Draft H-08 + D2-H9)*
- **Category:** Stability / Crash at Boot
- **Issue:** Multiple startup and initialization paths use throwing `std::filesystem` overloads with no `std::filesystem::filesystem_error` handler: `fs::exists(config_path)` (`main.cpp:380`), `fs::exists(opencv_cache)` (`main.cpp:393`, placed outside the `try` block at line 394), `fs::read_symlink("/proc/self/exe")` and `fs::absolute(config_path)` (`main.cpp:402-403`), `fs::exists` in `AuthEngine::init()` (`auth_engine.cpp:128-135`, called outside `try` at `main.cpp:406`), and `fs::exists`/`fs::directory_iterator("/dev")` (`utils.cpp:41, 44`, while `config.cpp:122-128` only catches `ios_base::failure` and `invalid_argument`). Any transient `EACCES`/`ESTALE`/`EIO` terminates `linuxcampamd`.
- **Fix:** Use `std::error_code` overloads everywhere, catch `std::filesystem::filesystem_error` at config/init boundaries, and iterate `directory_iterator` via `it.increment(ec)` (range-based `for` still calls the throwing `operator++()`):

```cpp
// In src/service/main.cpp:
std::error_code ec;
if (fs::exists(opencv_cache, ec) && !ec) {
  fs::remove_all(opencv_cache, ec);
  if (ec) {
    log_debug("OpenCL cache cleanup failed: " + ec.message());
  }
}

const fs::path self_exe = fs::read_symlink("/proc/self/exe", ec);
if (ec || self_exe.empty()) {
  log_error("Failed to resolve /proc/self/exe: " + ec.message());
  return 1;
}
const fs::path abs_config = fs::absolute(config_path, ec);
if (ec) {
  log_error("Failed to resolve config path: " + ec.message());
  return 1;
}

// In RealCameraBackend::getDevicePaths() (src/service/utils.cpp):
std::error_code dir_ec;
auto it = fs::directory_iterator("/dev", fs::directory_options::skip_permission_denied, dir_ec);
for (; !dir_ec && it != fs::directory_iterator(); it.increment(dir_ec)) {
  const std::string path = it->path().string();
  if (linuxcampam::isStandardVideoDeviceString(path)) {
    paths.push_back(path);
  }
}
```

### H-04: `DeadlineWorker::start()` has a `dup2(3, 3)` `FD_CLOEXEC` trap, leaks spawn structs on throw, and leaks non-CLOEXEC FDs

- **File:** `src/service/deadline_worker.cpp:17-43, 67` *(Draft H-09 + P5-MISSED-3)*
- **Category:** Stability / Subprocess Isolation / RAII
- **Issue:**
  1. `socketpair()` creates both descriptors with `SOCK_CLOEXEC` (`:17`). If `child.get() == CHANNEL_FD` (`3`, e.g., when stdin/stdout/stderr is closed), `posix_spawn_file_actions_adddup2(&actions, 3, 3)` is a POSIX no-op that **keeps `FD_CLOEXEC` set** (empirically confirmed on this kernel), causing the exec'd worker to fail with `EBADF` on `CHANNEL_FD`.
  2. `actions` and `attributes` are raw C structs destroyed manually at lines 41–42; if `arguments.reserve()` (`:34`) throws `std::bad_alloc`, both leak.
  3. `spawn::addCloseFrom()` is omitted, leaking non-CLOEXEC FDs (such as `Logger::log_file_` or OpenCV V4L2 handles) into the worker.
  4. Line 67 (`static_cast<int>(std::max<int64_t>(0, deadline - _now_ms()))`) lacks `INT_MAX` clamping (unlike `poll_remaining_ms()` in `utils.cpp:144-145`).
- **Fix:** Add `#include <climits>`, `#include <fcntl.h>`, and `#include "../common/spawn_guards.hpp"` to `src/service/deadline_worker.cpp`, move `child` off `CHANNEL_FD` before `adddup2`, adopt `SpawnFileActionsGuard`/`SpawnAttrGuard` + `addCloseFrom()`, and clamp `remaining` to `INT_MAX`:

```cpp
// Required includes in src/service/deadline_worker.cpp:
// #include "../common/spawn_guards.hpp"
// #include <climits>
// #include <fcntl.h>

if (child.get() == CHANNEL_FD) {
  const int moved = fcntl(child.get(), F_DUPFD_CLOEXEC, CHANNEL_FD + 1);
  if (moved < 0) return false;
  child = linuxcampam::FileDescriptor(moved);
}
linuxcampam::spawn::SpawnFileActionsGuard actions;
linuxcampam::spawn::SpawnAttrGuard attributes;
if (!actions.init() || !attributes.init()) return false;

int error = posix_spawn_file_actions_adddup2(actions.get(), child.get(), CHANNEL_FD);
if (!error) error = linuxcampam::spawn::addCloseFrom(actions.get(), CHANNEL_FD + 1);
if (!error) error = posix_spawnattr_setflags(attributes.get(), POSIX_SPAWN_SETPGROUP);
if (!error) error = posix_spawnattr_setpgroup(attributes.get(), 0);

// Line 67 poll timeout helper:
auto remaining = [&] {
  const int64_t rem = std::max<int64_t>(0, deadline - linuxcampam::protocol::_now_ms());
  return static_cast<int>(std::min<int64_t>(rem, INT_MAX));
};
```

### H-05: Process-wide `umask()` race, exception-leaked `umask(0077)`, and symlink overwrite risk in `saveDiagnosticImageSafe()`

- **Files:** `src/service/auth_engine.cpp:36-50, 772-774, 927-940`, `src/service/config.cpp:241-243` *(Draft H-11 / D2-H11 + D2-H4)*
- **Category:** Security / Thread Safety / Symlink Safety
- **Issue:**
  1. `umask(kPrivateFileUmask)` mutates process-wide state across threads; if `cv::imwrite()` throws `cv::Exception`, `umask(old_mask)` never runs, leaving `0077` set process-wide.
  2. `cv::imwrite(filepath, frame)` writes directly without `O_NOFOLLOW`/`O_EXCL`, and `fs::permissions(filepath, ...)` follows symlinks. When `save_success` or `save_fail` is enabled, a symlink inside `config.log_dir` lets `root` overwrite and `chmod` an arbitrary file.
  3. `CameraDefinition::id` (`config.cpp:241-243`) is interpolated unvalidated into diagnostic filenames (`success_<id>_<user>.jpg`).
- **Fix:** Factor a generic `writeFileAtomic(const fs::path&, const std::string&)` helper out of `writeJsonAtomic()` (`auth_engine.cpp:799`) that stages via `mkostemp(..., O_CLOEXEC)` + `fchmod(0600)` + `fsync` + `rename` (without `chmod 0700` on `log_dir`), encode in memory with `cv::imencode(".jpg", frame, encoded)` inside `try/catch (const cv::Exception&)`, ensure `log_dir` exists, and validate `CameraDefinition::id` against `[a-zA-Z0-9_-]{1,32}` during config load:

```cpp
static void saveDiagnosticImageSafe(const fs::path &filepath, const cv::Mat &frame) {
  if (frame.empty()) return;
  std::vector<uchar> encoded;
  try {
    if (!cv::imencode(".jpg", frame, encoded)) {
      log_warn("Failed to encode diagnostic image: " + filepath.string());
      return;
    }
  } catch (const cv::Exception &e) {
    log_warn("OpenCV error encoding diagnostic image " + filepath.string() + ": " + e.what());
    return;
  }
  const std::string data(reinterpret_cast<const char *>(encoded.data()), encoded.size());
  if (const std::string err = writeFileAtomic(filepath, data); !err.empty()) {
    log_warn("Failed to write diagnostic image " + filepath.string() + ": " + err);
  }
}
```

### H-06: Partial `loadModels()` failure leaves `detector != nullptr` and `recognizer == nullptr`, permanently bricking `ensureModelsLoaded()`

- **File:** `src/service/auth_engine.cpp:214-231, 246-254` *(NEW — P4-MISSED-1, confirmed by `panel 4`, `panel 2`, `panel 6`)*
- **Category:** Stability / Service Availability
- **Issue:** If `FaceDetectorYN::create` succeeds (`:214`) and `FaceRecognizerSF::create` throws (`:220`, e.g., transient OpenCL/memory/IO error), the catch block (`:228-231`) returns `false` without releasing `detector`. On every subsequent request, `ensureModelsLoaded()` (`:247`) checks only `if (!detector)` and returns `true` with `recognizer == nullptr`. `generateEmbedding()` (`:355`) then fails forever with `"Recognizer unavailable"`. Because default `model_keep_alive_sec = 0` disables automatic `unloadModels()`, face authentication stays permanently broken until `linuxcampamd` restarts.
- **Fix:** Release both `cv::Ptr` handles on any load failure and require both handles in `ensureModelsLoaded()`:

```cpp
// In AuthEngine::loadModels() catch block (src/service/auth_engine.cpp:228-231):
} catch (const std::exception &e) {
  detector.release();
  recognizer.release();
  log_error(std::string("Model load failed: ") + e.what());
  return false;
}

// In AuthEngine::ensureModelsLoaded() (src/service/auth_engine.cpp:246-254):
if (!detector || !recognizer) {
  log_info("Reloading models...");
  return loadModels();
}
```

### H-07: Root systemd service has zero sandboxing and relies on nested `/usr/bin/env`

- **File:** `scripts/linuxcampam.service:1-13` *(Draft H-12)*
- **Category:** Security / Defense-in-Depth
- **Issue:** `linuxcampamd` runs as `User=root` with zero systemd containment (`ProtectSystem`, `NoNewPrivileges`, `PrivateTmp`, `ProtectHome`, `RestrictAddressFamilies`, `DevicePolicy`, `RuntimeDirectory`). Line 10 (`ExecStart=/usr/bin/env detect_opencl.sh /usr/bin/env linuxcampamd`) relies on `PATH` twice instead of fixed paths, and `Restart=always` has no `RestartSec` backoff.
- **Fix:** Template `scripts/linuxcampam.service.in` via CMake `configure_file()` using `@CMAKE_INSTALL_FULL_BINDIR@` (resolving `/usr/bin` for `.deb`/Arch packages and `/usr/local/bin` for `scripts/install.sh` — avoids breaking manual installs), prefix optional paths in `ReadWritePaths` with `-` so fresh installs without `/root/.cache/opencv` or `/var/log/linuxcampam` do not fail boot (`systemd.exec(5)`), keep `ProtectKernelTunables=no` for `HardwareManager`'s `/sys/bus/i2c/devices` writes, keep `MemoryDenyWriteExecute` unset for Mesa OpenCL JIT, and validate any further capability tightening (`CapabilityBoundingSet`) against live I2C/uinput/socket runs and `systemd-analyze security`:

```ini
[Unit]
Description=LinuxCamPAM Facial Authentication Service
After=local-fs.target

[Service]
Type=simple
User=root
Group=root
RuntimeDirectory=linuxcampam
RuntimeDirectoryMode=0755
ExecStartPre=-/usr/local/bin/linux-enable-ir-emitter run
ExecStart=@CMAKE_INSTALL_FULL_BINDIR@/detect_opencl.sh @CMAKE_INSTALL_FULL_BINDIR@/linuxcampamd
Restart=always
RestartSec=5
NoNewPrivileges=yes
ProtectSystem=strict
ReadWritePaths=/etc/linuxcampam -/var/log/linuxcampam -/root/.cache/opencv /sys/bus/i2c/devices
PrivateTmp=yes
ProtectHome=read-only
ProtectKernelModules=yes
ProtectKernelTunables=no
ProtectControlGroups=yes
RestrictAddressFamilies=AF_UNIX
RestrictNamespaces=yes
RestrictRealtime=yes
RestrictSUIDSGID=yes
LockPersonality=yes
DevicePolicy=closed
DeviceAllow=char-video4linux rw
DeviceAllow=char-hidraw rw
DeviceAllow=/dev/uinput rw
DeviceAllow=/dev/dri rw

[Install]
WantedBy=multi-user.target
```

### H-08: CI lacks ASan/UBSan sanitizer runs and never enforces `.clang-tidy` or `clang-format`

- **Files:** `.github/workflows/ci.yml`, `.github/workflows/lint.yml`, `.clang-tidy` *(Draft H-13)*
- **Category:** Security / Stability Verification
- **Issue:** `.clang-tidy` enables `cert-*`, `security-*`, `bugprone-*`, and `cppcoreguidelines-*` with `WarningsAsErrors: "*"`, yet `lint.yml` only runs `cppcheck` and `markdownlint`. Neither workflow runs `clang-tidy`, `clang-format --dry-run -Werror`, or sanitizer builds.
- **Fix:** Add two CI jobs: (1) a `Debug` build with `-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all` executing `./build_asan/linuxcampam_tests`; (2) `run-clang-tidy -p build` (after fixing `.clang-tidy` per **M-15** and cleaning the 5 surfaced header diagnostics) plus `clang-format --dry-run -Werror` (after committing `.clang-format`).

---

## 4. Medium Severity Findings

### M-01: Global `SyslogManager` calls `openlog()`/`closelog()` inside `pam_linuxcampam.so`

- **File:** `src/pam/pam_linuxcampam.cpp:38, 42-51, 74, 124-270` *(Recalibrated from Draft H-01)*
- **Issue:** `static SyslogManager syslog_manager;` invokes `openlog()` on `dlopen()` and `closelog()` on `dlclose()`. While glibc serializes `openlog`/`closelog`/`syslog` internally (so this is not a C++ data race/UB), mutating process-global syslog state inside `sudo`, `gdm`, `sddm`, or `kscreenlocker` overwrites the host process's audit identity/facility and closes its syslog socket. Additionally, lines 207 and 217 pass GNU `%m` to `syslog()`, which GCC flags under `-std=c++17 -pedantic-errors`.
- **Fix:** Delete `SyslogManager` and `syslog_manager`, convert **all 18** `syslog()` calls (`src/pam/pam_linuxcampam.cpp:38, 124, 145, 152, 158, 161, 166, 186, 190, 192, 198, 207, 217, 255, 258, 262, 265, 269`) to `pam_syslog(pamh, priority, ...)` (`<security/pam_ext.h>` is already included at line 11), and format `errno` at lines 207 & 217 via thread-safe `strerror_r()` instead of `%m`.

### M-02: Substring match on `"AUTH_SUCCESS"` weakens fail-closed authentication

- **File:** `src/pam/pam_linuxcampam.cpp:223` *(Recalibrated from Draft H-03)*
- **Issue:** `if (resp.find("AUTH_SUCCESS") != std::string::npos)` accepts any daemon payload containing `"AUTH_SUCCESS"` as a substring. Although `src/service/main.cpp:118` currently emits only exact `"AUTH_SUCCESS"` or `"AUTH_FAIL"` for `AUTH_REQUEST`, substring matching is a latent fail-open bug.
- **Fix:** Enforce exact equality (`if (resp == "AUTH_SUCCESS")`).

### M-03: Inconsistent PAM/INI config parsing: silent fallbacks, last-wins duplicate keys, and alphabetical section precedence

- **Files:** `src/pam/pam_config.hpp:67-85, 99-111, 131-135`, `src/common/config_parser.hpp:78`, `tests/test_pam_logic.cpp:67-94`, `tests/test_config_parsing.cpp:227-233` *(Recalibrated from Draft H-04 + P2-MISSED-1 + P2-MISSED-2)*
- **Issue:**
  1. Invalid `min_uid`, `require_confirmation`, and `show_welcome` silently revert to defaults (whereas `timeout_ms` throws), and parsing `min_uid` as signed `int` rejects UIDs above `INT_MAX`.
  2. `config_parser.hpp:78` silently overwrites duplicate INI keys last-wins (`min_uid=500\nmin_uid=abc` -> `1000`, while `abc\n500` -> `500`), hiding order-dependent fallbacks; `tests/test_pam_logic.cpp:72-79` (`InvalidNumbersFallbackToFirstValid`) only passes because the valid key happens to be last.
  3. `pam_config.hpp:74-82` scans `std::map` alphabetically after `[Security]`, allowing stray or misspelled sections (e.g., `[Cameras]` or `[Securty]`) to override `[General]` and diverging from daemon precedence (`config.cpp:404-411`).
- **Fix:** Add `#include <cstdint>` to `src/common/config_parser.hpp`, reject duplicate keys per section, restrict `pam_config.hpp` lookup explicitly to `Security` -> `Auth` -> `General` (matching the daemon), fail closed on invalid security keys via `parse_uint32_strict` capped at `std::numeric_limits<uid_t>::max() - 1` (rejecting `(uid_t)-1`), log the invalid key via `pam_syslog(pamh, LOG_ERR, ...)`, and update the legacy fallback tests (`test_pam_logic.cpp:67-94`, `test_config_parsing.cpp:227-233`) in the same PR. Document that custom `required` PAM stacks (unlike the shipped `[success=end default=ignore]` profile) will hard-deny on malformed configs:

```cpp
// Add #include <cstdint> to src/common/config_parser.hpp
[[nodiscard]] inline std::optional<uint32_t> parse_uint32_strict(
    std::string_view val,
    uint32_t min_val = 0,
    uint32_t max_val = std::numeric_limits<uint32_t>::max() - 1) {
  const auto unq = trim(unquote(trim(val)));
  if (unq.empty()) return std::nullopt;
  uint32_t parsed = 0;
  const auto [ptr, ec] =
      std::from_chars(unq.data(), unq.data() + unq.size(), parsed);
  if (ec == std::errc{} && ptr == unq.data() + unq.size() &&
      parsed >= min_val && parsed <= max_val) {
    return parsed;
  }
  return std::nullopt;
}
```

### M-04: Missing `EINTR` retry, `kMaxFrameSize` send guard, and `ETIMEDOUT` `errno` setting in `ipc_protocol.hpp`

- **File:** `src/common/ipc_protocol.hpp:141-215` *(Recalibrated from Draft H-05)*
- **Issue:**
  1. `poll()`, `send()`, and `recv()` do not retry on `errno == EINTR` (causing spurious password-fallback aborts when host processes receive `SIGCHLD`/`SIGWINCH`/`SIGALRM`).
  2. `send_message()` casts `msg.size()` to `uint32_t` without enforcing `msg.size() <= kMaxFrameSize`, desynchronizing the peer stream.
  3. Timeout exits never set `errno = ETIMEDOUT`, causing callers logging `errno` to report stale values; `recv_message()` resizes `out_msg` (zero-filling) before completing the read instead of committing atomically on success.
- **Fix:** Add `#include <cerrno>`, `#include <climits>`, and `#include <cstring>` to `src/common/ipc_protocol.hpp`, use existing `_now_ms()`, guard `kMaxFrameSize`, retry `EINTR`, set `errno = ETIMEDOUT`, and read into a local `std::string payload(len, '\0')` before moving into `out_msg`:

```cpp
// Required includes in src/common/ipc_protocol.hpp: <cerrno>, <climits>, <cstring>
[[nodiscard]] inline bool send_message(int fd, std::string_view msg,
                                       int timeout_ms = kDefaultIpcTimeoutMs) {
  if (msg.size() > kMaxFrameSize) {
    errno = EMSGSIZE;
    return false;
  }
  const int64_t deadline = _now_ms() + timeout_ms;
  std::array<char, kHeaderSize> header{};
  header.at(0) = static_cast<char>(PROTOCOL_VERSION);
  const auto len = static_cast<uint32_t>(msg.size());
  std::memcpy(header.data() + 1, &len, sizeof(len));

  int flags = MSG_DONTWAIT;
#ifdef MSG_NOSIGNAL
  flags |= MSG_NOSIGNAL;
#endif

  auto send_all = [&](const char *buf, size_t length) -> bool {
    size_t sent = 0;
    while (sent < length) {
      const int64_t remaining = deadline - _now_ms();
      if (remaining <= 0) {
        errno = ETIMEDOUT;
        return false;
      }
      struct pollfd pfd{fd, POLLOUT, 0};
      const int timeout =
          static_cast<int>(std::min<int64_t>(remaining, INT_MAX));
      const int ret = poll(&pfd, 1, timeout);
      if (ret < 0) {
        if (errno == EINTR) continue;
        return false;
      }
      if (ret == 0) {
        errno = ETIMEDOUT;
        return false;
      }
      const ssize_t n = send(fd, buf + sent, length - sent, flags);
      if (n < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
        return false;
      }
      if (n == 0) return false;
      sent += static_cast<size_t>(n);
    }
    return true;
  };
  return send_all(header.data(), header.size()) && send_all(msg.data(), len);
}
```

### M-05: `PresenceTripwire` unguarded throws inside `noexcept` and permissive restart-without-stop API

- **Files:** `src/PresenceTripwire.cpp:17-49, 63-91`, `src/PresenceTripwire.hpp:49-61` *(Recalibrated from Draft H-10)*
- **Issue:**
  1. `start()` is declared `noexcept`, yet `callback_ = cb;` (`:29`) executes outside the `try` block; `std::bad_alloc` terminates `linuxcampamd`.
  2. `poll_loop()` is declared `noexcept`, yet invokes `callback_(...)` (`:78, 86`) with no `try/catch`; any throwing callback terminates the daemon.
  3. After a USB read error sets `running_ = false;` (`:87`), `start()` only checks `if (running_) return false;`, permitting a caller to restart without calling `stop()` first (leaving an unbalanced `hid_ops_.init()` refcount and replacing `handle_` before `ScopedWorker::operator=` joins). Note: `running_` is already `std::atomic<bool>` (`PresenceTripwire.hpp:61`) so `seq_cst` synchronization prevents a `poll_loop` data race after `:87`, `ScopedWorker::operator=` joins the old thread safely, and `main.cpp:482` only calls `start()` once.
- **Fix:** Guard `start()` on `running_ || worker_.joinable() || handle_`, move `callback_ = cb` inside `try/catch`, and wrap `callback_()` inside a `noexcept` helper in `poll_loop()`:

```cpp
bool PresenceTripwire::start(const std::string &hidraw_node,
                             const HardwareId &hardware_id,
                             const PresenceCallback &cb) noexcept {
  if (running_ || worker_.joinable() || handle_) {
    return false;
  }
  try {
    parser_ = factory_.create(hardware_id.str());
    callback_ = cb;
  } catch (...) {
    parser_.reset();
    callback_ = nullptr;
    return false;
  }
  if (!parser_) {
    callback_ = nullptr;
    return false;
  }
  // ... open handle, launch worker_ ...
}
```

### M-06: C++20 designated initializers in `pam_linuxcampam.cpp` and missing `CMAKE_CXX_EXTENSIONS OFF`

- **Files:** `src/pam/pam_linuxcampam.cpp:172-175, 237-240`, `CMakeLists.txt:39-41` *(Draft M-01)*
- **Issue:** `struct pam_message msg = { .msg_style = ..., .msg = ... };` is a C++20 feature compiled only because `CMakeLists.txt` omits `set(CMAKE_CXX_EXTENSIONS OFF)` (allowing `-std=gnu++17`). Empirically verified to fail under both `g++` and `clang++` with `-std=c++17 -pedantic-errors`, violating the repository's strict C++17 rule (`AGENTS.md §5`).
- **Fix:** Add `set(CMAKE_CXX_EXTENSIONS OFF)` to `CMakeLists.txt:41` and initialize fields directly:

```cpp
struct pam_message msg{};
msg.msg_style = PAM_PROMPT_ECHO_OFF;
msg.msg = msg_text;
```

### M-07: Lockout tracker never resets `failed_attempts` after expiry and never evicts stale entries

- **File:** `src/service/auth_engine.cpp:1319-1353, 256-270` *(Draft M-09 / D2-H1)*
- **Issue:** After `lockout_duration_sec` elapses, `isUserLockedOut()` returns `false`, but `failed_attempts` stays `>= lockout_attempts`, so a single subsequent failure immediately triggers another full lockout indefinitely until a success occurs. `performMaintenance()` never prunes expired entries from `lockout_map_`.
- **Fix:** Erase expired entries in `isUserLockedOut()`, reset `failed_attempts = 0` upon expiry in `recordAuthAttempt()`, and prune expired map entries in `performMaintenance()`:

```cpp
void AuthEngine::recordAuthAttempt(std::string_view username, bool success) {
  if (config.lockout_attempts <= 0) return;
  const auto now = std::chrono::steady_clock::now();
  std::scoped_lock lock(lockout_mutex_);
  auto it = lockout_map_.find(username);
  if (success) {
    if (it != lockout_map_.end()) lockout_map_.erase(it);
    return;
  }
  if (it == lockout_map_.end()) {
    it = lockout_map_.emplace(std::string(username), LockoutState{}).first;
  } else if (it->second.lockout_until != std::chrono::steady_clock::time_point{} &&
             now >= it->second.lockout_until) {
    it->second.failed_attempts = 0;
    it->second.lockout_until = {};
  }
  if (++it->second.failed_attempts >= config.lockout_attempts) {
    it->second.lockout_until = now + std::chrono::seconds(config.lockout_duration_sec);
    log_warn(std::string(username) + " locked out");
  }
}
```

### M-08: Non-credential failures (hardware, timeout, proximity, model-load) trigger credential lockout

- **Files:** `src/service/auth_engine.cpp:502-505, 528, 542, 639, 756-779`, `src/service/main.cpp:421-422` *(NEW — D2-H2, adjudicated two-layer compromise)*
- **Issue:** `recordAuthAttempt(username, result.success)` increments the user's credential lockout counter on every failure class, including transient USB camera errors, dark rooms, proximity-absent policy rejections, and model-load failures. Simply excluding timeouts and policy failures from all throttling, however, would let an attacker hammer the single-threaded daemon indefinitely.
- **Fix:** Split throttling into two layers:
  1. **Credential lockout** (`lockout_map_`) counts only `kCredentialMismatch` and `kNoFace`.
  2. **Per-UID request rate limiter** (e.g., minimum 1–2s gap / token bucket, one in-flight request per UID) bounds `kTimeout`, `kPolicy`, and `kHardware` DoS without locking out legitimate users' face auth. Exempt pure `kInternal` model-load failures from both (paired with **H-06**).

### M-09: CWD-relative config/model fallbacks, unvalidated `Paths.*`/`Camera.type`/`Camera.id`, fail-open `threshold = 0.0`, and silent config clamps

- **Files:** `src/service/main.cpp:380-382`, `src/service/auth_engine.cpp:128-135`, `src/service/config.cpp:158-165, 171, 194-199, 241-259, 368, 378, 384-411`, `src/service/camera.cpp:171-213` *(Draft M-10 + D2-H3 Part 1 + D2-H4 + D2-H6)*
- **Issue:**
  1. Missing `/etc/linuxcampam/config.ini` or `/usr/share/linuxcampam/models` falls back to relative `"config.ini"`, `"models"`, and `"../models"` in the root daemon's working directory.
  2. `Paths.users_dir`, `Paths.models_dir`, `Paths.ir_emitter_path` (against empty/relative/`..`), `Camera.id`, `General.log_level`, and `Hardware.proximity_sensor_id` are unvalidated; `Camera.type` stores strings verbatim, so `"IR"` or `"Ir"` silently bypasses `def.type == "ir"` checks under `ADAPTIVE`.
  3. `config.cpp:158-165` accepts `threshold = 0.0f` (fail-open: combined with `best_camera_score = 0.0f` at `auth_engine.cpp:653`, even negative cosine similarity or all-NaN scores satisfy `0.0f >= 0.0f`).
  4. `config.cpp:390, 399, 410` silently clamp `< 1` `lockout_attempts`/`lockout_duration_sec` and `< 0` `min_uid` to defaults instead of failing closed.
  5. `Camera::triggerIrEmitter()` (`camera.cpp:212`) spawns `ir_emitter_path_` without the regular-file/executable checks performed in `getIREmitterVersion()`.
- **Fix:** Gate CWD-relative fallbacks behind `#ifdef UNIT_TESTING` (or `--dev`); enforce absolute paths with no `..` for `Paths.*`; normalize and allowlist `Camera.type` to `{"ir", "rgb", "generic"}` (**do not** require an IR camera under `ADAPTIVE` — RGB-only laptops are intentionally supported at `config.cpp:325-336` and `tests/test_auth_logic.cpp:48-63`); raise `MIN_AUTH_THRESHOLD = 0.2f` and `MIN_DETECTION_THRESHOLD = 0.1f`; reject invalid `lockout_attempts`/`lockout_duration_sec`/`min_uid` fail-closed (updating `AuthEngineTest.LockoutBoundsValidation` at `tests/test_auth_logic.cpp:410-431` in the same PR); and share one `isSafeExecutablePath()` helper between `getIREmitterVersion()` and `Camera::triggerIrEmitter()`.

### M-10: Biometric JSON loading lacks `O_NOFOLLOW`/`S_ISREG`/size/object guards; `embeddingArray()` throws on corrupt types; symlink-following `users_dir` `chmod`

- **File:** `src/service/auth_engine.cpp:53-64, 783-805, 986-988, 1107-1108` *(Draft M-11 + D2-H5 + D2-H10)*
- **Issue:**
  1. `loadUserJsonSafe()` opens `user_file` via `std::ifstream` without `O_NOFOLLOW`, `S_ISREG`, size cap, or `j.is_object()`, and only catches `json::parse_error` (not `json::exception`).
  2. `embeddingArray()` (`:783-795`) calls `data.value("created", ...)` (throws `json::type_error` on non-integer `"created"`) and returns `data.at(array_key)` without verifying `is_array()`, which `setLabel()` (`:988`) and `trainUser()` (`:1108`) mutate directly.
  3. `writeJsonAtomic()` (`:801-805`) calls symlink-following `fs::permissions(dir, ...)` and ignores `perm_ec`.
- **Fix:** Open user profiles with `open(..., O_RDONLY | O_CLOEXEC | O_NOFOLLOW)`, verify `fstat` (`S_ISREG`, `st_size <= kMaxProfileBytes`), catch `json::exception`, require `j.is_object()`, validate `"created"`/`is_array()` in `embeddingArray()`, and serialize with `j.dump(4, ' ', false, nlohmann::json::error_handler_t::replace)`. Do **not** unconditionally reject legacy labels in `trainUser()` (preserves `LegacyLabelCompatibilityAndNewLabelValidation` at `test_auth_logic.cpp:1244`). For `users_dir` in `writeJsonAtomic()`, open via `O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC`, verify `st.st_uid == geteuid()` (so root enforces `0` while non-root `ctest` passes) and `!(st.st_mode & S_IWOTH)`, call `fchmod(dir_fd.get(), 0700)`, and verify post-`fchmod` mode `!(st.st_mode & (S_IWGRP | S_IWOTH))` (preserving `umask 0002` first-run creation while closing symlink races).

### M-11: Failed OpenCL model load leaves OpenCL enabled globally

- **File:** `src/service/auth_engine.cpp:186, 214-231, 1355-1366` *(NEW — D2-M5)*
- **Issue:** `loadModels()` enables OpenCL globally (`cv::ocl::setUseOpenCL(true)` at `:186`), but if model creation throws at `:214-221`, the catch block returns `false` without disabling OpenCL or recording fallback state, leaving `cv::ocl::useOpenCL()` enabled and `getActiveProvider()` misreporting OpenCL.
- **Fix:** Reset OpenCL state and track explicit `active_provider_` on failed OpenCL load and CPU fallback (paired with **H-06** and **L-18**).

### M-12: `setLabel()` promotes `_pending_*` without embedding validation; `enrollUser()` succeeds with zero cameras

- **File:** `src/service/auth_engine.cpp:883-962, 945-949, 978-1016` *(NEW — D2-M16 + D2-M17)*
- **Issue:**
  1. `setLabel()` promotes `j.at(pending_key)` without calling `isValidEmbedding()`, and a failed re-enrollment leaves stale `_pending_*` keys on disk where a subsequent `setLabel()` can commit them.
  2. With `active_cameras.empty()`, `enrollUser()` skips the loop, writes an empty JSON profile, and returns `{true, "Success"}`.
- **Fix:** Validate `isValidEmbedding()` before promoting `_pending_*`, clear prior `_pending_*` keys at enrollment start, and return `{false, "No cameras configured; cannot enroll"}` when `active_cameras.empty()`. If adding `_pending_created` expiration, treat missing timestamps as non-expiring (or update `tests/test_auth_logic.cpp:251-257, 476-480, 1256-1261`).

### M-13: Daemon socket hygiene, `select()` `FD_SETSIZE` & error spin, `log_level` enum UB, log injection, and 2s connect-without-send local DoS

- **Files:** `src/service/main.cpp:39-40, 66, 70, 331, 518-573`, `src/service/logger.hpp:63-115` *(Draft M-12 + P5-MISSED-2)*
- **Issue:**
  1. `main.cpp:518` ignores `snprintf` truncation into `sun_path`; `:533` ignores `chmod()` return; parent socket dir ownership/world-writability is unchecked.
  2. `main.cpp:543-552` uses `select()` (stack buffer UB if `server_fd >= FD_SETSIZE`) and hot-spins silently when `select() < 0 && errno != EINTR`.
  3. `main.cpp:66` runs `recv_message(client_fd.get(), request, kClientIpcTimeoutMs)` (`2000ms`) serially inside the accept loop (`:542-573`): any unprivileged local process that connects without sending data stalls all `sudo`/lockscreen authentication for 2 seconds per connection.
  4. `main.cpp:331` casts `log_level` int to `LogLevel` without `[0, 3]` range checking (C++17 `[dcl.enum]/7` UB), and `:70` logs raw IPC requests without stripping `\r`/`\n`/ANSI control characters.
- **Fix:** Replace `select()` with a `poll()` event loop (and shorten initial-read timeout or drive non-blocking client reads via `poll()` to close the 2s connect-without-send stall), check `socket_path.size() < sizeof(address.sun_path)` and `chmod() == 0`, verify socket dir `st_uid == 0 && !(st_mode & S_IWOTH)`, range-check `log_level` before casting, sanitize control chars in `Logger::log()`, and open `log_file_` with `O_CLOEXEC` and `0600`.

### M-14: `HardwareManager` unvalidated `i2c_address` path traversal & stuck `seized_` state on hot-unplug

- **Files:** `src/HardwareManager.hpp:32, 46-51`, `src/HardwareManager.cpp:5-11, 56-57, 72, 84, 100-110` *(Draft M-13)*
- **Issue:**
  1. `i2c_address` is accepted unvalidated and joined into `sys_i2c_path_ / i2c_address / "power" / "wakeup"` for root sysfs writes (mitigated by root-owned config, but violates input-sanitization discipline).
  2. In `release_sensor()` (`:100-110`), `seized_`, `original_wakeup_`, and `hid_id` are cleared only if `write_sysfs()` succeeds; on hot-unplug, `write_sysfs()` fails, leaving `seized_ == true` so subsequent `seize_sensor()` calls short-circuit on stale state.
- **Fix:** Validate `i2c_address` in the constructor AND unconditionally reset in-memory state in `release_sensor()` even when `write_sysfs()` fails:

```cpp
[[nodiscard]] static bool is_valid_i2c_address(std::string_view addr) {
  constexpr size_t kMaxI2cAddrLen = 64;
  if (addr.empty() || addr.size() > kMaxI2cAddrLen || addr.front() == '.' ||
      addr.find("..") != std::string_view::npos) {
    return false;
  }
  return std::all_of(addr.begin(), addr.end(), [](char c) {
    const auto uc = static_cast<unsigned char>(c);
    return std::isalnum(uc) != 0 || c == '_' || c == '-' || c == ':' || c == '.';
  });
}

// In HardwareManager::release_sensor():
const bool restored = write_sysfs(wakeup_path, original_wakeup_);
if (!restored) {
  log_warn("Failed to restore wakeup sysfs state; resetting local sensor state");
}
seized_ = false;
original_wakeup_.clear();
hid_id_.reset();
return restored;
```

### M-15: `.clang-tidy` `HeaderFilterRegex` silently suppresses all project headers due to `^` anchoring and unsupported POSIX ERE lookahead

- **File:** `.clang-tidy:14` *(Draft M-14)*
- **Issue:** `HeaderFilterRegex: '^(src|include/(?!json\.hpp))'` fails on two counts: (1) `^` fails against absolute paths in `build/compile_commands.json`, and (2) LLVM `HeaderFilterRegex` uses POSIX Extended Regular Expressions, which **do not support** PCRE negative lookahead `(?!json\.hpp)` — silently matching zero headers. Running `clang-tidy` with a pure POSIX ERE filter immediately exposed 5 suppressed warnings-as-errors in `src/common/{resources,socket_client,user_lookup}.hpp`.
- **Fix:** Use a pure POSIX ERE listing the non-vendored headers in `include/`:

```yaml
HeaderFilterRegex: '(^|/)(src/|include/(constants|SensorParser)\.hpp)'
```

### M-16: `ExposureRestoreGuard` skips restoring negative V4L2 exposure values after HDR

- **File:** `src/service/camera.cpp:127-131, 448-449` *(Draft M-15 exposure half; `stat`/`lstat` split to L-11)*
- **Issue:** `if (original_exp_ > 0 && ...)` skips restoration whenever a V4L2 driver reports `CAP_PROP_EXPOSURE` as negative log2-seconds (e.g., `-5` for 1/32s), leaving exposure stuck at the last manual HDR step (`400`).
- **Fix:** Store `std::optional<double>` (populated when `std::isfinite(original_exp) && original_exp != 0.0`, or via a fallible `getProperty` returning `std::optional<double>`) so negative V4L2 exposure values are restored cleanly.

### M-17: `Ite8353Parser` does not range-validate `confidence` (`0..100`) or `presence` (`0..1`)

- **File:** `src/parsers/Ite8353Parser.hpp:32-35` *(Draft M-16)*
- **Issue:** Only `payload.magic == MAGIC_BYTE` is checked. While `presence = 42` coerces fail-safely to `false` (`payload.presence == 1`), a corrupted magic-valid packet with `confidence = 255` passes straight into `PresenceActions::observe()`, exceeding `wake_confidence_threshold` and triggering spurious display wakes.
- **Fix:** Reject out-of-range payloads (and optionally incoherent `presence == 1 && confidence == 0`):

```cpp
constexpr uint8_t kMaxConfidence = 100;
if (payload.magic == MAGIC_BYTE && payload.confidence <= kMaxConfidence &&
    payload.presence <= 1 && !(payload.presence == 1 && payload.confidence == 0)) {
  return SensorState{payload.confidence, payload.presence == 1};
}
return std::nullopt;
```

### M-18: Missing `URL_HASH` for `hidapi` & `build_opencv.sh`; destructive `Makefile uninstall`; install-path drift & un-timed `postinst`

- **Files:** `CMakeLists.txt:104-109`, `scripts/build_opencv.sh`, `Makefile:47`, `scripts/install.sh:17-20`, `debian/preinst:18-24`, `debian/postinst:33` *(Draft M-17)*
- **Issue:**
  1. `CMakeLists.txt:104-109` fetches `hidapi-0.14.0.tar.gz` without `URL_HASH SHA256=...` (unlike `googletest` at `:213-216`), and `scripts/build_opencv.sh` omits SHA-256 verification for `opencv-4.12.0.zip` (`arch/PKGBUILD:27` already pins `fa3faf7581f1fa943c9e670cf57dd6ba1c5b4178f363a188a2c8bff1eb28b7e4`).
  2. `Makefile:47` runs `sudo rm -rf /etc/linuxcampam` unconditionally, permanently destroying enrolled biometric profiles.
  3. `scripts/install.sh:17-20` installs to `/usr/local/bin` while `debian/preinst:18-24` archives `/usr/local/bin/linuxcampam*` as conflicting manual installs, and `debian/postinst:33` runs `linuxcampam-setup-config || true` without a `timeout` wrapper (a wedged V4L2 probe hangs `dpkg`).
- **Fix:** Pin release URLs with `URL_HASH SHA256=...` for `hidapi` and verify `opencv-4.12.0.zip` in `build_opencv.sh`; require `CONFIRM_PURGE=1` before deleting `/etc/linuxcampam` in `Makefile`; align install prefixes or detect `dpkg -S` ownership in `install.sh`; wrap `linuxcampam-setup-config` in `timeout 30` inside `debian/postinst`.

### M-19: `RealCameraBackend` omits `O_CLOEXEC`/`O_NOFOLLOW` and `V4L2_CAP_DEVICE_CAPS` check; dead `cosine_similarity()` divides by zero norm

- **Files:** `src/service/utils.cpp:39-78`, `src/service/auth_engine.hpp:26-28` *(Draft M-18 + P4-MISSED-3)*
- **Issue:**
  1. `RealCameraBackend::isVideoCaptureDevice()` and `getPixelFormats()` (`utils.cpp:54, 67`) call `open(..., O_RDONLY | O_NONBLOCK)` without `O_CLOEXEC | O_NOFOLLOW`.
  2. `isVideoCaptureDevice()` (`utils.cpp:58-61`) reads `cap.device_caps` directly without checking `(cap.capabilities & V4L2_CAP_DEVICE_CAPS) != 0`; drivers not setting that flag populate `cap.capabilities` instead, causing auto-detect false negatives.
  3. Dead `cosine_similarity()` (`auth_engine.hpp:26-28`) divides by `cv::norm(a) * cv::norm(b)` with no zero-norm guard.
- **Fix:** Delete dead `cosine_similarity()` (and unused `matchFace()` declaration at `auth_engine.hpp:145-146`), add `O_CLOEXEC | O_NOFOLLOW` to `RealCameraBackend` opens, and compute effective capabilities via `const uint32_t caps = (cap.capabilities & V4L2_CAP_DEVICE_CAPS) != 0 ? cap.device_caps : cap.capabilities;`.

---

## 5. Low & Informational Findings

| ID | Severity | Location | Issue & Concrete Fix |
| :--- | :---: | :--- | :--- |
| **L-01** | Low | `src/pam/pam_linuxcampam.cpp:103-107, 140, 180-183, 245-248` | *(Recalibrated from Draft H-02)* Missing defensive null checks on `user` after `pam_get_user()` and `conv->conv` before invoking PAM conversation callbacks. Linux-PAM's contract (`pam_get_user(3)`) guarantees non-null on `PAM_SUCCESS`, making this caller-contract defense-in-depth. **Fix:** Guard `user == nullptr \|\| user[0] == '\0'` (`PAM_USER_UNKNOWN`) and `conv->conv == nullptr` (`PAM_AUTHINFO_UNAVAIL`) at both conversation blocks (`:179` and `:244`). |
| **L-02** | Low | `src/common/resources.hpp:35` | *(Recalibrated from Draft M-02)* Implicit `FileDescriptor::operator int()` makes `if (fd)` evaluate `true` when `fd_ == -1` and permits accidental decay to raw `int` (e.g., `close(fd)`). *(Note: deleted copy ctor at `:22` already blocks `FileDescriptor copy(existing_fd)`, and `~FileDescriptor()` is implicitly `noexcept`.)* **Fix:** Remove `operator int()` and add `[[nodiscard]] explicit operator bool() const noexcept { return isValid(); }`. |
| **L-03** | Low | `src/pam/kde_lockscreen.hpp:120-147` | *(Recalibrated from Draft M-03)* `kde::scan_file()` opens root-owned `/etc/pam.d/kde` or `/usr/lib/pam.d/kde` via `std::fopen(path, "re")` (blocks on a FIFO) and uses `fseek`/`ftell`+`fread` (truncation fails safe to Legacy mode). **Fix:** Open via `O_RDONLY \| O_CLOEXEC \| O_NONBLOCK`, verify `fstat(S_ISREG)`, and read in an `EINTR`-safe loop capped at `MAX_STACK_BYTES + 1`. |
| **L-04** | Low | `src/pam/pam_config.hpp:147-173` | *(Recalibrated from Draft M-04 + P2-MISSED-4)* `load_pam_config()` caps only individual lines (64 KiB), lacks a total byte cap, `path == nullptr` guard, `'\0'` rejection, and `O_NONBLOCK`/`fstat(S_ISREG)` checks (root-owned `/etc/linuxcampam/config.ini`). **Fix:** Reject null/empty path and `'\0'`, cap total size at 1 MiB, verify `S_ISREG`, and when `geteuid() == 0` check `st.st_uid == 0 && !(st.st_mode & S_IWOTH)` (preserving NixOS symlinks). |
| **L-05** | Low | `src/common/ipc_protocol.hpp:98-104` | *(Recalibrated from Draft M-05)* `Request::serialize()` joins arguments with `' '` without rejecting spaces, control chars, or `'\0'` (trusted internal producers today). **Fix:** Reject control/NUL chars now; migrate to length-prefixed argument vectors in Protocol v2. |
| **L-06** | Low | `src/common/config_parser.hpp:81-117` | *(Recalibrated from Draft M-06)* `parse_float_strict()` accepts `inf`/`-inf` under default bounds (empirically verified under GCC 15.2 `std::from_chars`; all in-tree call sites supply finite bounds), `#else` `std::stof` is locale-sensitive, and `parse_bool_strict` omits `trim` around `unquote`. **Fix:** Include `<cmath>`, enforce `std::isfinite(parsed)`, and normalize `trim(unquote(trim(val)))` in all parsers. |
| **L-07** | Low | `src/common/socket_client.hpp:13-39`, `src/common/user_lookup.hpp:12-26` | *(Recalibrated from Draft M-07 + P2-MISSED-6)* `connectUnixSocket()` accepts empty path and leading `'\0'` (Linux abstract namespace) and lacks `INT_MAX` poll clamp (note: `poll()` already retries `EINTR` at `:31`); `getUidForUsername()` truncates at embedded `'\0'` (re-checked later by `isValidUsername`), omits `EINTR` retry, and skips loop if `_SC_GETPW_R_SIZE_MAX > MAX_BUFFER`. **Fix:** Reject empty/NUL paths & names, retry `getpwnam_r` on `EINTR`, add `<algorithm>` for `std::min`, and clamp poll timeout to `INT_MAX`. |
| **L-08** | Low | `src/common/spawn_guards.hpp:31-39, 59-67, 89-91, 128-144` | *(Recalibrated from Draft M-08)* `SpawnFileActionsGuard`/`SpawnAttrGuard` leak on double `init()`, return `&actions_`/`&attr_` (value-initialized `{}`) before `init()`, omit null/negative arg checks in `addCloseInheritedFdsFallback()`, and cap legacy glibc `< 2.34` scan at 4096. **Fix:** Destroy prior state on re-`init()`, return `nullptr` when `!active_`, validate args, and try `SYS_close_range` on older glibc. |
| **L-09** | Low | `src/pam/pam_linuxcampam.cpp:87-93` | *(NEW — P2-MISSED-3)* `pam_sm_acct_mgmt()` returns `PAM_SUCCESS` unconditionally. Harmless under the shipped auth-only profile, but `account sufficient pam_linuxcampam.so` would short-circuit `pam_unix` expired/locked account checks. **Fix:** Return `PAM_IGNORE`. |
| **L-10** | Low | `src/service/config.cpp:94-113` | *(NEW — D2-M11)* `Configuration::load()` reads `config.ini` via `std::ifstream` without ownership/world-writable validation when running as root. **Fix (C++17):** When `geteuid() == 0`, verify `st.st_uid == 0 && !(st.st_mode & S_IWOTH)` (preserving NixOS symlinks and non-root unit tests), read via `FileDescriptor` into a 1 MiB-capped `std::string`, and parse via `std::istringstream`. |
| **L-11** | Low | `src/service/camera.cpp:52, 63`, `src/common/device_validator.hpp:129` | *(Split from Draft M-15)* `detectExposureSupport()` (`camera.cpp:63`) opens `/dev/videoN` without `O_NOFOLLOW`, and `device_validator.hpp:129`/`camera.cpp:52` use `stat()` on already-canonical `/dev/video[0-9]+` nodes. Low defense-in-depth (`/dev` is root-owned devtmpfs, and OpenCV `cap_.open()` remains path-based). **Fix:** Add `O_NOFOLLOW` at `camera.cpp:63` (and optionally `lstat()` on the canonical `/dev/videoN` checks). |
| **L-12** | Low | `src/service/auth_engine.cpp:337, 653-688`, `src/service/utils.cpp:477-483` | *(NEW — P4-MISSED-2, P4-MISSED-4, P4-MISSED-5)* (1) `best_camera_score = 0.0f` conflates negative cosine similarity / all-NaN scores with `0.0f` (use `std::optional<float>`); (2) `isValidEmbedding()` accepts all-zero vectors (reproduced via OpenCV `cv::normalize` on `old_emb + new_emb == 0` in `trainUser`; require `norm_sq > 1e-6`); (3) `AuthEngine::detectFaces()` CPU fallback `run_detection()` (`:337`) lacks `try/catch (const cv::Exception&)`. |
| **L-13** | Low | `src/service/auth_engine.hpp:145-146`, `src/service/auth_engine.cpp:86-88, 512, 588-624, 717-725, 874, 976, 1055, 1210, 1245` | *(NEW — D2-M2, D2-M6, D2-M18, D2-M19, D2-M22)* `model_version` is written but unchecked on verify (warn/skip only when present and mismatched so legacy profiles/tests keep working); unused `matchFace()` declaration; `gpuSync()` sleeps on the CPU path (gate on `cv::ocl::useOpenCL()`); unnecessary deep copies `json j = *j_opt` (use `std::move(*j_opt)`); policy `else` falls through to `LENIENT` (replace with fail-closed `switch`). |
| **L-14** | Low | `src/service/logger.hpp:93, 97-102, 124-150` | *(Draft L-01)* `log_debug/info/warn/error` are marked `constexpr` while calling non-`constexpr` runtime logging (C++17 `[dcl.constexpr]/5` IFNDR), `<sstream>` is omitted despite `std::stringstream`, and `switch (level)` lacks `default:`. **Fix:** Change `constexpr void` to `inline void`, add `#include <sstream>`, and add `default:`. |
| **L-15** | Low | `src/service/utils.cpp:420, 428-448, 485-494` | *(Draft L-02)* `std::isspace(c)` omits `static_cast<unsigned char>(c)` (signed `char` UB); unterminated quotes/trailing `\` are silently accepted; `ArgvGuard` uses raw `strdup`/`free` without null checks (replace with `std::vector<char*>` views into `args[i].data()`); `getHomeDir()` lacks `ERANGE`/`EINTR` retries and `pw_dir` null/empty checks. |
| **L-16** | Low | `src/ScopedWorker.hpp:12-14, 27-35` | *(Draft L-03)* Unconstrained forwarding ctor `ScopedWorker(Function&&, Args&&...)` hijacks non-const `ScopedWorker b(a)` copies into `std::thread` errors; move assignment is `noexcept` while calling throwing `thread_.join()`. **Fix:** Constrain with `std::enable_if_t<!std::is_same_v<std::decay_t<Function>, ScopedWorker>>` AND drop `noexcept` (or catch `std::system_error`) on move assignment. |
| **L-17** | Low | `src/VirtualKeyboard.hpp:22`, `src/VirtualKeyboard.cpp:62, 73-99` | *(Draft L-04, 2 no-op sub-claims removed)* Stores raw `int uinput_fd_{-1}` after releasing `FileDescriptor`, omits `EINTR`/partial `write()` handling, and never resets dead FD on `ENODEV`/`EIO`. **Fix:** Wrap in a `UinputHandle` RAII class, retry `EINTR`/handle partial writes, and close/reset on `ENODEV`/`EIO`. *(Note: `~VirtualKeyboard()` is implicitly `noexcept`, and `usetup = {}` guarantees trailing `'\0'`.)* |
| **L-18** | Low | `src/service/auth_engine.cpp:83, 865, 1355-1366` | *(Draft L-05)* `getActiveProvider()` checks `cv::ocl::haveOpenCL()` instead of tracking runtime CPU fallback (`active_provider_` member); lines 83 & 865 write to `std::cerr` instead of `log_warn()`. |
| **L-19** | Low | `src/service/main.cpp:38, 184, 197, 413, 555-561` | *(Draft L-06 + M-12 `active_client`)* `SET_LABEL` (`:184`) and `TRAIN_NEW` (`:197`) take only `req.args.at(1)` instead of `joinTailArgs`; `new_socket` initialized to `0` (`:555` -> `-1`); `addrlen` typed as `int` with `reinterpret_cast` (`:556` -> `socklen_t`); `BACKLOG = 5` (`:38` -> `32`); `int active_client` (`:413`) is main-thread-only today (no race), but `std::atomic<int>` is clean future-proofing. |
| **L-20** | Low | `src/cli/main.cpp:138-170, 233-242` | *(Draft L-07)* `get_current_user()` checks `SUDO_USER`/`USER` without `getuid() == 0` (UX issue only — daemon `SO_PEERCRED` drops cross-UID requests pre-camera); `:242` uses substring `existing.find(label)` (`"def"` matches `"default"` — split response tokens instead); CLI omits pre-IPC username/label validation. |
| **L-21** | Low | `src/pam/pam_linuxcampam.cpp:53-68, 133, 145-146` | *(Draft L-08)* `argv + argc` unguarded against `argv == nullptr \|\| argc <= 0`; `%d` used for unsigned `uid_t` (use `%u`); `PamResponseDeleter::operator()` missing `noexcept` (and prefer `explicit_bzero` under `__GLIBC_PREREQ(2, 25)`). |
| **L-22** | Low | `src/service/camera.cpp:309, 451, 534-538`, `src/service/camera_frames.cpp:72-125` | *(Draft L-09)* `Camera::~Camera() {}` -> `= default`; magic `1` -> `V4L2_EXPOSURE_MANUAL`; add read retry to non-IR `captureSingleOnSession()`; guard `std::isfinite(m.mean_brightness)` in `evaluateFrame()` for `CV_32F` frames. |
| **L-23** | Low | `src/service/auth_engine.hpp:18`, `src/service/config.hpp:12`, `src/common/device_validator.hpp:14, 47, 74-82`, `include/constants.hpp:26` | *(Draft L-10)* Global `namespace fs = std::filesystem;` in headers pollutes includers; `is_valid_udev_leaf(".")` returns `true`; `extractVideoDeviceId()` uses `std::stoi` instead of `std::from_chars`; `SECURE_FILE_MODE` is `int` instead of `mode_t`. |
| **L-24** | Low | `scripts/install.sh:53`, `CMakeLists.txt:6-17, 60-62, 172-173, 316-318`, `debian/` | *(Draft L-11, 2 sub-claims corrected)* `install.sh:53` creates `/etc/linuxcampam/users` without `chmod 700`; `CMakeLists.txt` adds `-D_FORTIFY_SOURCE=2` unconditionally (noisy `#warning` on `-O0` Debug, not fatal under plain `-Werror`), hook copy silently no-ops in git worktrees (`EXISTS(.git)` matches worktree file — use `git rev-parse --git-path hooks`), duplicated `# --- Testing ---` (`:172-173`), `cmake --install` overwrites `/etc/linuxcampam/config.ini` (`:316-318`), and stale `debian/` build artifacts. |
| **L-25** | Low | Multiple sources; `tests/test_auth_logic.cpp:454`, `tests/test_security.cpp:524` | *(Draft L-12 + L-13, stale items removed)* Unused includes: `pam_linuxcampam.cpp` (`<pwd.h>`, `<sys/socket.h>`, `<sys/un.h>`, `<unistd.h>`), `kde_lockscreen.hpp` (`<array>`), `ipc_protocol.hpp` (`<sys/time.h>`, `<unistd.h>`; modernize `<string.h>`/`<time.h>` to `<cstring>`/`<chrono>`), `spawn_guards.hpp` (`<cerrno>`), `config.cpp` (`<fcntl.h>`, `<iostream>`, `<sys/ioctl.h>`, `<unistd.h>`), `auth_engine.cpp` (`<linux/videodev2.h>`, `<sys/ioctl.h>`, `<cstdlib>`). Add default initializers to `SensorState` and `Request::cmd`. Replace wall-clock `sleep_for` in lockout tests (`test_auth_logic.cpp:454`, `test_security.cpp:524`) with an injectable clock or deadline-bounded polling, and add regression tests for `writeJsonAtomic` `0600`, symlinked `users_dir`, cross-UID pre-camera drop, and `>1 MiB` IPC cap. |
| **I-01** | Info | `src/pam/kde_lockscreen.hpp:61-63, 72-74` | `scan_text()` skips `@include`/`include`/`substack` directives; fails safe to `Legacy` mode. |
| **I-02** | Info | `src/pam/kde_lockscreen.hpp:149-155`, `src/pam/pam_linuxcampam.cpp:120-122` | *(NEW — P2-MISSED-5)* `scan_effective_stack()` re-reads up to 64 KiB from `/etc/pam.d/kde` or `/usr/lib/pam.d/kde` on every PAM auth attempt; consider process-lifetime caching inside long-lived display managers. |
| **I-03** | Info | `src/common/ipc_protocol.hpp:135-146, 203-204` | Host-endian IPC frame length (safe over local `AF_UNIX`; `htonl`/`ntohl` is cleaner for future transports); `_now_ms()` ignores `clock_gettime()` return code. |
| **I-04** | Info | `src/SensorFactory.hpp:22-26` | `registry_` keys on `std::string_view` (safe for static `"ITE8353"`; switch to `std::string` if dynamic registration is ever added). |
| **I-05** | Info | `src/parsers/Ite8353Parser.hpp:13-22` | `#pragma pack(push, 1)` compiler extension is guarded by `static_assert(sizeof(PayloadFormat) == 12)`. |
| **I-06** | Info | `.github/workflows/release.yml`, `.github/workflows/ci.yml` | Publish `SHA256SUMS` alongside `.deb` releases, scope `packages: write` to the packaging job only, and pin third-party GitHub Actions to commit SHAs. |

---

## 6. Complete C++17, RAII, Rule of Zero / Rule of Five Audit Matrix

Every class and struct in `src/` and `include/` (excluding third-party `include/json.hpp`):

| File | Class / Struct | Pattern | Compliance | Required / Recommended Action |
| :--- | :--- | :--- | :---: | :--- |
| `include/SensorParser.hpp` | `SensorState` | Rule of Zero | Pass (minor) | Add default member initializers (`= 0`, `= false`) (L-25) |
| `include/SensorParser.hpp` | `SensorParser` | Rule of Five | **Pass** | Virtual dtor `= default`, copy/move deleted |
| `src/SensorFactory.hpp` | `ISensorFactory` | Rule of Five | **Pass** | Virtual dtor `= default`, copy/move deleted |
| `src/SensorFactory.hpp` | `SensorFactory` | Rule of Zero (inherits deleted copy/move) | **Pass** | Consider `std::string` map key if dynamic registration is added (I-04) |
| `src/parsers/Ite8353Parser.hpp` | `PayloadFormat` | Rule of Zero (packed POD) | **Pass** | Guarded by `static_assert(sizeof(PayloadFormat) == 12)` (I-05) |
| `src/parsers/Ite8353Parser.hpp` | `Ite8353Parser` | Rule of Zero (`final`) | **Pass** | Add range checks `<= 100` / `<= 1` (M-17) |
| `src/ScopedWorker.hpp` | `ScopedWorker` | Rule of Five | Pass (minor) | Constrain forwarding ctor and drop `noexcept` on move-assign (L-16) |
| `src/HardwareManager.hpp` | `HardwareId` | Rule of Zero | **Pass** | Clean value type; `static_cast<unsigned char>` correct |
| `src/HardwareManager.hpp` | `HardwareManager` | Rule of Five | **Pass** | Validate `i2c_address` and always reset state in `release_sensor()` (M-14) |
| `src/PresenceTripwire.hpp` | `PresenceTripwireHidOps` | Rule of Zero | **Pass** | `noexcept` contract documented |
| `src/PresenceTripwire.hpp` | `PresenceTripwire` | Rule of Five | **Pass** | Guard restart-without-stop and `noexcept` throws (M-05) |
| `src/VirtualKeyboard.hpp` | `VirtualKeyboard` | Rule of Five | Needs cleanup | Wrap raw `uinput_fd_` in `UinputHandle` RAII class (L-17) |
| `src/common/resources.hpp` | `FileCloser` | Rule of Zero | **Pass** | Stateless `noexcept` deleter |
| `src/common/resources.hpp` | `FileDescriptor` | Rule of Five | Needs fix | Remove implicit `operator int()`, add `explicit operator bool()` (L-02) |
| `src/common/spawn_guards.hpp` | `SpawnFileActionsGuard` | Rule of Five | Needs fix | Guard double `init()`, return `nullptr` if inactive (L-08) |
| `src/common/spawn_guards.hpp` | `SpawnAttrGuard` | Rule of Five | Needs fix | Guard double `init()`, return `nullptr` if inactive (L-08) |
| `src/common/spawn_guards.hpp` | `DirCloser` | Rule of Zero | **Pass** | Stateless `noexcept` deleter |
| `src/common/ipc_protocol.hpp` | `Request` | Rule of Zero | Pass (minor) | Default-init `cmd = Command::UNKNOWN` (L-25); harden `serialize()` (L-05) |
| `src/common/device_validator.hpp` | `CameraPathInfo`, `DevicePathOps` | Rule of Zero | **Pass** | Aggregate structs |
| `src/pam/pam_config.hpp` | `PamConfig`, `PamConfigState` | Rule of Zero | **Pass** | Aggregate structs |
| `src/pam/kde_lockscreen.hpp` | `StackInfo`, `Decision` | Rule of Zero | **Pass** | Aggregate structs |
| `src/pam/pam_linuxcampam.cpp` | `SyslogManager` | Rule of Five | **Remove** | Replace with `pam_syslog()` across all 18 call sites (M-01) |
| `src/pam/pam_linuxcampam.cpp` | `PamResponseDeleter` | Rule of Zero | Pass (minor) | Mark `operator()` `noexcept`, prefer `explicit_bzero` (L-21) |
| `src/service/auth_engine.hpp` | `AuthResult`, `ActiveCamera`, `LockoutState` | Rule of Zero | **Pass** | Aggregate / owning RAII members |
| `src/service/auth_engine.hpp` | `AuthEngine` | Rule of Five | **Pass** | Change `~AuthEngine() {}` to `= default`; fix `loadModels()` partial cleanup (H-06) |
| `src/service/config.hpp` | `Configuration`, `CameraDefinition` | Rule of Zero | **Pass** | Pure owning STL members |
| `src/service/utils.hpp` | `ICameraBackend`, `RealCameraBackend` | Rule of Five / Zero | **Pass** | Virtual dtor `= default`, copy/move deleted on base |
| `src/service/utils.cpp` | `ArgvGuard` | Rule of Five | **Remove** | Replace raw `strdup`/`free` with `std::vector<char*>` views into `args` (L-15) |
| `src/service/icamera.hpp` | `ICamera` | Rule of Five | **Pass** | Virtual dtor `= default`, copy/move deleted, `[[nodiscard]]` |
| `src/service/camera.hpp` | `ICameraSession`, `Camera` | Rule of Five | **Pass** | Add `[[nodiscard]]` on session bools; `~Camera() = default` (L-22) |
| `src/service/camera.cpp` | `DefaultCameraSession`, `ExposureRestoreGuard` | Rule of Five | **Pass** | Fix negative V4L2 exposure restore (M-16) and `O_NOFOLLOW` (L-11) |
| `src/service/camera_frames.hpp` | `CapturePolicy`, `FrameMetrics`, `Candidate`, `CandidateBurst`, `PhasePartition`, `LitFrameCollection`, `IrFramePair` | Rule of Zero | **Pass** | All 7 structs are pure aggregate value types |
| `src/service/deadline_worker.hpp` | `DeadlineWorker` | Rule of Five | **Pass** | Fix `dup2(3,3)` CLOEXEC trap & adopt `Spawn*Guard` (H-04) |
| `src/service/logger.hpp` | `ILogger`, `SyslogLogger`, `Logger` | Rule of Five / All-static | **Pass** | Change `log_*` `constexpr` -> `inline`, `#include <sstream>`, sanitize control chars (L-14, M-13) |
| `src/service/presence_actions.hpp` | `PresenceActions` | Rule of Five (moves implicitly suppressed) | Pass (minor) | User dtor + deleted copies already suppress moves (`[class.copy.ctor]/6`); add explicit `= delete` move ops for `AGENTS.md §5` style clarity |

---

## 7. Prioritized Improvement Roadmap

### P0 — Immediate Security & Stability Fixes

1. **Supply-chain & installer integrity (`scripts/download_models.sh`, `scripts/install.sh`, `scripts/install_ir_emitter.sh`, `CMakeLists.txt`):**
   - Pin immutable revision URLs and verify SHA-256 checksums for existing and new ONNX models (**C-01**), `hidapi`, and `opencv-4.12.0.zip` (**M-18**).
   - Eliminate `/tmp/cargo/bin` `PATH` hijacking, predictable `/tmp` paths, unpinned fork cloning, and `curl | sh` in `install_ir_emitter.sh` (**C-02**).
2. **Daemon stability, DoS & subprocess isolation (`main.cpp`, `deadline_worker.cpp`, `auth_engine.cpp`, `utils.cpp`):**
   - Add monotonic deadline + `POSIX_SPAWN_SETPGROUP` + `addCloseFrom` to `execute_command_spawn()` (**H-01**).
   - Gate empty-user `TEST_AUTH` and `GET_CONFIG` to `cred.uid == 0`, and cache `getIREmitterVersion()` (**H-02**).
   - Replace throwing `std::filesystem` startup/init/enumeration calls with `std::error_code` + `it.increment(ec)` (**H-03**).
   - Fix `DeadlineWorker` `child == CHANNEL_FD` `dup2(3,3)` CLOEXEC trap, adopt `Spawn*Guard` + `addCloseFrom`, and clamp poll timeout to `INT_MAX` (**H-04**).
   - Replace `umask()` + `cv::imwrite()` in `saveDiagnosticImageSafe()` with `try/catch(cv::Exception)` `cv::imencode()` + dedicated `writeFileAtomic()` (**H-05**).
   - Release both `detector` and `recognizer` on `loadModels()` error and check `!detector || !recognizer` in `ensureModelsLoaded()` (**H-06**).
3. **Systemd & CI verification gates (`scripts/linuxcampam.service.in`, `.clang-tidy`, `.github/workflows/`):**
   - Template and harden the systemd unit with `-` optional `ReadWritePaths` prefixes and `@CMAKE_INSTALL_FULL_BINDIR@` (**H-07**).
   - Fix `.clang-tidy` to pure POSIX ERE (**M-15**), clean the 5 surfaced header diagnostics, and enable ASan/UBSan (`-fno-sanitize-recover=all`), `run-clang-tidy`, and `clang-format` in CI (**H-08**).

### P1 — PAM, Config & Daemon Hardening

4. **PAM & IPC correctness (`pam_linuxcampam.cpp`, `pam_config.hpp`, `config_parser.hpp`, `ipc_protocol.hpp`):**
   - Remove `SyslogManager`, migrate all 18 `syslog()` calls to `pam_syslog()` without GNU `%m` (**M-01**), enforce exact `resp == "AUTH_SUCCESS"` (**M-02**), and return `PAM_IGNORE` from `pam_sm_acct_mgmt()` (**L-09**).
   - Fix strict ISO C++17 compilation (`CMAKE_CXX_EXTENSIONS OFF`, remove C++20 designated initializers, **M-06**).
   - Fix `ipc_protocol.hpp` `EINTR`, `kMaxFrameSize`, `ETIMEDOUT`, and atomic `recv_message` (**M-04**).
   - Unify config parsing fail-closed: duplicate-key rejection, explicit `Security -> Auth -> General` precedence, `parse_uint32_strict` with `<cstdint>` and `uid_t max - 1`, `MIN_AUTH_THRESHOLD = 0.2f`, `Camera.type`/`Camera.id` validation (preserving RGB-only `ADAPTIVE`), and updated unit tests in the same PR (**M-03**, **M-09**).
5. **AuthEngine, daemon event loop & hardware resilience:**
   - Fix post-expiry lockout reset (**M-07**) and separate credential lockout from a per-UID request rate limiter (**M-08**).
   - Harden `loadUserJsonSafe()`/`embeddingArray()`/`writeJsonAtomic()` (`O_NOFOLLOW | O_DIRECTORY`, `st_uid == geteuid()`, `fchmod(0700)`, preserving legacy labels) (**M-10**), fix OpenCL failed-load state (**M-11**), validate `_pending_*` & zero-camera enrollment (**M-12**).
   - Migrate `select()` to `poll()` and eliminate the 2s serial connect-without-send stall (**M-13**); fix `PresenceTripwire` `noexcept` throws (**M-05**), `HardwareManager::release_sensor()` state reset (**M-14**), negative V4L2 exposure restore (**M-16**), `Ite8353Parser` bounds (**M-17**), and `RealCameraBackend` `V4L2_CAP_DEVICE_CAPS` (**M-19**).

### P2 — Architecture, Testability & Release Hygiene

6. **Consolidate subprocess management (`src/common/subprocess.hpp`):** Unify `DeadlineWorker`, `Camera::triggerIrEmitter()`, `getIREmitterVersion()`, and `execute_command_spawn()` into one audited `runSubprocessWithDeadline()` helper.
7. **Length-prefixed IPC arguments (Protocol v2):** Replace space-delimited argument serialization (`Request::serialize()`) with length-prefixed argument vectors to eliminate truncation/token-splitting drift (**L-05**, **L-19**).
8. **Deterministic tests & release signing:** Inject a test steady clock into `AuthEngine` to remove wall-clock `sleep_for` waits (**L-25**), add regression tests for atomic `0600` writes / symlink rejection / cross-UID pre-camera drop / `>1 MiB` IPC cap, and publish `SHA256SUMS` with pinned GitHub Actions (**I-06**).

---

## 8. Cross-Check, Inter-Agent Debate & Adjudication Record

### Swarm Participants

| Seat | Agent Runtime & Model | Primary Audit Role | Cross-Check & Debate Ownership |
| :--- | :--- | :--- | :--- |
| **Coordinator / Judge** (`shell`) | Antigravity CLI — Gemini 4 Neon (XHigh) | Architecture synthesis, empirical proofs, final adjudication | Compiler/kernel probes (`dup2`, `-std=c++17 -pedantic-errors`, `clang-tidy` ERE, `ScopedWorker`), final rulings on D-01–D-14 |
| **`panel 2`** (`worker-p2-deepseek`) | OpenCode — DeepSeek V4.1 Flash (High) | Domain 2 (`auth_engine`, `config`, `utils`) | Cross-checked Domain 1; debated D-01–D-07, D-12; empirical GCC 15.2 `from_chars` & OpenCV 4.10 `cv::normalize` proofs |
| **`panel 3`** (`worker-p3-glm`) | Mistral Vibe — GLM 5.3 Flash (Max) | Domain 3 (`main`, `camera`, `deadline_worker`, `logger`, `presence_actions`) | Cross-checked Domains 4 & 5 + `EV_SYN`/`SUDO_USER`; debated D-08, D-09, D-11–D-14; C++17 `seq_cst` & kernel `uinput` proofs |
| **`panel 4`** (`worker-p4-gemini`) | Antigravity CLI — Gemini 4 Neon (Medium) | Domain 1 (`pam/`, `common/`) | Cross-checked Domain 2 (`auth_engine`/`config`); debated D-01–D-07, D-10; uncovered **H-06** (`loadModels()` partial poison) |
| **`panel 5`** (`worker-p5-nemotron`) | OpenCode — Nemotron 3.5 Super VL (XHigh) | Domain 4 (`HardwareManager`, `PresenceTripwire`, `VirtualKeyboard`, `cli/`) | Cross-checked Domain 3; debated D-08, D-10, D-12–D-14; uncovered 2s connect-without-send DoS (**M-13**) |
| **`panel 6`** (`worker-p6-glm-low`) | Mistral Vibe — GLM 5.3 Flash (Low) | Domain 5 (`CMakeLists`, packaging, scripts, CI, tests) | Cross-checked Section 6 Matrix, `L-12` headers & all C++17 fix snippets; debated D-01, D-02, D-05, D-06, D-09, D-11, D-14; caught `.clang-tidy` ERE lookahead bug |

### Adjudicated Debate Rulings (Docket D-01 through D-14)

| Docket | Topic | Participant Positions & Key Proofs | Final Judge Ruling |
| :--- | :--- | :--- | :--- |
| **D-01** | Domain 1 severity calibration & `M-02`/`M-07` accuracy | `panel 2` proved glibc locks `syslog` (`H-01`), `pam_get_user(3)` guarantees non-null on `PAM_SUCCESS` (`H-02`), no daemon response embeds `"AUTH_SUCCESS"` (`H-03`), `FileDescriptor` deleted copy ctor blocks `FileDescriptor copy(existing_fd)` (`M-02`), and `socket_client.hpp:31` already retries `poll()` on `EINTR` (`M-07`). `panel 4` and `panel 6` **conceded** all factual corrections and downgrades. | **Adopted.** Reclassified Draft `H-01/H-03/H-04/H-05` -> **M-01..M-04**, Draft `H-02` -> **L-01**, Draft `M-02..M-08` -> **L-02..L-08**; corrected all 18 `syslog()` call sites + `%m` and fixed `H-04`/`H-05` includes (`<cstdint>`, `<cerrno>`, `<climits>`, `<cstring>`, `_now_ms()`). |
| **D-02** | Fail-closed config vs unit tests & `P2-MISSED-1..3` | `panel 2` proved duplicate INI keys are silently last-wins (`config_parser.hpp:78`, exposing misnamed `InvalidNumbersFallbackToFirstValid`), `pam_config.hpp:74-82` scans `std::map` alphabetically, and `pam_sm_acct_mgmt` returns `PAM_SUCCESS`. `panel 4` & `panel 6` **confirmed** all three and endorsed strict fail-closed rejection with unit-test updates in the same PR. | **Adopted.** Folded `P2-MISSED-1` & `P2-MISSED-2` into **M-03** (Medium) and `P2-MISSED-3` into **L-09** (Low); mandated updating the 4 legacy fallback tests (`test_pam_logic.cpp:67-94`, `test_config_parsing.cpp:227-233`, `test_auth_logic.cpp:410-431`) alongside the fail-closed fix. |
| **D-03** | `D2-H2`: Lockout on hardware / timeout / policy failures | `panel 2` originally rated High and excluded `kTimeout`/`kPolicy`/`kHardware`. `panel 4` **disputed** (DoS risk on single-threaded daemon; password fallback stays open). In Round 2, `panel 2` **amended** to a two-layer model (credential lockout for `kCredentialMismatch`+`kNoFace`, per-UID rate limiter for `kTimeout`/`kPolicy`/`kHardware`, exempt `kInternal`). | **Adopted two-layer compromise as M-08 (Medium).** Preserves DoS protection while stopping hardware/proximity glitches from tripping credential lockout. |
| **D-04** | `D2-H3` Part 2: Requiring an IR camera under `ADAPTIVE` | `panel 4` proved `config.cpp:325-336` and `tests/test_auth_logic.cpp:48-63` intentionally support RGB-only laptops under default `ADAPTIVE`. `panel 2` **conceded** and withdrew Part 2. | **Part 1 adopted (M-09), Part 2 withdrawn.** Normalize/allowlist `Camera.type` to `{"ir","rgb","generic"}`; do not reject RGB-only `ADAPTIVE` configs. |
| **D-05** | `D2-H5` & `D2-M11`: `users_dir` & `config.ini` hardening | `panel 4` & `panel 6` proved `st_uid != 0` breaks non-root `ctest`, pre-`fchmod` `S_IWGRP` breaks `umask 0002`, `O_NOFOLLOW` breaks NixOS symlinks, `chattr +i` is optional, and `fdopen`/`ifstream` is invalid C++17. `panel 2` **conceded** and endorsed `panel 4`'s compromise plus post-`fchmod` verification. | **Adopted compromise in M-10 (`users_dir`) and L-10 (`config.ini`).** Uses `O_NOFOLLOW \| O_DIRECTORY` + `st_uid == geteuid()` + `fchmod(0700)` for `users_dir`, and `geteuid() == 0` check + `FileDescriptor` 1 MiB read into `std::istringstream` for `config.ini`. |
| **D-06** | `H-11` vs `D2-H11`: `saveDiagnosticImageSafe()` design | `panel 4` & `panel 6` showed `open(O_NOFOLLOW)` + `close()` + `cv::imwrite()` + `::chmod()` retains a TOCTOU symlink-swap window; `panel 2` **conceded**. `panel 6` also caught nonexistent `writeFileAtomic` symbol; `panel 4` caught missing `try/catch(cv::Exception)` and `log_dir` `chmod 0700` hazard. | **Adopted refined `cv::imencode` + atomic write as H-05 (High).** Factor generic `writeFileAtomic` out of `writeJsonAtomic` without `chmod 0700` on `log_dir`. |
| **D-07** | `D2-H10`: `trainUser()` legacy labels & non-UTF-8 `dump()` | `panel 4` proved `auth_engine.cpp:1057-1075` only refines already-parsed labels (never injects raw arg into `j`) and unconditional `isValidLabel` breaks `LegacyLabelCompatibilityAndNewLabelValidation` (`test_auth_logic.cpp:1244`). `panel 2` **conceded**. | **Sub-claim refuted; safe guards adopted in M-10.** Catch `json::exception`, guard `"created"`/`is_array()`, use `error_handler_t::replace`; keep legacy label refinement compatible. |
| **D-08** | `H-10`: `PresenceTripwire` restart mechanics & severity | Coordinator verified `PresenceTripwire.hpp:61` IS `std::atomic<bool> running_{false};`. `panel 3` **conceded** its plain-`bool` error and proved `seq_cst` sync prevents a `poll_loop` race after `:87`; `panel 3` and `panel 5` converged on **Medium** (real `noexcept` throw crashes at `:29, 78, 86`; no in-tree restart caller at `main.cpp:482`). | **Reclassified to M-05 (Medium) with exact mechanics.** Dropped plain-`bool`, stranded-thread, and post-`:87` use-after-close claims; retained `noexcept` throw guards and explicit `stop()`-before-restart check. |
| **D-09** | `H-12`: Hardened systemd unit boot-breaking catches | `panel 3` proved unprefixed `ReadWritePaths=/root/.cache/opencv` fails startup when absent (`systemd.exec(5)`) and hardcoded `/usr/bin/detect_opencl.sh` breaks `scripts/install.sh` (`/usr/local/bin`). `panel 6` **conceded** both and proposed CMake `configure_file` (`@CMAKE_INSTALL_FULL_BINDIR@`). Coordinator flagged not locking `CapabilityBoundingSet=` empty without live I2C/uinput/socket testing. | **Adopted refined unit as H-07 (High).** Prefixed optional paths with `-`, templated `@CMAKE_INSTALL_FULL_BINDIR@`, kept `ProtectKernelTunables=no` and OpenCL JIT compatibility. |
| **D-10** | `M-15`: `stat()` vs `lstat()` & `O_NOFOLLOW` | Coordinator caught `panel 5`'s factual error (`isStandardVideoDeviceString()` at `device_validator.hpp:29-37` only matches `/dev/video[0-9]+`, not `/dev/v4l/by-id/*`) and noted missing `O_NOFOLLOW` at `camera.cpp:63`. `panel 5` **conceded** the error and endorsed `O_NOFOLLOW` (Low) + negative exposure (Medium); `panel 4` **amended** `lstat()`/`O_NOFOLLOW` to Low defense-in-depth. | **Split cleanly:** negative V4L2 exposure stays **M-16 (Medium)**; `camera.cpp:63` `O_NOFOLLOW` and canonical `lstat()` moved to **L-11 (Low)**. |
| **D-11** | `M-14`: `.clang-tidy` `HeaderFilterRegex` POSIX ERE | `panel 6` flagged and Coordinator empirically proved LLVM rejects `(?!json\.hpp)` in POSIX ERE, hiding 5 real header errors. `panel 3` **conceded**. Coordinator rejected `panel 6`'s `[^r]/` regex trick (fails if repo parent dir ends in `r`, e.g., `/home/builder/src`). | **Adopted `'(^\|/)(src/\|include/(constants\|SensorParser)\.hpp)'` as M-15 (Medium).** Pure POSIX ERE, excludes `json.hpp`, and empirically verified to surface real header diagnostics. |
| **D-12** | New missed findings (`P4-MISSED-1..5`, `P5-MISSED-1..3`) & `active_client` | `panel 3` verified `active_client` (`main.cpp:413`) is main-thread-only (amended to Low) and **confirmed** `P5-MISSED-1..3`. `panel 2` **confirmed** `P4-MISSED-1` (High — permanently bricks face auth under default `model_keep_alive_sec=0`), reproduced `P4-MISSED-4` on OpenCV 4.10, and verified `P4-MISSED-2, 3, 5`. | **All confirmed & merged:** `P4-MISSED-1` -> **H-06**, `P5-MISSED-2` -> **M-13**, `P4-MISSED-3` -> **M-19**, `P5-MISSED-1` -> **H-01**, `P5-MISSED-3` -> **H-04** (with `<climits>`), `P4-MISSED-2/4/5` -> **L-12**, `active_client` -> **L-19**. |
| **D-13** | Contested Domain 4 claims (`EV_SYN` & `SUDO_USER`) | `panel 3` and Coordinator proved Linux kernel `drivers/input/input.c` (`input_allocate_device`) sets `EV_SYN` automatically (`uinput` write never `EINVAL`), and daemon `SO_PEERCRED` (`main.cpp:85-104`) blocks `SUDO_USER` privilege escalation pre-camera. `panel 5` **conceded** both. | **`EV_SYN` refuted (removed); `SUDO_USER` confirmed Low UX (L-20).** |
| **D-14** | Section 6 Matrix & strict C++17 verification | `panel 6` audited all classes and new missed-item snippets: added `Logger` & `PayloadFormat`, replaced phantom `BurstReadResult` with `CandidateBurst`/`PhasePartition`/`IrFramePair`, caught missing `<climits>` in `deadline_worker.cpp`. `panel 3`, `panel 5`, and `panel 6` agreed `PresenceActions` is already implicitly non-movable (`Pass (minor)`). | **Adopted all matrix and C++17 header fixes.** Every snippet in Sections 2–4 verified strict ISO C++17 with complete include requirements. |

### Refuted & Withdrawn Claims (Excluded from Findings)

1. **`VirtualKeyboard` missing `UI_SET_EVBIT(EV_SYN)`:** Refuted by kernel `input_allocate_device()` (`__set_bit(EV_SYN, dev->evbit)`) and `Documentation/input/uinput.rst`; existing `EV_KEY` + `KEY_WAKEUP` registration matches `AGENTS.md §2.6` (`panel 5` conceded in D-13).
2. **`D2-H3` Part 2 (`ADAPTIVE` must fail closed without an IR camera):** Refuted by `config.cpp:325-336` and `tests/test_auth_logic.cpp:48-63` (`panel 2` conceded in D-04).
3. **`D2-H10` non-UTF-8 `trainUser()` argument reaching `j.dump(4)`:** Refuted by `auth_engine.cpp:1057-1075, 1171-1173`; unconditional `isValidLabel` breaks `LegacyLabelCompatibilityAndNewLabelValidation` (`panel 2` conceded in D-07).
4. **`FileDescriptor copy(existing_fd)` compiling via `operator int()`:** Refuted by deleted copy constructor at `src/common/resources.hpp:22` (`panel 4` & `panel 6` conceded in D-01).
5. **`PresenceTripwire::running_` plain-`bool` data race & stranded thread on overwrite:** Refuted by `std::atomic<bool> running_{false}` (`PresenceTripwire.hpp:61`) and `ScopedWorker::operator=` joining before move (`panel 3` & `panel 5` conceded in D-08).
6. **`.clang-tidy` `(?!json\.hpp)` lookahead fix & `socket_client.hpp` `poll()` missing `EINTR`:** Refuted by LLVM POSIX ERE empirical test (`panel 3` conceded in D-11) and `socket_client.hpp:31` (`panel 6` conceded in D-01).
7. **Stale/no-op nits dropped during cross-check:** `tests/test_camera.cpp` `<stdexcept>` (not present, `panel 6`), `ipc_protocol.hpp` `<string.h>`/`<time.h>` marked "unused" (used, modernize instead, `panel 6`), `~VirtualKeyboard() noexcept` and `usetup.name` NUL termination (already guaranteed in C++17, `panel 3`), and `-D_FORTIFY_SOURCE=2` `#warning` / worktree `.git` breaking builds (`panel 3`).
