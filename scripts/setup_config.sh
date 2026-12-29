#!/bin/bash
set -e

CONFIG_FILE="/etc/linuxcampam/config.ini"
LINUXCAMPAM_CLI=$(command -v linuxcampam || echo /usr/bin/linuxcampam)

# True when $1 is not a symbolic link, is owned by root or by uid $2, and is
# not writable by all users.
trusted_path() {
    local info owner mode
    [ ! -L "$1" ] || return 1
    info=$(stat -c '%u %a' -- "$1" 2>/dev/null) || return 1
    owner=${info% *}
    mode=${info#* }
    [ "$owner" = 0 ] || [ "$owner" = "$2" ] || return 1
    (( (8#$mode & 8#002) == 0 ))
}

# Prints the IR emitter installer that may run as root. It is looked for next to
# this script (a source checkout) and in the package directory, never in the
# current directory and never on the network.
find_ir_installer() {
    local script script_uid candidate
    script=$(readlink -f -- "${BASH_SOURCE[0]}") || return 1
    script_uid=$(stat -c %u -- "$script") || return 1
    for candidate in "${script%/*}/install_ir_emitter.sh" \
                     /usr/share/linuxcampam/install_ir_emitter.sh; do
        [ -f "$candidate" ] || continue
        if trusted_path "${candidate%/*}" "$script_uid" &&
           trusted_path "$candidate" "$script_uid"; then
            printf '%s\n' "$candidate"
            return 0
        fi
        echo "[Setup] Not running $candidate: it or its directory has another owner or is writable by all users." >&2
    done
    return 1
}

configure_kde() (
    # A subshell scopes EXIT/signal traps to this operation, including set -e failures.
    local mode=$1 dir tmp="" backup was_immutable=false
    cleanup_kde() {
        local status=$?
        trap - EXIT
        if [ -n "$tmp" ]; then rm -f -- "$tmp" || status=1; fi
        if [ "$was_immutable" = true ]; then
            chattr +i "$CONFIG_FILE" || { echo "[Setup] Cannot restore immutable flag." >&2; status=1; }
        fi
        exit "$status"
    }
    trap cleanup_kde EXIT
    trap 'exit 130' INT
    trap 'exit 143' TERM
    case "$mode" in
        auto|single_enter|legacy) ;;
        *) echo "Usage: $0 --configure-kde auto|single_enter|legacy" >&2
           return 2 ;;
    esac
    [ "$(id -u)" -eq 0 ] || { echo "[Setup] Run as root." >&2; return 1; }
    [ -f "$CONFIG_FILE" ] || { echo "[Setup] $CONFIG_FILE missing." >&2; return 1; }

    if command -v lsattr >/dev/null &&
       lsattr "$CONFIG_FILE" 2>/dev/null | cut -c 5 | grep -q i; then
        was_immutable=true
        chattr -i "$CONFIG_FILE" ||
            { echo "[Setup] Cannot clear immutable flag." >&2; return 1; }
    fi

    dir=$(dirname "$CONFIG_FILE")
    tmp=$(mktemp "$dir/.config.ini.XXXXXX")

    backup="$CONFIG_FILE.$(date +%Y%m%d_%H%M%S).bak"
    cp -p "$CONFIG_FILE" "$backup"
    awk -v mode="$mode" -f - "$CONFIG_FILE" > "$tmp" <<'AWK'
/^[[:space:]]*\[/ {
    if (in_sec && !done) { print "kde_lockscreen = " mode; done = 1 }
    section = $0
    sub(/[;#].*$/, "", section)
    # The daemon also accepts spaces inside the brackets.
    gsub(/[[:space:]]+/, "", section)
    in_sec = (tolower(section) == "[security]")
}
in_sec && tolower($0) ~ /^[[:space:]]*kde_lockscreen[[:space:]]*=/ {
    if (!done) { print "kde_lockscreen = " mode; done = 1 }
    next
}
{ print }
END {
    if (!done) {
        if (!in_sec) print "\n[Security]"
        print "kde_lockscreen = " mode
    }
}
AWK
    chmod --reference="$CONFIG_FILE" "$tmp"
    chown --reference="$CONFIG_FILE" "$tmp"
    mv -f "$tmp" "$CONFIG_FILE"
    echo "[Setup] kde_lockscreen = $mode (backup: $backup)"
    "$LINUXCAMPAM_CLI" check-kde --brief || true
)

case "${1:-}" in
    --check-kde)
        exec "$LINUXCAMPAM_CLI" check-kde "${@:2}"
        ;;
    --configure-kde)
        configure_kde "${2:-}"
        exit $?
        ;;
esac

FORCE_LOCK=false
# --non-interactive: ask nothing, also when a terminal is there. The package
# scripts pass it, because a question during an install cannot be answered.
NON_INTERACTIVE=false
for arg in "$@"; do
    if [ "$arg" == "--lock" ]; then
        FORCE_LOCK=true
    elif [ "$arg" == "--non-interactive" ]; then
        NON_INTERACTIVE=true
    fi
done

# Debian does not need the sudo package, and the package script is root already.
command -v sudo > /dev/null || sudo() { "$@"; }

# Handle Immutable Flag: Check if file is locked and temporarily unlock it
WAS_IMMUTABLE=false
# Puts the flag back on every way out that has not decided about it: an error,
# "exit", Ctrl-C and TERM.
restore_lock() {
    local status=$?
    trap - EXIT
    if [ "$WAS_IMMUTABLE" = true ]; then
        echo "[Setup] Restoring immutable lock on configuration file..."
        sudo chattr +i "$CONFIG_FILE" ||
            { echo "[Setup] Cannot restore immutable flag." >&2; status=1; }
    fi
    exit "$status"
}
trap restore_lock EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
if [ -f "$CONFIG_FILE" ] && command -v lsattr &> /dev/null; then
    if lsattr "$CONFIG_FILE" 2>/dev/null | cut -c 5 | grep -q "i"; then
        WAS_IMMUTABLE=true
        echo "[Setup] Configuration file is currently locked (immutable). Temporarily unlocking for setup..."
        sudo chattr -i "$CONFIG_FILE" || true
    fi
fi

# Default values if nothing detected
IR_CAM=""
RGB_CAM=""
# The pixel formats of a colour camera, as v4l2-ctl names them.
COLOUR_FORMATS="MJPG|JPEG|H264|HEVC|YUYV|YVYU|UYVY|VYUY|NV12|NV21|YU12|YV12|RGB3|BGR3"

echo "[Setup] detecting cameras..."

# Prints the cameras as the search of the daemon sees them, one "<type>
# <device>" per line, and fails when the installed daemon cannot do that. With
# this list only the daemon decides what an IR camera is, and the setup saves no
# preferred camera that the daemon then does not use. An older daemon takes an
# option that it does not know as a start of the service, so the daemon is asked
# only if its file holds the name of the option.
daemon_camera_list() {
    local daemon
    daemon=$(command -v linuxcampamd) || return 1
    grep -q -e '--list-cameras' -- "$daemon" 2> /dev/null || return 1
    "$daemon" --list-cameras 2> /dev/null
}

# True when v4l2-ctl shows a colour format for device $1, and also when it
# cannot say: without an answer the camera is not taken as a sure IR camera.
offers_colour() {
    local formats
    formats=$(v4l2-ctl -d "$1" --list-formats 2> /dev/null) || return 0
    grep -qE "$COLOUR_FORMATS" <<< "$formats"
}

if DAEMON_CAMERAS=$(daemon_camera_list); then
    echo "[Setup] Using the camera search of the daemon."
    IR_WITH_COLOUR=""
    GENERIC_CAM=""
    while read -r kind dev; do
        # Only lines of the known form count.
        [[ "$dev" =~ ^/dev/video[0-9]+$ ]] || continue
        case "$kind" in
            ir)
                # The search knows fewer colour formats than this script. Among
                # the cameras that are IR cameras for the search, one without
                # any colour format is the safer choice.
                if offers_colour "$dev"; then
                    [ -n "$IR_WITH_COLOUR" ] || IR_WITH_COLOUR="$dev"
                elif [ -z "$IR_CAM" ]; then
                    IR_CAM="$dev"
                fi
                ;;
            rgb)
                [ -n "$RGB_CAM" ] || RGB_CAM="$dev"
                ;;
            generic)
                # A camera without a format that the search knows. The search
                # takes it as a colour camera when it comes first.
                [ -n "$GENERIC_CAM" ] || GENERIC_CAM="$dev"
                ;;
        esac
    done <<< "$DAEMON_CAMERAS"
    if [ -z "$IR_CAM" ] && [ -n "$IR_WITH_COLOUR" ]; then
        IR_CAM="$IR_WITH_COLOUR"
        echo "[Setup] NOTE: $IR_CAM may also offer a colour format. The daemon takes it as an IR camera."
    fi
    RGB_CAM=${RGB_CAM:-$GENERIC_CAM}
    if [ -n "$IR_CAM" ]; then echo "[Setup] Found IR Candidate: $IR_CAM"; fi
    if [ -n "$RGB_CAM" ]; then echo "[Setup] Found RGB Candidate: $RGB_CAM"; fi
