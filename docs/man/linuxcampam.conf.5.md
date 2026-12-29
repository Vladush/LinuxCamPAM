---
title: LINUXCAMPAM.CONF
section: 5
header: LinuxCamPAM Configuration File
footer: LinuxCamPAM 0.10.1
date: June 2026
---

<!-- markdownlint-disable MD025 -->

# NAME

linuxcampam.conf - Configuration file for LinuxCamPAM

# SYNOPSIS

/etc/linuxcampam/config.ini

# DESCRIPTION

The **linuxcampam.conf** file (located at `/etc/linuxcampam/config.ini`) controls the behavior of the **linuxcampamd**(8) service and the **pam_linuxcampam**(8) module.

The file must belong to root and have mode 0644. A screen locker runs the PAM module as the user and must be able to read the file. Do not put secrets into it.

The file is in standard INI format. Sections and keys are case-insensitive; the same key must not appear twice in a section, also not in another case. The daemon logs a warning at start for each setting that is not used, for example a misspelled one; `linuxcampamd --check-config` prints the same warning.

A `;` or `#` starts a comment, unless it is inside single or double quotes. A single quote counts as a quote only at the start of a word, so `it's` needs no quotes. A quote that is not closed is an error. Double quotes around the whole value are removed; single quotes are kept.

# SECTIONS

## [General]

**log_level** = *LEVEL*
:   Logging verbosity.
    Values: `debug`, `info`, `warning`, `error` (Default: `info`).

**log_file** = *PATH*
:   Path to log file when not running under systemd.
    (Default: `/var/log/linuxcampam.log`).

## [Auth]

**threshold** = *FLOAT*
:   Similarity threshold for face matching (0.2 - 1.0).
    Higher is stricter. (Default: `0.363`).

**detection_threshold** = *FLOAT*
:   Confidence threshold for face detection (0.1 - 1.0).
    (Default: `0.9`).

**timeout_ms** = *INT*
:   Verification deadline in milliseconds, including model loading, capture, and inference.
    Valid range: `1` to `60000`; default: `3000`.
    The daemon terminates a timed-out verification worker and its IR helper processes.
    PAM waits for this deadline plus a short IPC allowance.
    Enrollment and training have a fixed deadline of 60 seconds.

**policy** = *MODE*
:   Authentication policy.
    Values: `adaptive` (smart logic), `strict` (all cameras match), `lenient` (any camera match).
    (Default: `adaptive`).

## [Security]

**lockout_attempts** = *INT*
:   Number of consecutive failed attempts before lockout.
    (Default: `5`).

**lockout_duration_sec** = *INT*
:   Duration of lockout in seconds.
    (Default: `300`).

**min_uid** = *INT*
:   Minimum user ID (UID) required to attempt face authentication. System users (e.g., root, daemon) with UIDs lower than this are ignored and fall back to password automatically.
    (Default: `1000`).

**require_confirmation** = *BOOL*
:   Require user confirmation (pressing Enter/Authenticate) before camera check for all non-exempt services. This prevents silent privilege escalation (e.g., background sudo) by requiring explicit user intent. A prompt that gets no answer (Ctrl+D, or input from /dev/null) is not a confirmation.
    (Default: `true`).

**allow_remote_sessions** = *BOOL*
:   Allow face authentication for remote logins. When `false`, the module returns `PAM_IGNORE` for `sshd`, `remote`, `cockpit` and `xrdp-sesman`, for any session whose `PAM_RHOST` is not this machine, and for a program such as `sudo` that runs inside a remote session according to logind, so the password is used instead. A program that does not belong to a login at the machine (a session of a person with a seat) is treated as remote while the user has a remote session open.
    (Default: `false`).

    Known limitation: If sudoers enables both `pam_rhost` and `fqdn`, `sudo` can pass the machine's canonical hostname (such as `mybox.example`) as `PAM_RHOST` while `gethostname()` returns `mybox`. The names don't match, so face authentication is skipped for local `sudo` and the password is used instead. Default Linux `sudo` configurations aren't affected. To restore face authentication, add `Defaults !pam_rhost` to sudoers with `visudo`, rather than setting `allow_remote_sessions = true`, which would re-enable it for real remote logins.

**confirmation_exempt_services** = *LIST*
:   Comma-separated list of PAM services that are exempt from the confirmation prompt. Typically, these are login managers and screen lockers where the user explicitly initiated the login process.
    (Default: `gdm-password,sddm,lightdm,login,swaylock,i3lock,xscreensaver,kscreenlocker,kde,kde-face,systemd-user`).

**kde_lockscreen** = *MODE*
:   Controls how LinuxCamPAM bypasses KDE Plasma's secondary password prompt upon successful face authentication. Values: `auto` (detects if KWallet is present in the PAM stack and uses single_enter), `single_enter` (forces bypassing the KWallet prompt by injecting an empty password), `legacy` (KDE asks for a password normally).
    (Default: `auto`).

**show_welcome** = *BOOL*
:   Whether to show a welcome message upon successful authentication.
    (Default: `true`).

