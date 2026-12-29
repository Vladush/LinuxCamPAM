# LinuxCamPAM Configuration Guide

> [!IMPORTANT]
> If you opted to enable the **Immutable Flag** when prompted by the setup script during installation, your text editor will refuse to save changes (even with `sudo`). You must run `sudo chattr -i /etc/linuxcampam/config.ini` before manually editing it. You can lock it again afterward with `sudo chattr +i`. You do not have to unlock it for a Debian package upgrade or removal. The package unlocks the file, and locks it again after an install or upgrade.

## Multi-Camera Support

LinuxCamPAM now supports an arbitrary number of cameras with configurable authentication policies. This allows for dual-camera setups (IR + RGB), single-camera setups, or custom multi-view configurations.

### Configuration (`/etc/linuxcampam/config.ini`)

#### General Settings

Control logging verbosity:

```ini
[General]
log_level = info  ; options: debug, info, warning, error
```

#### 1. Define Cameras

List the identifiers for your cameras in the `[Cameras]` section.

```ini
[Cameras]
names = cam_ir, cam_rgb
```

#### 2. Configure Each Camera

Create a section `[Camera.<id>]` for each identifier defined above. The daemon does not start when a section is missing or empty.

```ini
[Camera.cam_ir]
path = /dev/video2
type = ir
min_brightness = 0  ; 0 = no brightness check (always use if available)

[Camera.cam_rgb]
path = /dev/video0
type = rgb
min_brightness = 40 ; Only participate if scene brightness > 40
```

- **path**: Device path (e.g., `/dev/video0`, or persistent udev symlinks like `/dev/v4l/by-path/pci-...-video-index0` or `/dev/v4l/by-id/...`). Persistent `/dev/v4l/by-*` paths are recommended across reboots and suspend cycles because `/dev/video*` indices can change dynamically. LinuxCamPAM securely canonicalizes these symlinks to their underlying `/dev/video*` character devices.
- **type**: Camera type tag (`ir`, `rgb` or `generic`). Used for matching user profile data (`embeddings_<type>`). Upper case is accepted and stored in lower case; other values are rejected. A camera that had another type name in an older version must be changed to `generic`: face data that a profile holds under one such name is then read as `generic`. If a profile holds data under several such names, or already has `generic` data, enroll the face again.
- **min_brightness**: Minimum average pixel intensity (0-255). If a camera's image is darker than this, it is skipped (unless `mandatory=true`).
- **mandatory**: `true` or `false` (default: `true` for `type = ir`, `false` otherwise). Only used in **Adaptive** policy.
  - If `true`, this camera's match is **required**. Failure to capture or match (or being too dark) will cause authentication failure. Under **Adaptive** policy, IR cameras (`type = ir`) are always required and setting `mandatory = false` is rejected at config load.
  - If `false`, this camera is conditional. It contributes if valid, but its failure (or darkness) does not fail auth immediately (unless no cameras participate).

#### 3. Authentication Policy

Control how cameras behave and set recognition thresholds in the `[Auth]` section.

```ini
[Auth]
policy = adaptive
threshold = 0.363           ; Similarity threshold, 0.2-1.0 (higher = stricter). Default ~0.36-0.4.
detection_threshold = 0.9   ; Face detection confidence (0.1-1.0).
timeout_ms = 3000           ; Verification deadline (1-60000 milliseconds).
max_embeddings = 5          ; Max face profiles per user (0 = unlimited).
```