else
    # No daemon that can say it: the script looks at the pixel formats itself.
    if ! command -v v4l2-ctl &> /dev/null; then
        echo "[Setup] Error: v4l2-ctl could not be found. Please install v4l-utils."
        exit 1
    fi

    # Iterate over video devices
    for dev in /dev/video*; do
        if [ -e "$dev" ]; then
            # Check formats
            formats=$(v4l2-ctl -d "$dev" --list-formats 2>/dev/null || true)

            # Simple heuristic:
            # GREY/Y8/Y16 usually indicates IR or specialized monochrome.
            # MJPG/YUYV usually indicates standard RGB webcam.

            # A camera that also offers a colour format is not an IR camera.
            if echo "$formats" | grep -qE "GREY|Y8|Y10|Y12|Y16" &&
               ! echo "$formats" | grep -qE "$COLOUR_FORMATS"; then
                if [ -z "$IR_CAM" ]; then
                    IR_CAM="$dev"
                    echo "[Setup] Found IR Candidate: $dev"
                fi
            fi

            if echo "$formats" | grep -qE "$COLOUR_FORMATS"; then
                if [ -z "$RGB_CAM" ]; then
                    RGB_CAM="$dev"
                    echo "[Setup] Found RGB Candidate: $dev"
                fi
            fi
        fi
    done
