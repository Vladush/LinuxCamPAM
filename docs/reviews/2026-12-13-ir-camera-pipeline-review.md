# Alignment Review: IR Camera Pipeline Fixes

- **Date:** 2026-12-13
- **Branch:** `feat/ir-camera-pipeline-fixes`
- **Reviewed changes:** all staged and unstaged working-tree changes against `HEAD`
- **Reference:** prior review findings `F-01` through `F-20`
- **Status:** review only; no production code changes were made

## 1. Scope and verification

Reviewed the current uncommitted changes against the prior review findings
`F-01` through `F-20`:

- 27 modified files in `git diff HEAD`
- 2 untracked files: `tests/test_utils.cpp` and this review artifact
- Staged and unstaged changes combined

Verification performed:

| Check | Command | Result |
| :--- | :--- | :--- |
| Build | `cmake --build build -j$(nproc)` | Success |
| Unit tests | `./build/linuxcampam_tests` | 262/262 passed |
| Whitespace | `git diff HEAD --check` | Clean |

No files were modified during the review.

## 2. Overall verdict

The fixes align very well with the review. Almost every original finding is now
fully addressed, several with better designs than suggested:

- Ambient subtraction was removed as a dead API instead of being partially
  wired.
- `CapturePolicy` replaced the swappable positional parameters.
- `ExposureRestoreGuard` is a solid RAII implementation.
- `getIREmitterVersion()` was restored as a deadline-bounded,
  process-group-reaped helper with tests.
- `DevicePathOps` injection makes `S_ISCHR` validation testable without root.
- Legacy label compatibility is handled explicitly.
- IR burst retries, overexposure filtering, and structured
  `LitFrameCollection` reasons were added.

Two items are only partially addressed, and a few small residual issues remain.

## 3. Finding-by-finding alignment

| Finding | Status | Assessment |
| :--- | :--- | :--- |
| F-01 `getIREmitterVersion()` stub | Addressed | Fully reimplemented with `posix_spawn`, `O_CLOEXEC` pipes, deadlines, process-group reaping, path validation, control-character rejection, and tests |
| F-02 `HardwareManager` seize state | Addressed | Separate `seized_` flag, saved value written only after success, `hid_id` cleared on failure, restore tested |
| F-03 Unchecked YuNet access | Addressed | Shape/type/finite-score checks added; detection exception caught; dead `num_faces < 1` removed |
| F-04 2-channel `evaluateFrame()` throw | Addressed | Explicit 1/3/4-channel and 8U/32F validation; tests cover 2-, 4-, 5-channel and 16U |
| F-05 Dead ambient-subtraction flag | Addressed | API, constructor parameter, config fields, and `AuthEngine` plumbing removed; config still rejects enabling the deferred key |
| F-06 Vacuous IR tests | Addressed | Varying-ambient tests now assert fail-closed; new clean-strobe test asserts exact collected frames |
| F-07 Embedding validation | Addressed | 128-dimension and finite-value checks in generation, storage, matching, and training; malformed-data tests added |
| F-08 Burst completeness | Partially addressed | Bounded reads, dropped-read tracking, and one retry added; incomplete bursts still fail closed by design. Reasonable, but no best-effort mode |
| F-09 Overexposure ignored | Addressed | Overexposed frames and zero-quality frames are filtered in both selection and averaging |
| F-10 HDR exception safety | Addressed | `ExposureRestoreGuard`, restore-failure handling, `cv::Exception` catch, and fallback tests added |
| F-11 Path/index TOCTOU | Addressed | Opens by canonical path and validates `S_ISCHR`; residual stat/open race remains inherent but much narrower |
| F-12 Label charset compatibility | Addressed | Separate `isValidLabel`, legacy-label refinement/removal support, joined CLI label arguments, tests |
| F-13 Duplicate `[Hardware]` / stale docs | Addressed | Duplicate section removed, mandatory defaults documented, man page and CHANGELOG updated |
| F-14 Null session / stale reads | Addressed | Null factory and read-result checks added across capture paths, with tests |
| F-15 `ICameraSession` Rule of Five | Addressed | Copy/move members explicitly deleted on `ICameraSession` and `DefaultCameraSession` |
| F-16 Dead constants / copies | Addressed | `MAX_BURST_CANDIDATES` and `MIN_BURST_CANDIDATES` now used; unused phase constants removed; clone usage reduced |
| F-17 `averageFrames()` silent drops | Addressed | Now rejects mixed empty/size/type frames; tests added |
| F-18 Dead config logic | Addressed | Conflict branch removed, HDR normalization centralized, per-camera values normalized and tested |
| F-19 Header/style cleanup | Mostly addressed | `icamera.hpp` include, `size_t`, duplicate `using`, stale comment, and `utils.cpp` include fixed; two small residuals below |
| F-20 Test gaps | Addressed | Added `test_utils`, hardware restore/failure tests, validator injection tests, production label/embedding validation tests, camera retry/HDR tests |

## 4. Remaining partial item

### F-08: IR bursts still reject incomplete captures

`src/service/camera_frames.cpp:308-309`

```cpp
if (!burst.complete) {
  return {{}, "Incomplete burst (dropped or mismatched frame)"};
}
```

