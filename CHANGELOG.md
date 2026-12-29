# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [0.10.1] - 2026-12-28

### Fixed

- **Debian/Ubuntu upgrade service restart**: Pass `--no-stop-on-upgrade` to `dh_installsystemd` so `preinst` no longer stops `linuxcampam.service` before `postinst` calls `systemctl try-restart`. Active services now restart cleanly across upgrades while intentionally stopped services remain stopped (#115).

## [0.10.0] - 2026-12-28

### Security

- **Hardened static OpenCV**: The static OpenCV libraries, with the bundled libjpeg, are now built with `-fstack-protector-strong` and `_FORTIFY_SOURCE`. The root daemon uses them to decode camera frames. Before, the package build did not pass these flags to OpenCV. For a source build, run `./scripts/build_opencv.sh` again (#105).
- **Face images are no longer saved by default**: The shipped `config.ini` had `save_fail_images = true`, so failed attempts and failed enrollments left photos of faces in `/var/log/linuxcampam`. The line is a comment now and the default `false` applies. An upgrade does not change a `config.ini` that you edited: check `[Storage]` there, and delete old images (#101).
- **Purge**: `apt purge` now deletes `/var/log/linuxcampam` and `/var/log/linuxcampam.log`, and says that the face data of enrolled users stays in `/etc/linuxcampam/users`. It also deletes the directories that the package itself now uses, `/var/backups/linuxcampam` and `/var/lib/linuxcampam`. When the Arch package is removed, it names `/etc/linuxcampam/users` and `/var/log/linuxcampam`, which it keeps (#101).
- **Remote logins**: The PAM module no longer runs face authentication for remote sessions (`sshd`, `cockpit`, `xrdp-sesman`, `remote`, or a non-local `PAM_RHOST`); these fall back to the password. New `allow_remote_sessions` setting (default `false`).
- **`sudo` inside a remote session**: The PAM module now also asks logind whether the calling process belongs to a remote session, and leaves face authentication out if it does. Before, `sudo`, `su` or `pkexec` inside an SSH session counted as local, because they name no remote host, so the person at the camera could authenticate a command that somebody else typed over SSH. A process that does not belong to a login at the machine (for example one that the systemd user manager started, a login screen, or a cron or at job) falls back to the password while the user has a remote session open. `allow_remote_sessions = true` turns this check off too. Without logind or elogind nothing changes. This stops the direct use of `sudo` in a remote session; it does not stop somebody with a shell as the user who leaves a program behind and logs out, see section 3.10 of the threat model.
- **Pause after failed captures**: A face request for an enrolled user that fails for another reason than the face itself (timeout, camera or emitter failure, a frame that is too dark, the camera policy, the proximity re-check, models that do not load) starts a pause for that user: 1 second, doubled with each such failure in a row, up to 30 seconds. During the pause the daemon refuses face requests for that user at once, also from root callers such as `sudo` and login managers. These failures do not count toward the lockout, so before this change they could repeat without a limit and hold the camera for the whole deadline each time. A request whose client goes away in the first half of the deadline is not counted; later it counts like a timeout.
- **Enrollment requires root**: The daemon now rejects `ADD_USER`, `SET_LABEL`, `TRAIN_USER` and `TRAIN_NEW` from non-root callers. Previously only the CLI enforced this for `add`, and any user could enroll or refine a face on their own account through the socket. `linuxcampam train` now needs `sudo`.
- **Missing IR camera**: When the cameras are detected automatically (the default) and the IR camera is absent, a user is no longer verified on the RGB camera alone, which a photo can pass. Verification is refused when the user has IR face data, or when the daemon has seen an IR camera since it started. With `policy = strict` the same holds for the RGB camera; `policy = lenient` still accepts any one camera. The same holds when a colour camera now has the device number of the IR camera. The daemon checks its cameras at each request and searches again when one is missing or has changed, so nothing has to be restarted after a resume. A refusal does not count toward the lockout. `linuxcampam add` is refused while a camera that the daemon has seen is missing, and `list` and `remove` also cover the face data of such a camera. Before, each new verification worker detected the cameras again and used what was left. If you removed the IR camera for good, set `camera_path_rgb` under `[Hardware]` in `config.ini` and restart the service.
- **Release workflow**: Releases are only created from tag pushes in this repository, and the tag must point at the commit CI built. Previously a fork pull request from a branch named `v*` could publish its own build artifacts as a release.
- **Installer temp files**: `linuxcampam-setup-config` and `install_ir_emitter.sh` no longer stage scripts or the Rust toolchain at fixed `/tmp` paths, which another local user could pre-create to run code as root.
- **IR emitter installer location**: `linuxcampam-setup-config` no longer runs `./scripts/install_ir_emitter.sh` from the current directory and no longer downloads the installer from the `master` branch. Before, `sudo linuxcampam-setup-config` in a directory that another user could write to, such as `/tmp`, could run a planted script as root, and installed systems ran whatever `master` held at that moment. The installer is now part of the package (`/usr/share/linuxcampam/install_ir_emitter.sh`); a source checkout uses the copy next to the setup script. A copy is not run when it or its directory is writable by all users, is a symbolic link, or belongs to a user other than root or the owner of the setup script.
- **IR emitter installer build directory**: `install_ir_emitter.sh` now builds below `/root`, not below `/tmp`. Cargo reads `.cargo/config.toml` from every directory above the build directory, and such a file can name a program that cargo runs. A file that another local user put into `/tmp` would have been used by a root build of a Rust version of the emitter tool. The pinned version builds with Meson, so the default installation was not affected. The script refuses a build directory when it, or a directory above it, can be written by another user. `LINUXCAMPAM_BUILD_PARENT` names another place.
- **User names with a space**: The PAM module no longer sends a user name that contains a space, and the daemon refuses an `AUTH_REQUEST` with more than one argument. Previously only the first word was verified, so with a PAM service that runs as root (for example `sudo` or a login manager) the face of `john` could authenticate an account named `john smith`. Such an account now falls back to the password, without the face prompt.
- **Waiting connections**: The daemon now polls all clients that have connected together and reads their requests without waiting; it turns to a client only when the whole request is there. A non-root user can hold only four connections open without a whole request, all non-root users together 64, and root has 64 places of its own, so that user accounts cannot keep out `sudo` or a login manager. A connection whose request is not complete two seconds after the connect is closed. Before, the daemon waited up to 100 ms for each connection in turn, so a few connections of any local user that sent nothing, or only a part of a request, slowed down or blocked face login for everybody, and a client that was slow to send was dropped without a word. A request is limited to 4096 bytes now. Not changed: while a request is served, new connections wait in the queue of the socket, which holds 32 and has no limit for a single user. The log lines about dropped connections are written at most once a minute for each reason, with a count; one of them names a client of another protocol version.
- **Rate limit**: The gap of 250 ms between two requests of one user applies only to the commands that use the camera; before, `linuxcampam list` right before `linuxcampam test` made the second one fail.
- **PAM result without a verdict**: When the daemon refuses a request with an `ERROR` reply, or closes the connection without a reply, the PAM module returns `PAM_AUTHINFO_UNAVAIL`; before, it returned `PAM_AUTH_ERR`, as for a face that did not match.
- **Confirmation prompt without an answer**: The PAM module starts the camera only after a real Enter at the confirmation prompt. When the application returns no answer at all, for example after Ctrl+D at the prompt of `su` or with its input from `/dev/null`, the module returns `PAM_AUTH_ERR` and the password is used. Before, a missing answer counted as Enter, so a command without a terminal could start a face match that nobody had confirmed.
- **Removing a face**: `linuxcampam remove` now removes the label from all face data in the profile, also from that of a camera that is not in `config.ini` now. Before, it could answer `REMOVED` while the IR face data stayed, and that data was valid again when the IR camera was back. `linuxcampam list` also shows the IR and RGB labels when `config.ini` names only one of these two cameras (#96).
- **Cancelled enrollment**: When `linuxcampam add` ends without saving a label (the overwrite question is not answered with Yes, Ctrl-C at a prompt, end of input after a label that is not valid, a label that the daemon refuses), the capture is now removed from the user file. Before, it stayed there. The daemon has a new command, `DISCARD_PENDING`, for `root` only. Restart the daemon after the upgrade (#96).

- **CI actions and container images pinned**: All GitHub Actions are pinned by commit SHA (also the release action, which can write to the repository) and all workflow container images are pinned by SHA-256 digest. Dependabot proposes action updates (#105).

### Added

- **KDE lock screen**: New `kde_lockscreen` setting (`auto`, `single_enter`, `legacy`). In `single_enter`, press Enter to scan; a recognized face unlocks without a second Enter. `auto` enables this when the KDE PAM stack contains a `pam_kwallet5.so` auth rule.
- **Plasma 6.8 face service**: `kde-face`, the PAM service that Plasma 6.8 and later run next to the password prompt, is in the default `confirmation_exempt_services`. The configuration guide explains how to set it up (#89).
- **`linuxcampam check-kde`**: Read-only report of the effective KDE lock-screen behavior; also available as `linuxcampam-setup-config --check-kde`.
- **`linuxcampamd --check-config`**: Loads the configuration as the daemon does at start and as the PAM module does at a login, without starting the daemon, and reports whether both accept it and why not. The Debian and Arch packages run it after an upgrade and print a warning when the installed `config.ini` is refused. Before, a refused file showed only as a service that did not start, and logins fell back to the password without a message.
- **IR Camera Pipeline Fixes**: Adaptive bimodal clustering to separate strobed IR_ON and IR_OFF frames, preventing ambient frame contamination during averaging in supported bursts and failing closed on ambiguous bursts.
- **Dynamic Device Validation**: Enforced character-device validation at open time; camera construction is now free of hardware device opens and ioctl queries.
- **Training & Enrollment Parity**: User training now honors configured HDR and frame averaging settings identical to enrollment.
- **Security Hardening**: Pinned ONNX model revisions and SHA-256 checksums, replaced unsafe installer `/tmp` paths, migrated PAM logging to `pam_syslog()`, bounded subprocess waits, and enforced root-only access to hardware/config IPC commands.
- **Preferred cameras**: New settings `preferred_camera_ir` and `preferred_camera_rgb` under `[Hardware]`. When the automatic search finds several cameras of a type, for example a built-in and an external one, it takes the preferred one. Before, it took the first one, and the order can change from one start to the next. `linuxcampam-setup-config` writes these settings. They do not name the cameras: the search and all its checks go on, and a preferred camera that is absent or of the other type is not used. They have no effect when the file names cameras (#102).
- **Strict preferred cameras**: New setting `preferred_camera_strict` under `[Hardware]`, off by default. With it no other camera stands in for a preferred camera that the search does not find, and the daemon searches again before each request. While the preferred IR camera is not connected, face login is refused (not under `lenient`) and `linuxcampam add` is refused (`train` still works with the cameras that are left), also when another camera with a grey format is connected. Write the preference as a `/dev/v4l/` name: a device number can belong to another camera.
- **`linuxcampamd --list-cameras`**: Prints the cameras as the automatic search sees them, with their type, and exits. `linuxcampam-setup-config` now takes the cameras from this list. Before, the script decided by itself what an IR camera is, with other rules than the daemon, so it could report or save a camera of a type that the daemon did not see in it. With a daemon that does not have the option the script still looks at the pixel formats itself.

### Changed

- **Git pre-push hook is opt-in**: CMake installs the hook only with `-DINSTALL_GIT_HOOKS=ON`, and never replaces a hook that differs from `scripts/hooks/pre-push`. A hook that an earlier configure installed stays in place (#105).
- **Setup without `apt-get`**: `linuxcampam-setup-config` no longer starts the Debian-only IR emitter installer on other distributions, where it failed and ended the setup early. It explains how to install the tool instead and finishes, and the README covers Arch Linux (#85).
- **Package setup asks nothing**: The Debian `postinst` runs `linuxcampam-setup-config --non-interactive`. Before, the setup could ask a question during an install on a terminal; it ran under `timeout`, could not read the answer, and the install hung for 30 seconds. Run `sudo linuxcampam-setup-config` after the install for the IR emitter setup and the question about locking the configuration file.
- **Build and scripts**: `make uninstall` no longer ends with an error before `systemctl daemon-reload` when `/etc/linuxcampam` is kept. `download_models.sh` removes the partial file and shows the reason when a download fails. The unused static `scripts/linuxcampam.service` is removed; the unit is generated from `linuxcampam.service.in`.
- **IR emitter installer**: `install_ir_emitter.sh` now builds the upstream `linux-enable-ir-emitter` release 6.1.2 from a pinned commit (`676a65b`) and stops when the fetched commit is another one. Before, the default was the `feat/tweak-controls` branch of the fork. The optional argument must be a full commit SHA; a tag or a branch name is no longer accepted.
- On upgrade, systems with the stock Kubuntu KDE PAM stack and no explicit `confirmation_exempt_services` switch to `single_enter`. Set `kde_lockscreen = legacy` to keep the previous behavior.
- **Lock command at the deadline**: A `lock_command` that is still running after 10 seconds is no longer killed. The daemon stops waiting and leaves it running, so a screen locker that stays in the foreground keeps the screen locked. The daemon collects it when a later lock command runs. While eight such commands are still running, a further one is killed at its own deadline, as before; the older ones are left alone.
- **Breaking (`enroll_average_frames`)**: Frame averaging counts are strictly validated between 1 and 15 frames; per-camera `enroll_average_frames = 0` (previously inheriting the global value) is now rejected. Omit the per-camera key to inherit `[Capture].enroll_average_frames`.
- Ambient IR Subtraction: Feature is deferred in this release; requests to enable it are rejected fail-closed with an actionable error.
- **Breaking (`adaptive` IR policy)**: IR cameras (`type = ir`) now default to `mandatory = true`, and setting `mandatory = false` on an IR camera under `policy = adaptive` is rejected at config load. Use `policy = lenient` if an IR camera should be optional.
- **Breaking (`config` limits)**: The daemon refuses to start when `threshold` is below 0.2 or `detection_threshold` is below 0.1, when `log_file` is not an absolute path or contains `..`, when `proximity_sensor_id` is empty, longer than 32 characters or not purely alphanumeric (also with the sensor turned off), when a camera `type` is not `ir`, `rgb` or `generic`, or when `config.ini` is not owned by root or is world-writable. A camera with a custom type must be changed to `generic`. Face data that was stored under one custom type name is then read as `generic` and saved that way at the next change; with several custom type names in one profile, or with `generic` data already there, the face must be enrolled again. Check `journalctl -u linuxcampam` after the upgrade if face login stops working.
- **Camera type case**: `type = IR` or `RGB` is stored in lower case. Profiles that were written under the old spelling (`embeddings_IR`) are read under the lower-case key and saved that way at the next change. If the profile already has face data under the lower-case key, the old entry is left unchanged.
- **Label Validation**: New or renamed embedding labels must be 1-32 characters from `[a-zA-Z0-9_.-]` without a leading `.` or `..`; existing legacy labels remain supported for refinement and removal.
- **IR Pipeline Hardening**: IR bursts filter out overexposed frames and retry once on transient read failures, HDR enrollment restores exposure settings via an exception-safe scope guard, V4L2 sessions open by canonical device path, and `getIREmitterVersion()` uses a deadline-bounded, process-group-reaped `posix_spawn` helper.
- **Breaking (`config`)**: Duplicate INI keys are rejected; malformed PAM security keys fail closed; `Paths.*`, camera IDs/types, log levels, lockout bounds, and `min_uid` are strictly validated.
- **PAM settings and sections**: The PAM module reads its settings only from `[Security]`, `[Auth]`, `[General]` or the lines before the first section, in this order (`timeout_ms` only from `[Auth]` and `[General]`). A PAM setting in another section is ignored, and the daemon logs a warning about it. An invalid `show_welcome` value no longer turns face login off; the default is used.
- **Breaking (systemd sandbox)**: The generated unit runs with `ProtectSystem=strict` and `DevicePolicy=closed`. A custom `[Paths] users_dir` or a `log_file` outside `/etc/linuxcampam` and `/var/log/linuxcampam` needs a drop-in (`systemctl edit linuxcampam`) with `ReadWritePaths=<path>`. GPU nodes outside the DRM group (NVIDIA proprietary driver, AMD ROCm) need `DeviceAllow=<node> rw` lines in the same drop-in.
- Re-enrollment note: If IR profiles were enrolled with frame averaging in bright ambient rooms, add a fresh profile (`sudo linuxcampam add <username>`). Use the label prompt to replace or supplement existing profiles. Note that ordinary training (`sudo linuxcampam train <username>`) blends new captures into existing embeddings rather than replacing them.
- **Breaking (`ir_emitter_path`)**: The daemon refuses to start when `[Paths] ir_emitter_path` contains a character other than letters, digits and `/ . _ -`. Such a path was accepted before and then refused at every capture, with a log line only.
- **Breaking (`lock_command`)**: The daemon refuses to start when `lock_command` is not a well-formed command line, for example with a quote that is not closed. Before, this was found only when the screen had to be locked, and the screen stayed open. Note that `#` and `;` start a comment unless they are inside quotes: write a colour as `"#000000"`.
- **Breaking (names in `config.ini`)**: Section and key names are now read without regard to upper and lower case, as the man page says. Before, `[auth] policy = strict` or `Threshold = 0.6` was ignored without a message and the default stayed in force. A name in another case now counts: a value that is not valid stops the start of the daemon, and so does the same setting in two spellings (#99).
- **Settings that are not used**: The daemon writes a warning at start for each setting in `config.ini` that neither it nor the PAM module uses, for example a misspelled one, and `linuxcampamd --check-config` prints it. The daemon still starts. The `[Models]` section is gone from the shipped file; no program has read it (#99).
- **Breaking (camera names)**: The daemon refuses to start when a name in `[Cameras] names` has no settings in a section `[Camera.<name>]`. Before, such a name silently became `/dev/video0`, type `generic`, not mandatory (#99).
- **Quotes in `config.ini`**: Single quotes now protect `;` and `#` as double quotes do, and a quote that is not closed is an error. An apostrophe inside a word, as in `it's`, is not a quote. A value with several quoted words, such as `lock_command = "/opt/my locker" --color "#000000"`, keeps its quotes; before, the first and the last quote were removed and the command was split in the wrong places (#99).
- **Breaking (`config.ini` owner and size)**: When the daemon runs as root it also refuses a `config.ini` that a group other than root can write; the PAM module does the same. A file over 1 MiB is refused; before, the daemon cut it off at that size and read the rest as if it were not there.
- **IPC protocol version 2**: The frame length changed to network byte order earlier in this release, with the version still at 1. The version is now 2, so a daemon and a client from before and after an upgrade refuse each other's frames and do not read a wrong length. The client sees a request that failed, and face login falls back to the password. Restart the daemon after the upgrade.

### Fixed

- **Camera setup**: `linuxcampam-setup-config` now saves `model_keep_alive_sec` also in the shipped `config.ini`, where the line is a comment. Before, it changed nothing there and still said "Config updated". As long as the file names no camera, it saves the cameras that it finds, if udev has a name for them, as preferred cameras (`preferred_camera_ir`, `preferred_camera_rgb`); a preference that is already there stays. It does not name them for the daemon with `camera_path_*`: as long as the file names no camera, the daemon searches for the cameras itself and checks them at each request, and a named camera would end these checks. Camera lines that are already in the file are updated, each for a camera of its own type: before, one colour camera was also written as the IR camera. The `/dev/v4l/by-path/` or `by-id` name of a camera is used when there is one. In a camera line, such a name is not replaced by a device number, and a `by-id` name is not replaced at all. The setup takes the types of the cameras from the daemon (see `linuxcampamd --list-cameras` above); among several IR cameras it takes one without any colour format first. A locked `config.ini` is locked again also when the setup ends early. The setup also works on a system without the `sudo` package (#102).
- **Walk-away lock**: A `lock_command` that fails is run again while the user is still away. The wait starts at 1 second and doubles up to 60 seconds. After 11 runs, about five minutes, the daemon logs that the screen is not locked and waits until it sees the user again. A command that is still running after 10 seconds does not count as failed. Before, one failure left the screen open until the user had come back and left again. The documented example `swaylock -f -c 000000` is gone: the command runs as root and cannot reach the screen of the user. Use `loginctl lock-sessions`, the default (#100).
- **Cache warming**: The scheduled cache job restored under other paths than the CI jobs save, so it never found an entry and still passed. It uses the same paths now, also restores the ASan cache, and fails when an entry is missing (#105).
- **`config.ini` with mode 0600**: A screen locker runs the PAM module as the user and cannot read such a file, so face unlock did not work there and the log did not say why. The log line now names the file and the mode that it needs (`0644`). `linuxcampam-setup-config` makes the file readable, `scripts/install.sh` installs it with mode `0644` whatever the umask is, and the Debian and Arch packages print a warning after an upgrade. An upgrade does not change the mode itself (#98).
- **Daemon Availability**: Prevented unbounded lock-command waits, fixed model reload poisoning, made diagnostic-image writes atomic, and replaced throwing startup filesystem calls with error-code paths.
- **Auth Integrity**: Credential lockouts reset after expiry, hardware/timeout failures no longer trip credential lockout, zero-norm embeddings are rejected, and partial enrollment state is validated before promotion.
- **Model failures and the lockout**: An error of the detection or recognition model during a verification is reported as "Recognition error" and no longer counts toward the lockout. Before, it looked like a frame without a face or like a failed match.
- **Enrollment over an unreadable profile**: `linuxcampam add` no longer writes a new profile when the existing one is a symbolic link, too large or not valid JSON. It stops with a message, and the file stays as it is. Before, the other face data in such a file was lost.
- **Training**: `linuxcampam train` no longer drops the refinement of one camera when another camera cannot take the label or is at its limit of embeddings. A stored vector of another recognition model is replaced, not averaged with the new one. Removing a label from a profile with a malformed entry fails with a clear reply, not with "ERROR Exception".
- **`show-config`**: The active provider is the one of the verification worker, known after the first verification. Before, it was the provider of the supervisor, which loads no models for a verification.
- **PAM and IPC**: Exact `AUTH_SUCCESS` matching, `EINTR`/timeout handling, frame-size caps, and async-signal-safe shutdown.
- **Systemd and CI**: Added a sandboxed generated unit, ASan/UBSan and clang-tidy jobs, and checksummed release assets.
- **Hanging IR emitter**: In the verification worker the IR emitter now stays in the process group of the worker, so the daemon ends it together with a timed-out worker. Before, the emitter had a group of its own with a timeout of five seconds, longer than the default deadline of three, and a hanging emitter stayed behind. The worker also no longer asks the emitter for its version.
- **IR capture log**: A rejected IR capture names its reason, for example `All lit frames overexposed` or `All frames dark`. Before, the log said "No illuminated frame detected" also for frames that were lit but blown out, which pointed at the emitter.
- **Proximity sensor**: A packet with a value outside its range now reports "absent"; before, it was dropped and an earlier "present" stayed in place. When the presence callback fails, presence is revoked before the polling thread stops. The wake-up setting that the sensor had before the daemon changed it is kept in `/run/linuxcampam`, so a start after a crash restores the right value on the next clean stop.
- **HDR exposure restore**: A failed read of the exposure control (-1) is no longer written back to the camera.
- **Stalled camera**: A capture stops at the first read that times out (a read that fails after one second or more). Before, the warm-up, the bursts, the averaging and the HDR capture went on reading, and each read waited for the timeout again. A single dropped frame is still tolerated as before (#95).
- **Enrollment and training have a deadline**: `linuxcampam add`, `linuxcampam train` and the camera test without a user name now run in the worker process that also does the verification (`linuxcampam test` normally sends your user name, and that is a verification with the normal timeout). They are ended after 60 seconds, or at once when the command is stopped with Ctrl-C. Before, they ran in the main process without a limit, and a camera that hung blocked face login for everybody, also after the command had given up. Face login still waits while a face is enrolled, but not longer than this. The command waits four seconds longer than the daemon, so it shows how the request ended (#95).
- **Wake-up key**: The recovery after a failed write to `/dev/uinput` looks at the error of the write, not at one that the log call may have left.
- **Cameras that appear later**: A verification worker that started without any camera searches again at the next request; before, it answered "No cameras participated" until it was restarted. `linuxcampam add` and `train` also search again when no IR camera is known, so an IR camera that was not ready when the daemon started is enrolled too.
- **Source installs**: `scripts/install.sh` enables the PAM profile as its last step and goes on when the camera setup fails. Before, it could stop half-way with the profile enabled and without models and service. `make install` installs under `/usr`, so that PAM finds the module; before, it used `/usr/local`. `make uninstall` removes the files under `/usr` and `/usr/local`, the models and `/var/log/linuxcampam`. `/etc/linuxcampam` still needs `CONFIRM_PURGE=1`. If you used `make install` before, run `make uninstall` once (#104).
- **Debian package, upgrades**: An upgrade no longer turns face login on again after you unticked it in `pam-auth-update`. It no longer enables the service, and it does not start a stopped one. Only a running service is restarted. A first install, and an install after a removal, still turn both on (#103).
- **Debian package, locked `config.ini`**: If you locked the file with `chattr +i`, the package unlocks it for an upgrade and locks it again. A removal unlocks it, so that a purge can delete it. A later install locks it again. If you removed an older version and the file is locked, run `sudo chattr -i /etc/linuxcampam/config.ini` before the purge (#103).
- **Debian package, your own service unit**: `/etc/systemd/system/linuxcampam.service` is moved aside only when LinuxCamPAM wrote it. A unit that you changed, for example with `systemctl edit --full`, stays. When an upgrade fails before the new files are unpacked, the unit that was moved aside is put back, unless it starts a program in `/usr/local/bin` (#103).
- **Debian package, PAM backups**: The package keeps one copy of the `common-*` files in `/var/backups/linuxcampam`. It no longer adds `.bak` files to `/etc/pam.d` at each install and upgrade. You can delete the old ones (#103).

### Docs

- The configuration guide and the threat model no longer name `0600` as a valid mode for `config.ini`. The file must have mode `0644` and must not hold secrets (#98).
- Corrected the documented default `confirmation_exempt_services` list.
- Threat model: documented the residual risk of `require_confirmation` against malware running as the user, and added a remote-session section.

## [0.9.7.5] - 2026-06-10

### Added

- **Universal Confirmation & Password Fallback**: The PAM module now forces an interactive prompt (`<Enter>`) to neutralize silent privilege escalation for sensitive services (like `sudo`). Users can seamlessly bypass face authentication by typing their password at this prompt instead. Configurable via `require_confirmation` and `confirmation_exempt_services`.
- **Proximity Wake Lock**: Added `always_wake_on_presence_detected` option to force wake on detection. Screen wake now requires presence detection in addition to confidence threshold.
- **Background Worker**: Offloaded proximity sensor initialization to a background worker.

### Fixed

- **Memory Leaks**: Prevented memory leaks in subprocess execution by properly duplicating and freeing argument strings.
- **Process Tracking**: Initialized pid variable to -1 to ensure safe process state tracking.
- **Code Quality**: Applied C++17 best practices and resolved IDE and cppcheck warnings.
- **Testing**: Added coverage for config parsing, camera device failures, and auth engine detection pipelines.

### Docs

- **Security**: Updated THREAT_MODEL_AND_RISK_ASSESSMENT for interactive confirmation, D-Bus screen-state synchronization, and automated wake/unlock vulnerabilities.

## [0.9.7.4] - 2026-06-02

### Fixed

- **Code:** Addressed documented invariants and enforced CLI privileges.
- **Docs:** Resolved configuration and documentation discrepancies.
- **CI:** Fixed Docker timeout and updated lint workflows with explicit permissions.

### Added

- **Docs:** Updated installation steps with Pre-Build Debian Package instructions and a link to the latest release.

## [0.9.7.3] - 2026-05-17

### Added

- **Configurable Welcome Message**: Added support to configure or disable the PAM welcome message via module arguments (`disable_welcome`) or config file (`[Auth] welcome_message`). Also added a compile-time option (`DISABLE_WELCOME_MESSAGE`) to disable it entirely.

### Performance & Security

- **Smoother Default experience**: Changed default `gpu_throttle_ms` to 20ms. This small pause between GPU operations prevents the dreaded "UI freeze" on laptops with integrated graphics during authentication.
- **Faster First Login**: AI models are now pre-loaded when the service starts, rather than waiting for the first user to walk by.
- **Hardened Validation**: Switched input validation from regex to a strict character-allowlist loop. This isn't visible to users, but it removes a potential ReDoS attack vector and makes path traversal protection bulletproof.

## [0.9.7.2-2] - 2026-03-29

### Dependencies & Scripts

- **Specialized IR Emitter**: Switched to `feat/tweak-controls` branch of the `linux-enable-ir-emitter` fork for better hardware control management.
- **Robustness**: Improved the IR emitter installation script to intelligently skip pre-built binary checks when using feature branches, avoiding unnecessary API errors.

## [0.9.7.2] - 2026-02-19

### Improved in 0.9.7.2

- **CI Build Performance**: Implemented GHCR-based Docker layer caching and optimized OpenCV build by disabling unused modules (`ml`, `video`, `flann`, etc.), significantly reducing build times for i386 and riscv64.

### Fixed in 0.9.7.2

- **Configuration Parsing**: Fixed parsing issues with `[Auth]` and `[Capture]` sections in `config.ini`.
- **Documentation**: Aligned documentation permissions and configuration examples.
- **Package Update Stability**: Added `preinst` script to archive conflicting manual installations.

## [0.9.7] - 2026-01-25

### Improved in 0.9.7

- **Upgraded AI Model**: Switched to `YuNet 2023mar` for better face detection accuracy, especially with smaller faces and difficult angles.
- **Dynamic Resolution**: Removed fixed resizing (320x320) for face detection. The engine now uses the camera's native resolution, which significantly improves detection performance on IR cameras with non-square aspect ratios.
- **Static Linking**: Upgraded to **OpenCV 4.12.0** (statically linked), removing runtime dependencies and potential conflicts.
- **Hardware Strategy**: Prioritized **OpenCL 1.2+** as the universal accelerator (AMD/Intel/NVIDIA) to keep the package lightweight (~15MB). Native CUDA/OpenVINO backends are disabled to avoid massive binary bloat (~200MB+), with OpenCL providing near-native performance.

## [0.9.6] - 2026-01-07

### Added in 0.9.6

- **Dynamic Debug Logging**: Toggle debug logs at runtime with `linuxcampam debug on/off`.
- **Version Command**: Check version with `linuxcampam version` or `linuxcampamd --version`.

### Fixed in 0.9.6

- Missing systemd service file in Debian package (`lib/systemd/system/linuxcampamd.service`).
- Missing PAM config file in Debian package (`usr/share/pam-configs/linuxcampam`).
- Removed unnecessary `-dev` dependencies (OpenCV, etc.) from runtime package.

## [0.9.5] - 2026-01-06

### Fixed in 0.9.5

- GPU sync option to prevent OpenCL hangs on some AMD GPUs
- Missing i386/riscv64 debs in releases (CI extraction fix)
- Auto-clear OpenCL kernel cache on startup to prevent issues after upgrades

### Changed in 0.9.5

- Added `.dockerignore` for cleaner cross-arch builds

## [0.9.3] - 2026-01-03

### Fixed in 0.9.3

- Fixed Debian package build failure by downloading ONNX models before packaging.
- Added `workflow_dispatch` trigger to Release workflow.

## [0.9.2] - 2025-12-31

### Improved in 0.9.2

- **Portable Camera Detection**: Dynamic V4L2 enumeration replaces hardcoded `/dev/video0` and `/dev/video2` paths
  - Cameras auto-classified as IR or RGB based on pixel format support (GREY/Y8 vs MJPEG/YUYV)
  - No more silent fallbacks to non-existent devices
- **Portable GPU Detection**: `detect_opencl.sh` now uses sysfs (`/sys/bus/pci/devices/`) instead of requiring `lspci`
  - Works in containers, VMs, ARM SBCs, and minimal Linux installations
  - Multi-path Rusticl ICD detection for cross-distro compatibility
- **Better Installation UX**: `setup_config.sh` now fails with clear error if no cameras detected
  - Detailed troubleshooting guidance printed on failure
- **Better IR Emitter Script**: Clear guidance when Rust toolchain not available
  - Suggests version 6.1.2 (no Rust required) or Rust installation steps

### Fixed in 0.9.2

- Installation no longer silently proceeds on camera-less systems
- Removed hardcoded camera path fallbacks in C++ auto-detection logic
- `lspci` no longer required for AMD GPU detection

## [0.9.1] - 2025-12-24

### Added in 0.9.1

- **Multi-Embedding Support**: Store multiple face embeddings per user for different lighting conditions
  - `linuxcampam list <user>` - List embedding labels
  - `linuxcampam remove <user> --label <name>` - Remove specific embedding
  - `linuxcampam train --new` - Add new embedding variant
  - `max_embeddings` config option (default: 5, 0 = unlimited)
- **Enhanced Capture for Enrollment**:
  - HDR capture (multi-exposure merge) for cameras with manual exposure control
  - Frame averaging for all cameras (reduces noise)
  - V4L2 runtime detection of camera capabilities
- **New Config Section `[Capture]`**:
  - `enroll_hdr = auto|on|off` - Control HDR usage
  - `enroll_averaging = on|off` - Enable frame averaging
  - `enroll_average_frames = 5` - Number of frames to average
  - `verify_averaging = off` - Optional averaging during verification
- **Per-Camera Capture Settings**: Override global `[Capture]` settings per camera in `[Camera.xxx]` sections:
  - `enroll_hdr`, `enroll_averaging`, `enroll_average_frames`
- **Detailed Test Errors**: The `test` command now shows specific failure reasons:
  - `AUTH_FAIL: User not enrolled`
  - `AUTH_FAIL: No face detected`
  - `AUTH_FAIL: Face mismatch (score: X.XX)`
- **Model Version Tracking**: Embeddings now include `model_version` field for cross-machine portability validation
- Improved camera warmup (10 frames + 100ms settling delay)

### Improved in 0.9.1

- **Overwrite Confirmation**: CLI now prompts before overwriting existing embeddings
- Test command runs single capture cycle (was double, causing IR timing issues)

### Security in 0.9.1

- `linuxcampam test <other_user>` now requires sudo (prevents user enumeration)
- PAM auth responses remain generic (only test command shows detailed errors)

### Fixed in 0.9.1

- Camera capture returning black frames due to insufficient warmup
- Test command returning AUTH_FAIL due to double IR trigger
- Build `-pie` warning for shared libraries
- Train command not reading existing user JSON

## [0.9.0] - 2025-12-18

### Added in 0.9.0

- Initial public release
- PAM module for face authentication (`pam_linuxcampam.so`)
- Background service daemon (`linuxcampamd`)
- CLI tool for user management (`linuxcampam add/train/test`)
- Hardware acceleration support: OpenCL (AMD, Intel), CUDA (NVIDIA)
- Dual-camera support (IR + RGB) with adaptive authentication policies
- Auto-detection of cameras and hardware capabilities
- Smart OpenCL backend detection (uses Rusticl on AMD, prevents Mesa/Clover crashes)
- YuNet face detection and SFace face recognition (ONNX models)
- Debian packaging support (CPack)
- Cross-compilation support for AARCH64 and RISC-V
- Comprehensive security assessment documentation

### Security in 0.9.0

- World-accessible socket (`0666`) for PAM module connectivity during login
- Username sanitization to prevent path traversal
- Face embeddings stored in protected `/etc/linuxcampam/users/`