fi

echo "[Setup] Configuration Selection:"
echo "  IR Camera: ${IR_CAM:-None}"
echo "  RGB Camera: ${RGB_CAM:-None}"

if [ -n "$IR_CAM" ]; then
    if ! command -v linux-enable-ir-emitter &> /dev/null; then
        echo ""
        echo "====================================================================="
        echo "[Setup] WARNING: IR Camera detected but linux-enable-ir-emitter is missing!"
        echo "        This tool is often required to turn on the IR LEDs."
        echo "====================================================================="
        
        if ! command -v apt-get &> /dev/null; then
            echo "[Setup] The bundled installer needs apt-get, so it cannot run on this system."
            echo "        Install linux-enable-ir-emitter yourself (on Arch Linux, from the AUR)."
            echo "        Then set ir_emitter_path under [Paths] in $CONFIG_FILE to its location,"
            echo "        for example /usr/bin/linux-enable-ir-emitter, and run:"
            echo "          sudo linux-enable-ir-emitter configure"
        # Check if we are running interactively (e.g. manual run by user vs apt postinst)
        elif [ "$NON_INTERACTIVE" != true ] && [ -t 0 ]; then
            read -p "[Setup] Would you like to download and install it now? [y/N] " -n 1 -r
            echo
            if [[ ! $REPLY =~ ^[Yy]$ ]]; then
                echo "[Setup] Skipping installation."
            elif ! installer=$(find_ir_installer); then
                echo "[Setup] No usable install_ir_emitter.sh was found. Nothing was installed."
                echo "        Reinstall the linuxcampam package, or run the setup from a source checkout."
            else
                echo "[Setup] Using $installer for installation."
                bash "$installer"
                echo ""
                IRE_VERSION=$(linux-enable-ir-emitter -V 2>/dev/null || echo "linux-enable-ir-emitter")
                echo "[Setup] $IRE_VERSION installed successfully."
                read -p "[Setup] Would you like to configure the IR emitter now? [Y/n] " -n 1 -r
                echo
                if [[ ! $REPLY =~ ^[Nn]$ ]]; then
                    echo "[Setup] Running configuration..."
                    
                    # Version 7.x (Rust) runs a Ratatui TUI. 
                    sudo linux-enable-ir-emitter configure
                    
                    # Clear screen and restore sane terminal state after TUI exit in case it crashed
                    stty sane || true
                    clear
                else
                    echo "[Setup] You can configure it later by running: sudo linux-enable-ir-emitter configure"
                fi
            fi
        else
            echo "[Setup] Running non-interactively (e.g. package install)."
            echo "[Setup] Please run 'sudo linuxcampam-setup-config' later if you wish to install it."
        fi
        echo "====================================================================="
        echo ""
    fi