> **Tip:** Not sure which policy to use? See the [Configuration Decision Tree](USER_FLOWS.md#2-configuration-helper-which-setup-is-right-for-me).

**Available Policies:**

- **adaptive** (Default):
  - Designed for IR+RGB setups.
  - "IR" cameras (type=`ir`) are **Critical**: Failure to capture or match will fail authentication.
  - "RGB" or other cameras are **Conditional**: They must match *only if* they are participating (capture succeeded and brightness > min_brightness).
- **strict**:
  - **All** cameras defined in `[Cameras]` must successfully capture, pass brightness check, AND match the user.
  - If any camera fails (even if dark), authentication fails.
- **lenient**:
  - **At least one** camera must successfully capture, pass brightness check, and match the user.
  - Typically used for "Either Camera A OR Camera B" scenarios.

#### 4. Capture Settings (Advanced)

Control image quality logic to improve enrollment and verification success rates in the `[Capture]` section. These can also be overridden per-camera.

```ini
[Capture]
enroll_hdr = auto             ; auto | on | off. Uses multi-exposure if supported.
enroll_averaging = on         ; on | off. Reduce noise by averaging frames.
enroll_average_frames = 5     ; Number of frames to average.

verify_averaging = off        ; Averaging during auth (slower, but more reliable).
verify_average_frames = 3

ir_ambient_subtraction = off  ; on | off. Deferred in this release (must be off/false or omitted).
```

- **enroll_hdr**: Multi-exposure capture for difficult lighting (backlit scenes). Acceptable values: `auto`, `on`, `off`. Applies to both initial enrollment (`add`) and subsequent training (`train`). Can be overridden per-camera via `[Camera.<name>].enroll_hdr`.
- **enroll_averaging**: Frame averaging to reduce sensor noise (especially on IR cameras). Applies to both enrollment and training. Can be overridden per-camera via `[Camera.<name>].enroll_averaging`.
- **enroll_average_frames**: Number of frames to average during enrollment and training (bounded 1 to 15; `0` is rejected). Can be overridden per-camera via `[Camera.<name>].enroll_average_frames` (omit the per-camera key to inherit the global `[Capture]` value).
- **ir_ambient_subtraction**: Deferred in this release (must be `off` or omitted). Requests to enable it are rejected fail-closed. Overrides per camera via `ambient_subtraction` are similarly deferred.

> **Capture Precedence:** Per-camera settings in `[Camera.<name>]` take precedence over global `[Capture]` defaults. Verification/authentication uses separate speed-focused settings (`verify_averaging`, `verify_average_frames`) and defaults to fast single-frame capture.
>
> **IR Burst Completeness & Overexposure Filtering:** IR captures read a candidate burst, reject ambiguous or overexposed frames, and require complete frame bursts (retrying once on a transient failure). Enabling `verify_averaging` trades extra capture latency for noise reduction and can fail if too many frames in the burst are dropped or blown out. A frame counts as overexposed when more than 2 % of its pixels are at 250 or above; this limit has no setting. The log names the reason for a rejected burst: `All frames dark` points at the emitter, `All lit frames overexposed` at the exposure.

#### Embedding Labels

New and renamed embedding labels (`setLabel`, `train --new`, or creating a new label during `train`) must be 1 to 32 characters using `[a-zA-Z0-9_.-]`, without a leading `.` or `..`. Existing legacy labels (such as labels containing spaces) remain valid for `remove` and in-place `train` refinement.

`linuxcampam remove` deletes a label from all face data in the profile, also from that of a camera that is not in `config.ini` now. `linuxcampam list` shows the labels of the configured cameras. With an `ir` or `rgb` camera it shows the labels of both types.

#### 5. Proximity Sensor (Optional)

Configure native support for human presence sensors (like the ITE8353) to detect human presence and optimize authentication.

```ini
[Hardware]
proximity_sensor = auto
proximity_sensor_id = ITE8353
proximity_enforce = false

[Proximity]
wake_enabled = true
always_wake_on_presence_detected = true
wake_confidence_threshold = 50
lock_enabled = false
lock_confidence_threshold = 5
lock_timeout_seconds = 10
lock_command = loginctl lock-sessions
```

- **proximity_sensor**: `auto` (use if found), `enabled` (fail if not found), or `disabled`.
- **proximity_sensor_id**: The ACPI/I2C identifier for the sensor (default: `ITE8353`).
- **proximity_enforce**: If `true`, authentication will instantly fail if the proximity sensor reports no human is present. If `false` (default), the sensor provides observational presence data without blocking authentication.
- **wake_enabled / lock_enabled**: Toggles native OS waking and locking based on presence.
- **always_wake_on_presence_detected**: If `true` (default), automatically emits a wake event whenever the user's presence is newly detected. **Security Warning:** Enabling this allows "zero-interaction" unlocking, which is vulnerable to unintended walk-by unlocks. Note that physical coercion is an inherent risk to all biometrics regardless of this setting. See the [Threat Model](THREAT_MODEL_AND_RISK_ASSESSMENT.md) for details.
- **wake_confidence_threshold / lock_confidence_threshold**: Confidence thresholds (0-100) to trigger wake or lock. Decoupling these prevents rapid toggling.
- **lock_timeout_seconds**: Time in seconds the user must be absent before the `lock_command` is executed.
- **lock_command**: The executable to run when locking. It is checked when the daemon starts: a command line with a quote that is not closed stops the start. `#` and `;` begin a comment unless they stand inside single or double quotes, so write a colour as `"#000000"`. Quote a path with a space on its own: `"/opt/my locker" --color "#000000"`. Double quotes around the whole value are removed, so a path with a space and no arguments needs single quotes: `'/opt/my locker'`. The daemon waits up to 10 seconds for the command. A command that is still running then is left running, so a screen locker that stays in the foreground keeps the screen locked; it ends when the service stops or restarts. At most eight such commands run at the same time; a further one is ended after its 10 seconds.
- **A failed lock command**: The daemon runs it again while you are still away. A command has failed when it ends with a status other than 0, cannot be started, or is ended by a signal. The daemon waits 1 second, then 2, 4, 8, 16, 32 and then 60 seconds between the runs. After 11 runs, about five minutes, it stops and logs that the screen is not locked. It also stops when the sensor sees you again. The next time you leave, it starts over. A command that is still running after 10 seconds does not count as failed, unless eight such commands run already: then it is ended and counts as failed.

> [!WARNING]
> **Secure Execution:** For security reasons, the `lock_command` is executed directly via `posix_spawnp` (bypassing `/bin/sh`). Shell features such as pipes (`|`), redirects (`>`), `&&`, and variable expansion are **not supported**. Use a program with plain arguments, for example `/usr/bin/loginctl lock-sessions`.

**The command runs as root, inside the service.** It does not have the environment of your desktop: no `WAYLAND_DISPLAY`, `DISPLAY`, `XDG_RUNTIME_DIR` or session bus. So a screen locker such as `swaylock`, `hyprlock` or `i3lock` does not work as `lock_command`. It cannot reach your screen and fails.

Keep the default, `loginctl lock-sessions`. It asks logind to send a lock signal to all sessions. GNOME and KDE Plasma lock on this signal. On other desktops, start a helper in your own session that waits for the signal and runs the locker:

```text
# Sway: in the Sway config
exec swayidle -w lock 'swaylock -f -c 000000'

# i3: in the i3 config
exec --no-startup-id xss-lock -- i3lock -n -c 000000

# Hyprland: in hypridle.conf (hypridle must be running)
general {
    lock_cmd = pidof hyprlock || hyprlock
}
```

`loginctl` reports success also when no desktop reacts to the signal. The daemon cannot see this. Test your setup once: run `sudo loginctl lock-sessions` and check that the screen locks.

<!-- break blockquotes -->

> [!NOTE]
> **Proximity Sensor Data Interpretation:** The ITE8353 is a proprietary hardware sensor. LinuxCamPAM parses its undocumented 12-byte HID protocol based on observed behavior. The 8th byte is interpreted as a **confidence score or timeout counter** (0-100%), not physical distance, because it counts down uniformly from 100 to 0 before triggering an "Away" state.

### Smart Defaults & Backward Compatibility

### Smart Setup Tool

A helper script `linuxcampam-setup-config` is provided (and run at install time) to automatically detect connected cameras and generate a compatible configuration. It is recommended to run this tool first before manually editing the config.

The tool takes the cameras from the search of the daemon (`linuxcampamd --list-cameras`), so the daemon and the tool agree on what an IR camera is. With a daemon that does not have this option, the tool decides the types itself from the pixel formats that `v4l2-ctl` shows.

As long as the file names no camera, the tool saves one IR camera and one colour camera that it finds as `preferred_camera_ir` and `preferred_camera_rgb` under `[Hardware]`, with their `/dev/v4l/by-path/` or `/dev/v4l/by-id/` names. A camera without such a name is not saved. These two settings are preferences for the search of the daemon: when the search finds several cameras of a type, it takes the preferred one. That is useful with an external camera next to the built-in one. To prefer another camera, edit the line. The tool keeps a preference that is already in the file; delete the line to let the tool choose again.

The daemon looks at the preferences when it searches: at its start, and when a camera is missing or has changed. A preferred camera that comes back while another camera of its type stands in is used again after the next restart of the service. The daemon log names a preference that it could not use.

With `preferred_camera_strict = true` no other camera stands in for a preferred camera that the search does not find. That type of camera is then missing for the daemon, as if none were connected, and it counts as a camera that the machine has. For the IR camera this means: while the preferred IR camera is not connected, face login is refused for every user (not under `lenient`) and `linuxcampam add` is refused (`train` still works with the cameras that are left), also when another camera with a grey format is connected. The option protects only a type that has a preferred camera: without `preferred_camera_ir` any IR camera is accepted as before, and the daemon logs a warning. The daemon searches again before each request, so it also notices a camera that was replaced while it runs; this costs a little time at each request. Write the preference as a `/dev/v4l/` name: a device number can belong to another camera. The option is off by default, and the tool does not set it. Use it when the cameras of the machine do not change. After you replace a camera, correct the `preferred_camera_*` line; until then `add` is refused, and face login is off for every user if it is the IR camera (under `adaptive` and `strict`) or the colour camera (under `strict`). For the colour camera: under `adaptive`, on a machine with an IR camera, the daemon goes on with the IR camera alone, so for login the option adds no security there; `add` is still refused.

The tool does not name the cameras for the daemon (`camera_path_ir`, `camera_path_rgb`). As long as the file names no camera, the daemon searches for the cameras at each start, checks the kind of each camera at each request, and refuses a face while an IR camera that was used before is missing (see below). A camera that the file names is taken as your decision and ends these checks. So the tool leaves that decision to you. A tool that named what it sees could run just when the IR camera is switched off or not ready, and would then name the colour camera alone. A preference does no harm in that case: a preferred camera that is absent, or that is not of this type, is not used, and the missing IR camera is still missed.

If the file already has an active, non-empty `camera_path_ir` or `camera_path_rgb` line under `[Hardware]`, or a `[Cameras] names` line, the daemon does not search, so the tool saves no preference. It then updates a `camera_path_*` line for a camera of that type that it finds. It uses the `/dev/v4l/by-path/` or `/dev/v4l/by-id/` name when there is one. It keeps a `/dev/v4l/` name of the file when the camera that it finds has no such name, when it is a `by-id` name, and when it still names the same camera. A line for a type of camera that it does not find stays, with a warning. The tool never takes a camera out of the file. For the daemon a camera with a grey format is a colour camera when it also offers MJPG, YUYV, RGB3 or BGR3. Among several IR cameras of the daemon the tool takes one without any colour format first, and it takes a colour camera before a camera without a known format.

If the `[Cameras]` section is missing, the system attempts to auto-detect your configuration:

1. **Explicit Legacy Config**: If `Hardware.camera_path_ir` or `Hardware.camera_path_rgb` are present in `config.ini` (old format), they are honored.
2. **Auto-Detection**: If no configuration is present, the daemon picks the cameras by their pixel formats, not by their device numbers. Among several cameras of a type it takes the one that `preferred_camera_ir` or `preferred_camera_rgb` names, and otherwise the first one:
   - **IR and colour camera**: IR is **Mandatory**, the colour camera is **Conditional** (min_brightness=40).
   - **One of the two**: it is **Mandatory**.
   - **Fallback**: otherwise the first camera that was found, as generic and **Mandatory**.

   With `preferred_camera_strict = true` a type whose preferred camera is not found gets no camera, and the fallback is not used.

A camera that was detected automatically and is gone later is not replaced by the one that is left. Under `adaptive`, verification is refused while the IR camera is missing, if the user has IR face data or if the daemon has seen an IR camera since it started. Under `strict` this holds for the RGB camera too. `lenient` accepts any one camera. The same holds when the device number of the IR camera now belongs to a colour camera. The daemon checks its cameras at each request and searches again when one is missing or has changed, so a camera that comes back, also under another device number, is found without a restart. The daemon log names the missing camera; `linuxcampam test <username>` does too, unless the pause after failed captures is active. `linuxcampam add` is refused while a camera that the daemon has seen is missing: connect it, or name the cameras in `config.ini` as the message says. The daemon forgets the cameras it has seen when the service restarts; the IR face data in a profile still counts then. Do not restart the service to add a user without the IR camera: such a user has no IR data and is verified on the RGB camera alone.

If you removed the IR camera for good, name the camera that is left and restart the service (`sudo systemctl restart linuxcampam`). The stored RGB face data stays valid:

```ini
[Hardware]
camera_path_rgb = /dev/v4l/by-id/<your camera>
```

`linuxcampam remove` does not end the need for the IR camera, because it works without root. To start again for one user, delete `/etc/linuxcampam/users/<username>.json` as root and enroll the user again with the IR camera connected. A user who is enrolled without it has no IR data.

### Security Settings

Protect against brute-force attacks by limiting the number of consecutive failures.

```ini
[Security]
lockout_attempts = 5
lockout_duration_sec = 300
require_confirmation = true
allow_remote_sessions = false
confirmation_exempt_services = gdm-password, sddm, lightdm, login, swaylock, i3lock, xscreensaver, kscreenlocker, kde, kde-face, systemd-user
```

- **lockout_attempts**: Number of failed attempts before temporary lockout.
- **lockout_duration_sec**: Duration of lockout in seconds (default 300s = 5 minutes).
  - Only a verification that got a usable frame and did not find the enrolled face in it counts toward the lockout. Every other failed verification of an enrolled user (timeout, camera or emitter failure, a frame that is too dark, the camera policy, the proximity re-check, models that do not load) starts a pause for that user instead: 1 second, doubled with each such failure in a row, up to 30 seconds. During the pause the daemon refuses face requests for that user at once, also from `sudo` and login managers, and PAM falls back to the password. A success, or a failure that counts toward the lockout, ends the row. A request whose client goes away in the first half of the deadline (for example Ctrl-C at `sudo`) is not counted; later it counts like a timeout. The pause has no setting.
- **require_confirmation**: If `true` (default), blocks silent privilege escalation by requiring you to press `<Enter>` to invoke the camera, or type a password to seamlessly bypass face authentication altogether. This stops passive authentication; it does not stop malware already running as you, which can answer the prompt itself.
- **allow_remote_sessions**: If `false` (default), face authentication is skipped for remote logins (`sshd`, `cockpit`, `xrdp-sesman`, `remote`, or any session whose `PAM_RHOST` is another host) and for programs such as `sudo` inside a remote session, and PAM falls back to the password. Leave this off: the camera can only see whoever is at the machine, not the remote user.
  - **Open SSH session**: The module asks logind (or elogind) for the session of the calling process. A program in no session of its own, such as a login screen or a terminal that the systemd user manager started, asks for the password while you have a remote session open. The same holds for a cron or at job, and for a login that logind gives no seat, for example on a serial line. `sudo` in a tmux or screen server that was started over SSH asks for the password also when you attach to it at the desk. `loginctl list-sessions` shows your sessions. Without logind, only the service name and `PAM_RHOST` are checked.
  - **Known limitation**: If sudoers enables both `pam_rhost` and `fqdn`, `sudo` can pass the machine's canonical hostname (such as `mybox.example`) as `PAM_RHOST` while `gethostname()` returns `mybox`. The names don't match, so face authentication is skipped for local `sudo` and the password is used instead. Default Linux `sudo` configurations aren't affected. To restore face authentication, add `Defaults !pam_rhost` to sudoers with `visudo`, rather than setting `allow_remote_sessions = true`, which would re-enable it for real remote logins.
- **confirmation_exempt_services**: A comma-separated list of PAM services that bypass the confirmation prompt. These are typically explicit login events where the camera should activate instantly to avoid user fatigue.

#### KDE Lock Screen

KDE Plasma handles facial authentication differently than other environments. To avoid being prompted for your password immediately after your face is scanned, LinuxCamPAM injects an empty token to trick the KWallet PAM module.

```ini
[Security]
kde_lockscreen = auto
```

| Mode | Behavior |
| --- | --- |
| `auto` (default) | Analyzes your KDE PAM stack. Uses `single_enter` if a KWallet auth rule is found, otherwise uses `legacy`. |
| `single_enter` | Forces injection of the empty token. Bypasses the extra KWallet prompt. Requires you to press Enter to initiate a scan (unless explicitly exempted). |
| `legacy` | Does not inject an empty token. KDE will ask for an empty password after scanning. |

*Upgrade Note:* If you relied on the `kde` service being exempt from confirmation in older versions (where the camera activated immediately on lock), and your stack automatically resolves to `single_enter`, you will now need to press Enter to scan. You can opt out by setting `kde_lockscreen = legacy`.

*Manual Fallback:* If your distribution's PAM stack isn't auto-detected, you can manually remove the `auth optional pam_kwallet5.so` line from `/etc/pam.d/kde`.

##### Plasma 6.8 and Later: the `kde-face` Service

Plasma 6.8 can run face authentication as a PAM service of its own, `kde-face`. The lock screen then shows a button for each method. With **Password** selected, the camera is not used, so typing never waits for it. With **Face** selected, the camera scans. Plasma starts with the method that last unlocked the screen. `kde_lockscreen` is not involved.

> [!IMPORTANT]
> **No confirmation:** With **Face** selected, moving the mouse or pressing any key on the lock screen starts a scan, and a match unlocks at once. Nothing asks for Enter first. If you lock the screen but stay in view of the camera, someone else can unlock it by moving the mouse. If you also use a proximity sensor, set `wake_enabled = false` under `[Proximity]`, because its wake event is a key press too. To decide each time, select **Password** before you leave, or do not turn on this service. See section 3.8 of the [threat model](THREAT_MODEL_AND_RISK_ASSESSMENT.md).

1. Create `/etc/pam.d/kde-face`, unless your distribution already ships it.

   On Arch Linux:

   ```text
   #%PAM-1.0
   auth        required      pam_linuxcampam.so
   account     include       system-auth
   password    required      pam_deny.so
   session     include       system-auth
   ```

   On Debian and Ubuntu:

   ```text
   #%PAM-1.0
   auth        required      pam_linuxcampam.so
   @include common-account
   password    required      pam_deny.so
   @include common-session
   ```

2. If `/etc/pam.d/kde` has a `pam_linuxcampam.so` line, back the file up and remove that line. Keep the lines that check your password. If the module comes from a shared file such as `system-auth` or `common-auth` instead, the password prompt still starts the camera too.
3. If you set `confirmation_exempt_services` yourself, add `kde-face` to it. It is in the default list. Without it, the module asks for Enter, which the lock screen has no field for.
4. Turn it on for your user:

   ```bash
   kwriteconfig6 --file kscreenlockerrc --group Authenticators --key Face true
   ```

Keep a second session open (for example, a text console) while you test. Lock the screen, then try your password first and your face second.

If the face does not match, or the camera or the service is not available, the screen stays locked and **Password** still works. While the lock screen is visible, Plasma tries again about every second, so `lockout_attempts` is reached quickly. After several quick failures, Plasma turns the **Face** button off until the next lock.

### Advanced Configuration Security

`/etc/linuxcampam/config.ini` must belong to `root:root` and have mode `0644`; its directory must have mode `0755`. Do not use mode `0600`. A screen locker such as `kscreenlocker` or `swaylock` runs the PAM module as your user. When it cannot read the file, face unlock does not work there, and the password is used. The system log then names the file and the mode. The module does not use its defaults in this case, because they could be weaker than your settings. To correct the mode, run:

```bash
sudo chmod 0644 /etc/linuxcampam/config.ini
```

Every local user can read the file, so do not put secrets into it, for example a password or a token in `lock_command` or `welcome_message`. The settings themselves are safe to read. They show the policy and the limits, but nobody gets in without the face. The face data is stored separately, in a directory that only root can read.

These permissions prevent unprivileged modification. Advanced threats (e.g., rogue root scripts) can be mitigated using the following OS-level hardening techniques:

#### 1. The Immutable Flag (`chattr`) - *Highly Recommended*

The simplest and most effective defense is making the configuration file immutable. Once set, not even the `root` user can modify, delete, or rename the file. *(Note: The interactive setup script provides a prompt to enable this easily).*

```bash
sudo chattr +i /etc/linuxcampam/config.ini
```

To update the configuration later, temporarily unlock it: `sudo chattr -i /etc/linuxcampam/config.ini`.

#### 2. Mandatory Access Control (AppArmor / SELinux)

If you use AppArmor or SELinux, you can write a strict profile that dictates exactly which binaries are allowed to write to `/etc/linuxcampam/config.ini` (e.g., only `/usr/bin/nano` or `/usr/bin/vim` when launched by your specific admin user). This prevents a compromised daemon or background script from altering it, even if they have root privileges. *(Note: We currently have AppArmor profiles on our Roadmap to implement natively).*

#### 3. Read-Only Mounts

For extremely high-security environments (like kiosks or corporate endpoints), the entire `/etc/linuxcampam` directory (or the whole root filesystem) can be mounted as read-only (`ro`). This enforces state at the filesystem level.

### System Integration (UID Filtering)

By default, the module ignores system users (like `sddm` or `gdm`) to prevent the camera from turning on during the login screen initialization. This prevents conflicts where the greeter grabs the camera before you can.

You can configure this behavior in the `[Security]` section:

```ini
[Security]
min_uid = 1000
show_welcome = true
welcome_message = "LinuxCamPAM: Welcome, %u!"
```

- **Standard Method (Recommended)**: Leave `min_uid` at `1000`. This effectively tells the module: "If the user has a UID less than 1000, don't even try to authenticate them." This is the safest and easiest way to avoid boot-up loops.
- **Manual PAM Method (Advanced)**: Set `min_uid = 0` to disable this check. Do this only if you want to control everything yourself using PAM configuration files (e.g., adding `pam_succeed_if.so uid >= 1000` manually in `/etc/pam.d/common-auth`). If you disable this setting and don't add your own safeguards, your login screen might hang while it waits for a face that isn't there.

### Welcome Message

By default, a welcome message is displayed upon successful authentication. You can customize or disable it in the `[Security]` section:

- **show_welcome**: `true` or `false`. If `false`, the module succeeds silently. This can also be overridden per-auth by passing `no_welcome` as a PAM argument in `/etc/pam.d/`.
- **welcome_message**: Custom string. Use `%u` to inject the username. Quotes are optional but recommended for strings with spaces.
- **Compile-time Override**: If the module was compiled with `cmake -DDISABLE_WELCOME_MESSAGE=ON ..`, all welcome message logic is stripped for maximum security/stealth. INI settings and PAM arguments will have no effect.

### GPU Stability

If you experience system freezes with OpenCL (common with Mesa Rusticl on AMD), enable explicit synchronization:

```ini
[Performance]
gpu_flush = on
gpu_throttle_ms = 50
```

- **gpu_flush**: Force GPU sync after inference. Default: `on` (safe mode).
- **gpu_throttle_ms**: Sleep time between heavy GPU operations. Default: `20` (prevents UI lag on integrated graphics).

**Note:** The daemon wipes `~/.cache/opencv` on startup - old cached kernels can cause hangs after Mesa updates.

Authentication runs in a supervised worker process. The configured deadline includes
model loading, camera capture, and inference. On timeout, the daemon terminates the
worker and its IR helper processes before accepting another camera operation.
The next verification starts a fresh worker; lockout counters stay in the daemon.
PAM waits for the configured deadline plus four seconds for IPC. Walk-away locking
uses an independent timer and continues during verification, enrollment, or training.

Enrollment (`add`), training (`train`) and the camera test without a user name run in the same worker. `linuxcampam test` normally sends your user name; that is a verification with the timeout above. The deadline of enrollment, training and the camera test without a user name is 60 seconds and has no setting. The daemon also ends them when the command is stopped, for example with Ctrl-C. The daemon serves one camera request at a time, so face login waits while a face is enrolled; PAM falls back to the password after its own deadline.

Section and key names may be written in upper or lower case: `[auth]` and `[Auth]` are the
same section. The same setting must not appear twice, also not in another case. Values keep
their case.

A setting that is not used does not stop the daemon. The daemon writes a warning with its
name to the log at each start, and `linuxcampamd --check-config` prints it. Either the name
is unknown, for example because of a typo, or another setting takes its place, such as
`[Cameras] names` for `[Hardware] camera_path_ir`. Look for these warnings after each change:
a misspelled `policy` leaves the default policy in force.

Malformed INI syntax, invalid recognized values, and configuration read errors reject
the new configuration. A missing configuration file continues to use defaults.
`sudo linuxcampamd --check-config` says whether the daemon and the PAM module accept the
installed file, and why not; the packages run it after an upgrade and print a warning when
it is refused.
If an enforced proximity sensor disconnects or returns a read error, authentication
is denied until presence is reported again (restart the service to reconnect a failed sensor).