**welcome_message** = *STRING*
:   Custom welcome message to display if `show_welcome` is enabled. Use `%u` to inject the username into the message. Quotes are supported but optional.
    (Default: `LinuxCamPAM: Welcome, %u!`).

## [Hardware]

**provider_priority** = *LIST*
:   Comma-separated list of hardware backends to try.
    (Default: `OpenCL,CPU`).

**preferred_camera_ir** = *PATH*, **preferred_camera_rgb** = *PATH*
:   The camera that the automatic search takes first when it finds several of this type (a `/dev/v4l/by-id/...` or `/dev/v4l/by-path/...` symlink, or `/dev/videoN`). `linuxcampam-setup-config` writes these settings.
    They do not name the cameras: the search and its checks go on, and a preferred camera that is absent or of the other type is not used. They have no effect when this file names cameras (`camera_path_ir`, `camera_path_rgb` or `[Cameras] names`).

**preferred_camera_strict** = *BOOL*
:   When `true`, no other camera stands in for a preferred camera that the search does not find. That type of camera is then missing for the daemon, and the checks for a missing camera apply: while the preferred IR camera is not connected, face login is refused (not under `lenient`) and `linuxcampam add` is refused (`train` still works with the cameras that are left).
    The daemon then searches again before each request. Write the preferred cameras as `/dev/v4l/` names: a device number can belong to another camera.
    (Default: `false`).

**camera_path_ir** = *PATH*
:   Path to IR camera (e.g., `/dev/video2`, or persistent `/dev/v4l/by-path/...` or `/dev/v4l/by-id/...` symlink).

**camera_path_rgb** = *PATH*
:   Path to RGB camera (e.g., `/dev/video0`, or persistent `/dev/v4l/by-path/...` or `/dev/v4l/by-id/...` symlink).
    When no camera is named in this file, the cameras are detected automatically, and a missing IR camera makes verification fail for users with IR face data. Set only this key after an IR camera was removed for good.

## [Cameras]

**names** = *LIST*
:   Comma-separated list of camera identifiers (e.g., `ir,rgb`), each corresponding to a `[Camera.NAME]` section. The daemon does not start when such a section is missing or empty.

## [Camera.NAME]

**path** = *PATH*
:   Device path for this camera (e.g., `/dev/video0` or persistent udev symlink `/dev/v4l/by-id/...` or `/dev/v4l/by-path/...`). Persistent udev symlinks are recommended for multi-camera systems to prevent device index drift across reboots.

**type** = *STRING*
:   Camera type (`ir`, `rgb` or `generic`) for profile matching. Upper case is accepted and stored in lower case.

**min_brightness** = *INT*
:   Minimum average pixel intensity (0-255). Images darker than this are skipped.

**mandatory** = *BOOL*
:   Whether camera match is strictly required under the `adaptive` policy.
    Defaults to `true` for `type = ir` and `false` otherwise; `adaptive` rejects `mandatory = false` on IR cameras.

**ambient_subtraction** = *BOOL*
:   Deferred in this release (must be `false` or omitted). Requests to enable it are rejected fail-closed.
    (Default: `false`).

## [Performance]

**model_keep_alive_sec** = *INT*
:   Seconds to keep AI models in memory.
    (Default: `0`).

**gpu_flush** = *BOOL*
:   Explicit sync after GPU inference (fixes AMD driver hangs).
    (Default: `on`).

**gpu_throttle_ms** = *INT*
:   Sleep time between heavy GPU operations.
    (Default: `20`).

## [Capture]

**enroll_hdr** = *MODE*
:   Uses multiple exposures if camera supports manual exposure control during enrollment and training.
    Values: `auto`, `on`, `off`. Can be overridden per-camera in `[Camera.<name>]`. (Default: `auto`).

**enroll_averaging** = *BOOL*
:   Reduce noise by averaging frames during enrollment and training.
    Can be overridden per-camera in `[Camera.<name>]`. (Default: `on`).

**enroll_average_frames** = *INT*
:   Number of frames to average during enrollment and training (bounded 1 to 15).
    Can be overridden per-camera in `[Camera.<name>]`. (Default: `5`).

**verify_averaging** = *BOOL*
:   Use frame averaging during authentication (slower, but more reliable).
    (Default: `off`).

**verify_average_frames** = *INT*
:   Number of frames to average during verification if averaging is enabled (bounded 1 to 15).
    (Default: `3`).

**ir_ambient_subtraction** = *BOOL*
:   Deferred in this release (must be `false` or omitted). Requests to enable it are rejected fail-closed.
    (Default: `off`).

## [Storage]

**save_fail_images** = *BOOL*
:   Save images of failed attempts for debugging.
    The images show faces. They are written to `/var/log/linuxcampam`.
    `apt purge` removes this directory. Earlier packages set this to `true`
    in `config.ini`.
    (Default: `false`).

**save_success_images** = *BOOL*
:   Save images of successful authentications.
    (Default: `false`).

# COMMANDS

**Advanced Camera Configuration**
:   Use `[Camera.NAME]` sections to define multiple cameras with specific roles (ir/rgb) and options.
    See `config.ini` for details.

# SEE ALSO

**linuxcampam**(1), **linuxcampamd**(8), **pam_linuxcampam**(8)