fi

if [ ! -f "$CONFIG_FILE" ]; then
    echo "[Setup] Config file not found at $CONFIG_FILE."
    exit 0
fi

# Prints "ACTIVE EXAMPLE HEADER": the line numbers in file $3 of the active
# "$2 =" line of section $1, of the last commented one and of the section
# header. 0 means none. Upper and lower case are the same in section and key
# names, as for the daemon; a second spelling would be a duplicate there.
ini_find() {
    awk -v want="[$1]" -v key="$2" '
        BEGIN { want = tolower(want); key = tolower(key) }
        /^[ \t]*\[/ {
            name = $0
            sub(/[;#].*$/, "", name)
            gsub(/[ \t\r]/, "", name)
            inside = (tolower(name) == want)
            if (inside) header = NR
            next
        }
        inside && tolower($0) ~ ("^[ \t]*" key "[ \t]*=") { active = NR }
        inside && tolower($0) ~ ("^[ \t]*[;#][ \t]*" key "[ \t]*=") { example = NR }
        END { print active + 0, example + 0, header + 0 }' "$3"
}

# Sets "key = value" in [section]. The active line is replaced. Without one, a
# line is added after the commented example, else after the section header, else
# with a new section at the end. Comment lines are never changed.
update_ini() {
    local section=$1 key=$2 value=$3 file=$4 found active example header
    found=$(ini_find "$section" "$key" "$file")
    read -r active example header <<< "$found"
    if [ "$active" -gt 0 ]; then
        sudo sed -i "${active}s|.*|$key = $value|" "$file"
    elif [ "$example" -gt 0 ]; then
        sudo sed -i "${example}a $key = $value" "$file"
    elif [ "$header" -gt 0 ]; then
        sudo sed -i "${header}a $key = $value" "$file"
    else
        printf '\n[%s]\n%s = %s\n' "$section" "$key" "$value" | sudo tee -a "$file" > /dev/null
    fi || { echo "[Setup] Error: could not set $key in $file." >&2; return 1; }
}

# Prints a udev name of camera $1 that stays the same when the video numbers
# change, or $1 when udev made none that the daemon accepts. A by-path name
# comes first. A by-id name has no number of the USB interface: the colour
# sensor and the IR sensor of one camera module share it, and the link can
# point to the other sensor after the next start.
stable_camera_path() {
    local link
    for link in /dev/v4l/by-path/* /dev/v4l/by-id/*; do
        if [[ "${link##*/}" =~ ^[A-Za-z0-9._:-]+$ && "$link" != *..* && "$link" -ef "$1" ]]; then
            printf '%s\n' "$link"
            return 0
        fi
    done
    printf '%s\n' "$1"
}

# Prints the value of the active "$2 =" line of section $1, without quotes,
# spaces and comment. Prints nothing when there is no such line or when it is
# empty: the daemon takes both as "not set".
ini_value() {
    local active
    active=$(ini_find "$1" "$2" "$CONFIG_FILE")
    active=${active%% *}
    [ "$active" -gt 0 ] || return 0
    sed -n "${active}{s/^[^=]*=//;s/[;#].*//;s/[\"[:space:]]//g;p;}" "$CONFIG_FILE"
}

# Prints the camera that the [Hardware] line of key $1 names for the daemon.
camera_line() {
    ini_value Hardware "$1"
}

# The setup never names a camera for the daemon (camera_path_ir,
# camera_path_rgb) on its own, and it never takes one out of the file.
#
# The daemon searches for the cameras itself as long as the file names none. It
# then checks the kind of each camera before each verification, and it refuses
# a face while an IR camera that was used before is missing. A camera that the
# file names is taken as a decision of the administrator and ends these checks.
# A setup that named what it sees would make that decision by accident: with
# the IR camera switched off it would name the colour camera alone, and a udev
# by-path name is the name of a USB port, not of a camera.
#
# So the setup saves what it finds as a preference (preferred_camera_ir,
# preferred_camera_rgb). The search and its checks go on; the daemon only takes
# a preferred camera first when it finds several of a type.

# Saves camera $2 as the preferred camera of key $1, when the file has no
# preference for it yet. A preference that is there stays: the administrator
# may have chosen another camera than the first one. Only a name from udev is
# saved: a number says nothing about the camera after the next start.
save_preference() {
    local key=$1 path=$2 current
    current=$(ini_value Hardware "$key")
    if [ -n "$current" ]; then
        # Not when it is another name of the same camera, and not for a camera
        # that could not be saved anyway.
        if [[ "$path" == /dev/v4l/by-* ]] && ! [ "$current" -ef "$path" ]; then
            echo "[Setup] Kept '$key = $current'. The camera that was found now is $path."
            echo "        Delete the line to save that one at the next run."
        fi
        return 0
    fi
    if [[ "$path" != /dev/v4l/by-* ]]; then
        echo "[Setup] udev has no name for $path, so it is not saved as a preferred camera."
        return 0
    fi
    update_ini "Hardware" "$key" "$path" "$CONFIG_FILE"
}

# Updates the [Hardware] line of key $1 to camera $2, when the file names a
# camera there.
save_camera() {
    local key=$1 path=$2 current
    current=$(camera_line "$key")
    [ -n "$current" ] || return 0
    # A udev name of the file stays in three cases. The camera that was found
    # has none: a number can belong to another camera after the next start. It
    # is a by-id name: the setup itself writes by-path names, so somebody chose
    # this one, and the by-path name would only name a port. It still names the
    # camera that was found.
    if [[ "$current" == /dev/v4l/by-* ]] &&
       { [[ "$current" == /dev/v4l/by-id/* || "$path" != /dev/v4l/by-* ]] ||
         [ "$current" -ef "$path" ]; }; then
        echo "[Setup] Kept '$key = $current'."
        return 0
    fi
    update_ini "Hardware" "$key" "$path" "$CONFIG_FILE"
}

# Says that the [Hardware] line of key $1 stays, although no camera of its type
# was found.
keep_camera_line() {
    local key=$1 current
    current=$(camera_line "$key")
    [ -n "$current" ] || return 0
    echo "[Setup] WARNING: kept '$key = $current'. No camera of this type was detected now."
    echo "        If it was removed for good, or if the line names a camera of the other"
    echo "        type (older versions of this setup wrote that), delete the line from"
    echo "        $CONFIG_FILE."
}

IR_PATH=""
RGB_PATH=""
if [ -n "$IR_CAM" ]; then IR_PATH=$(stable_camera_path "$IR_CAM"); fi
if [ -n "$RGB_CAM" ]; then RGB_PATH=$(stable_camera_path "$RGB_CAM"); fi

# True when the file names cameras for the daemon, so that it does not search.
NAMED_CAMERAS=false
if [ -n "$(ini_value Cameras names)$(camera_line camera_path_ir)$(camera_line camera_path_rgb)" ]; then
    NAMED_CAMERAS=true
fi

# Records camera $2 of type $1 (ir or rgb): in the line that names it, when the
# file names cameras, and as a preference for the search otherwise.
record_camera() {
    if [ "$NAMED_CAMERAS" = true ]; then
        # A line names a camera for good, and the daemon does not check the
        # kind of a named camera. So a second choice is never put there: not an
        # IR camera that may also offer colour, and not a camera without a
        # known format.
        if { [ "$1" = ir ] && [ "$IR_CAM" = "${IR_WITH_COLOUR:-}" ]; } ||
           { [ "$1" = rgb ] && [ "$RGB_CAM" = "${GENERIC_CAM:-}" ]; }; then
            if [ -n "$(camera_line "camera_path_$1")" ]; then
                echo "[Setup] Kept the camera_path_$1 line: $2 is only a second choice for this type."
            fi
            return 0
        fi
        save_camera "camera_path_$1" "$2"
    else
        save_preference "preferred_camera_$1" "$2"
    fi
}

if [ -n "$IR_CAM" ] && [ -n "$RGB_CAM" ]; then
    echo "[Setup] Mode: IR + RGB (Preferred)"
    record_camera ir "$IR_PATH"
    record_camera rgb "$RGB_PATH"
    # Keep min_brightness default (40)
elif [ -n "$IR_CAM" ]; then
    echo "[Setup] Mode: IR Only"
    record_camera ir "$IR_PATH"
    keep_camera_line camera_path_rgb
elif [ -n "$RGB_CAM" ]; then
    echo "[Setup] Mode: RGB Only"
    echo "[Setup] If this machine has an IR camera, connect it before you enroll a face."
    record_camera rgb "$RGB_PATH"
    keep_camera_line camera_path_ir
else
    echo ""
    echo "=============================================="
    if [ "$NON_INTERACTIVE" = true ] || [ ! -t 0 ] || [ "$DEBIAN_FRONTEND" = "noninteractive" ]; then
        echo "[Setup] WARNING: No cameras detected!"
        echo "=============================================="
        echo ""
        echo "Running non-interactively. Ignoring missing camera to continue setup."
        echo "Please manually configure cameras later in: $CONFIG_FILE"
        echo ""
    else
        echo "[Setup] FATAL: No cameras detected!"
        echo "=============================================="
        echo ""
        echo "LinuxCamPAM requires at least one camera to function."
        echo ""
        echo "Troubleshooting:"
        echo "  1. Check if cameras are connected: ls -la /dev/video*"
        echo "  2. Check camera details: v4l2-ctl --list-devices"
        echo "  3. Verify permissions: groups \$USER | grep video"
        echo ""
        echo "If you have a camera but it wasn't detected, please"
        echo "manually configure it in: $CONFIG_FILE"
        echo ""
        exit 1
    fi
fi

if [ "$NAMED_CAMERAS" != true ] &&
   [ -n "$(ini_value Hardware preferred_camera_ir)$(ini_value Hardware preferred_camera_rgb)" ]; then
    echo "[Setup] $CONFIG_FILE has the preferred cameras. The daemon still searches"
    echo "        for the cameras at each start and checks the kind of each camera. It"
    echo "        takes a preferred camera first when it finds several of a type."
    echo "        To name a camera yourself, see 'man linuxcampam.conf'."
elif [ -n "$IR_CAM$RGB_CAM" ] && [ "$NAMED_CAMERAS" != true ]; then
    echo "[Setup] No camera is saved in $CONFIG_FILE. The daemon searches for the cameras"
    echo "        at each start and checks the kind of each camera. To name a camera"
    echo "        yourself, see 'man linuxcampam.conf'."
fi

echo "[Setup] Checking System RAM and CPU..."
TOTAL_MEM_KB=$(grep MemTotal /proc/meminfo | awk '{print $2}')
# 4GB = 4000000 KB roughly
THRESHOLD_KB=4000000

# Check for AVX (Modern x86) or NEON/ASIMD (Modern ARM)
HAS_FAST_CPU=false
if grep -q "avx" /proc/cpuinfo; then
    HAS_FAST_CPU=true
elif grep -qE "asimd|neon|vfpv4" /proc/cpuinfo; then
    HAS_FAST_CPU=true
elif grep -q "rv64.*v" /proc/cpuinfo; then
    HAS_FAST_CPU=true
fi

KEEP_ALIVE=0

if [ "$TOTAL_MEM_KB" -lt "$THRESHOLD_KB" ]; then
    if [ "$HAS_FAST_CPU" = true ]; then
        echo "[Setup] Low RAM ($TOTAL_MEM_KB kB) + Fast CPU. Enabling Hybrid Mode (60s)."
        KEEP_ALIVE=60
    else
        echo "[Setup] Low RAM ($TOTAL_MEM_KB kB) and Slow CPU. Forcing Instant Mode."
        KEEP_ALIVE=0
    fi
else
    echo "[Setup] Sufficient RAM ($TOTAL_MEM_KB kB). Using Instant Mode."
    KEEP_ALIVE=0
fi

# Adds the [Performance] section when the file has none.
update_ini "Performance" "model_keep_alive_sec" "$KEEP_ALIVE" "$CONFIG_FILE"


echo "[Setup] Checking Init System (Systemd vs Non-Systemd)..."
if command -v systemctl &> /dev/null && [ -d /run/systemd/system ]; then
    echo "[Setup] Systemd detected. Using Journal Logging."
    LOG_FILE=""
else
    echo "[Setup] Non-Systemd environment detected. Using File Logging."
    LOG_FILE="/var/log/linuxcampam.log"
fi

# A file without a [General] section gets one.
general=$(ini_find General log_level "$CONFIG_FILE")
if [ "${general##* }" -eq 0 ]; then
    update_ini "General" "log_level" "info" "$CONFIG_FILE"
fi
# Only set log_file if the file does not name it at all, also not in a comment
# (respect existing user config). It goes into [General]: at the end of the
# file it would belong to the last section, where the daemon does not read it.
if [ -n "$LOG_FILE" ] && ! grep -qi "log_file" "$CONFIG_FILE"; then
    update_ini "General" "log_file" "$LOG_FILE" "$CONFIG_FILE"
fi

# A screen locker runs the PAM module as the user, so every user must be able to
# read the file. It holds no secrets.
config_mode=$(stat -c %a -- "$CONFIG_FILE")
if (( (8#$config_mode & 8#004) == 0 )); then
    sudo chmod a+r "$CONFIG_FILE"
    echo "[Setup] $CONFIG_FILE had mode $config_mode. Every user can read it now; screen lockers need this."
fi

echo "[Setup] Config updated."

if [ "$FORCE_LOCK" = true ]; then
    echo ""
    echo "====================================================================="
    echo "[Setup] --lock flag detected. Locking configuration file..."
    if command -v chattr &> /dev/null; then
        sudo chattr +i "$CONFIG_FILE"
        echo "[Setup] Configuration LOCKED."
        echo "[Setup] Important: Run 'sudo chattr -i $CONFIG_FILE' before manual editing."
    else
        echo "[Setup] 'chattr' command not found. Skipping lock."
    fi
    echo "====================================================================="
    WAS_IMMUTABLE=false
elif [ "$NON_INTERACTIVE" != true ] && [ -t 0 ] && [ "$DEBIAN_FRONTEND" != "noninteractive" ]; then
    echo ""
    echo "====================================================================="
    echo "[Setup] For maximum security against malicious background scripts,"
    echo "        it is highly recommended to lock the configuration file."
    read -p "[Setup] Would you like to lock the configuration file now? [Y/n] " -n 1 -r
    echo
    if [[ ! $REPLY =~ ^[Nn]$ ]]; then
        if command -v chattr &> /dev/null; then
            sudo chattr +i "$CONFIG_FILE"
            echo "[Setup] Configuration LOCKED."
            echo "[Setup] Important: Run 'sudo chattr -i $CONFIG_FILE' before manual editing."
        else
            echo "[Setup] 'chattr' command not found. Skipping lock."
        fi
    else
        echo "[Setup] Configuration left unlocked."
    fi
    echo "====================================================================="
    WAS_IMMUTABLE=false
fi
# In every other run (e.g. an apt upgrade) the EXIT trap restores the lock.