`Camera` now retries once at the capture layer, and `dropped_reads` is tracked.
This is a reasonable fail-closed compromise. The only residual difference from
the recommendation is that direct `collectLitFramesResult()` or
`selectBestLitFrame()` callers cannot request best-effort collection with a
minimum viable frame count. If that behavior is intentional, document it as
such; the CHANGELOG and configuration docs already describe the retry and
strictness.

## 5. Residual issues introduced or still present

### 5.1 Unused `<stdexcept>` include in `tests/test_camera.cpp`

The attached clangd diagnostic is correct:

- `tests/test_camera.cpp:7` includes `<stdexcept>`
- No `std::invalid_argument`, `std::runtime_error`, or other exception type from
  that header is used in the file

Remove the include, or add the intended exception-path test that justifies it.

### 5.2 `src/service/utils.hpp` has no newline at end of file

The final bytes end with:

```text
}; // namespace linuxcampam
```

without a trailing newline. This is a small style and consistency issue; add the
final newline.

### 5.3 Malformed `label` fields can still throw in verification

`src/service/auth_engine.cpp:605`

```cpp
const std::string entry_label = entry.value("label", "unknown");
```

If an entry has a `label` of a non-string JSON type, `value()` can throw
`json::type_error`. That call is outside the `try_add_embedding` try/catch, so a
malformed user profile can still escape `verifyUserCore()` as an exception. The
same pattern exists in label comparisons in `setLabel` and `trainUser`
(`entry.value("label", ...)` on non-object array entries).

Suggested hardening: check `entry.is_object()` and `label.is_string()` before
extracting, or wrap the whole per-entry parse in the existing catch.

### 5.4 `triggerIrEmitter()` remains outside the process-group fix

`src/service/camera.cpp:186,213,235`

The restored `getIREmitterVersion()` helper correctly uses
`POSIX_SPAWN_SETPGROUP` and `kill(-pid, SIGKILL)`, but
`Camera::triggerIrEmitter()` still:

- calls `posix_spawn` without `POSIX_SPAWN_SETPGROUP`;
- kills only `pid`, not its process group;
- inherits the daemon environment and any non-`CLOEXEC` descriptors.

This was not one of the numbered findings, but it is the same
subprocess-isolation concern from the project guidelines. Consider applying the
same process-group and descriptor hygiene there.

### 5.5 `getIREmitterVersion()` file-descriptor edge cases

The new implementation is solid. Two low-risk edges remain:

- If `pipe2()` returns fd `0`, `1`, or `2` because standard descriptors were
  closed, the `addopen(STDIN/STDERR)` plus `addclose(read_fd/write_fd)` ordering
  can close a just-installed standard stream.
- `posix_spawn_file_actions` do not close all unrelated inherited descriptors;
  the child can still inherit daemon descriptors that lack `CLOEXEC`.

These are unlikely in the daemon's normal environment but worth a hardening
pass.

### 5.6 `resolveCameraPath()` still ignores the `error_code` from `fs::exists`

`src/common/device_validator.hpp`

The new `DevicePathOps` injection is good, but the default path still does:

```cpp
if (fs::exists(p, ec)) { ... }
```

without inspecting `ec` before falling through. A permission or I/O error is
treated as "path does not exist". This is fail-closed for
`require_char_device = true`, but the distinction is lost. Minor.

### 5.7 `test_utils.cpp` subreaper test can be environment-sensitive

`tests/test_utils.cpp:114`

```cpp
ASSERT_TRUE(subreaper.active);
```

On runners where `prctl(PR_SET_CHILD_SUBREAPER)` is blocked by seccomp, the
whole test fails rather than skipping. Prefer `GTEST_SKIP()` when the subreaper
cannot be enabled.

### 5.8 `enroll_average_frames = 0` remains a breaking change

The review noted this under F-18. The new bounds validation still rejects `0`,
which previously meant "use the global value" for per-camera settings. This is
documented as 1–15 now, so it may be intentional, but it is worth explicitly
confirming as a deliberate breaking change.

## 6. Positive observations

- The new `CapturePolicy` and `LitFrameCollection` APIs are a clear improvement
  over the old positional-argument interfaces.
- `ExposureRestoreGuard` correctly enforces restore on exceptions and records
  when manual exposure can no longer be trusted.
- The restored `getIREmitterVersion()` has strong tests for success, non-zero
  exit, control characters, unsafe paths, timeout, and grandchild reaping.
- `DevicePathOps` makes the `S_ISCHR` check testable without requiring root or
  real device nodes.
- The camera tests now cover null sessions, stale reads, retry-once behavior,
  HDR restore failures, and path-based opening.
- The legacy-label compatibility behavior is tested end to end through `train`,
  `remove`, and `setLabel`.
- Documentation and CHANGELOG were updated consistently with the behavioral
  changes.

## 7. Recommended follow-up order

1. Remove the unused `<stdexcept>` include and add the missing newline in
   `utils.hpp`.
2. Harden JSON label extraction in `verifyUserCore()` and `trainUser()` against
   non-string labels.
3. Apply the process-group spawn/reap pattern to `triggerIrEmitter()`.
4. Consider `GTEST_SKIP()` for the subreaper test on restricted runners.
5. Decide explicitly whether `enroll_average_frames = 0` should remain supported
   or stay a documented breaking change.
