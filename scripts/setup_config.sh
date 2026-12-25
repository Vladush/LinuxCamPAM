#!/bin/bash
set -e

CONFIG_FILE="/etc/linuxcampam/config.ini"
LINUXCAMPAM_CLI=$(command -v linuxcampam || echo /usr/bin/linuxcampam)
# linuxcampamd runs as root, so the emitter tool (version 7 and later) reads this file.
IRE_ROOT_CONFIG="/root/.config/linux-enable-ir-emitter.toml"
# The lines that the tool writes, for video devices only.
IRE_CONFIG_LINES='^[[:space:]]*(#.*|\[?\["(usb-[^"\\]+|/dev/video[0-9]+|/dev/v4l/by-(id|path)/[^"/\\]+)"(\.(savelist|blacklist))?\]\]?|(unit|selector) = [0-9]+|control = \[[0-9, ]*\])?[[:space:]]*$'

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
    gsub(/^[[:space:]]+|[[:space:]]+$/, "", section)
    in_sec = (section == "[Security]")
}
in_sec && /^[[:space:]]*kde_lockscreen[[:space:]]*=/ {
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

# Older versions keep their configuration in /etc, where root finds it.
ir_emitter_needs_root_config() {
    ! linux-enable-ir-emitter -V 2>/dev/null | grep -qE '(^|[^0-9.])[0-6]\.[0-9]' &&
        ! sudo test -s "$IRE_ROOT_CONFIG"
}

copy_ir_emitter_config_for_root() {
    local user=$1 user_config=$2 config
    # Read it as the user: root would follow a link to a file the user cannot read.
    config=$(sudo -u "$user" cat -- "$user_config") || return 1
    # As root, the tool opens every path in this file for writing.
    if [ -z "$config" ] || grep -qvE "$IRE_CONFIG_LINES" <<< "$config"; then
        echo "[Setup] $user_config has entries that are not for a video device."
        return 1
    fi
    sudo install -Dm600 /dev/null "$IRE_ROOT_CONFIG" &&
        printf '%s\n' "$config" | sudo tee "$IRE_ROOT_CONFIG" > /dev/null
}

offer_ir_emitter_root_config() {
    local user user_home user_config=""
    echo ""
    echo "====================================================================="
    echo "[Setup] WARNING: linux-enable-ir-emitter is not configured for root!"
    echo "        The LinuxCamPAM service runs as root and reads"
    echo "        $IRE_ROOT_CONFIG,"
    echo "        which does not exist. The IR LEDs may stay off."

    user=${SUDO_USER:-$(id -un)}
    if [ "$user" != "root" ]; then
        user_home=$(getent passwd "$user" | cut -d: -f6) || user_home=""
        if [ -n "$user_home" ] && [ -f "$user_home/.config/linux-enable-ir-emitter.toml" ]; then
            user_config="$user_home/.config/linux-enable-ir-emitter.toml"
        fi
    fi

    if [ -t 0 ]; then
        if [ -n "$user_config" ]; then
            read -p "[Setup] Copy $user_config for root? [Y/n] " -n 1 -r
            echo
            if [[ ! $REPLY =~ ^[Nn]$ ]]; then
                if copy_ir_emitter_config_for_root "$user" "$user_config"; then
                    echo "[Setup] Copied to $IRE_ROOT_CONFIG."
                    echo "====================================================================="
                    return 0
                fi
                echo "[Setup] Did not copy it."
                user_config=""
            fi
        fi
        read -p "[Setup] Would you like to configure the IR emitter as root now? [Y/n] " -n 1 -r
        echo
        if [[ ! $REPLY =~ ^[Nn]$ ]]; then
            sudo linux-enable-ir-emitter configure ||
                echo "[Setup] The IR emitter configuration did not finish."
            # Restore the terminal in case the TUI crashed
            stty sane || true
            echo "====================================================================="
            return 0
        fi
    fi

    echo "[Setup] To configure it later, run: sudo linux-enable-ir-emitter configure"
    if [ -n "$user_config" ]; then
        echo "        Or copy your own configuration:"
        echo "          sudo install -Dm600 $user_config $IRE_ROOT_CONFIG"
    fi
    echo "====================================================================="
}

FORCE_LOCK=false
for arg in "$@"; do
    if [ "$arg" == "--lock" ]; then
        FORCE_LOCK=true
    fi
done

# Handle Immutable Flag: Check if file is locked and temporarily unlock it
WAS_IMMUTABLE=false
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

echo "[Setup] detecting cameras..."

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
        
        if echo "$formats" | grep -qE "GREY|Y8|Y10|Y12|Y16"; then
            if [ -z "$IR_CAM" ]; then
                IR_CAM="$dev"
                echo "[Setup] Found IR Candidate: $dev"
            fi
        fi
        
        if echo "$formats" | grep -qE "MJPG|YUYV|H264"; then
            if [ -z "$RGB_CAM" ]; then
                RGB_CAM="$dev"
                echo "[Setup] Found RGB Candidate: $dev"
            fi
        fi
    fi
done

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
        elif [ -t 0 ]; then
            read -p "[Setup] Would you like to download and install it now? [y/N] " -n 1 -r
            echo
            if [[ $REPLY =~ ^[Yy]$ ]]; then
                echo "[Setup] Fetching install script..."
                # Never stage the installer at a fixed /tmp path: this runs as root,
                # and another local user could pre-create and rewrite that file.
                if [ -f "./scripts/install_ir_emitter.sh" ]; then
                    echo "[Setup] Using local script (./scripts/install_ir_emitter.sh) for installation."
                    bash "./scripts/install_ir_emitter.sh"
                elif [ -f "/usr/share/linuxcampam/install_ir_emitter.sh" ]; then
                    echo "[Setup] Using package script (/usr/share/linuxcampam/install_ir_emitter.sh) for installation."
                    bash "/usr/share/linuxcampam/install_ir_emitter.sh"
                else
                    echo "[Setup] Downloading script from GitHub..."
                    (
                        ire_dir=$(mktemp -d)
                        trap 'rm -rf -- "$ire_dir"' EXIT
                        curl -fsSL https://raw.githubusercontent.com/Vladush/LinuxCamPAM/master/scripts/install_ir_emitter.sh \
                            -o "$ire_dir/install_ir_emitter.sh"
                        bash "$ire_dir/install_ir_emitter.sh"
                    )
                fi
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
            else
                echo "[Setup] Skipping installation."
            fi
        else
            echo "[Setup] Running non-interactively (e.g. package install)."
            echo "[Setup] Please run 'sudo linuxcampam-setup-config' later if you wish to install it."
        fi
        echo "====================================================================="
        echo ""
    elif ir_emitter_needs_root_config; then
        offer_ir_emitter_root_config
    fi
fi

if [ ! -f "$CONFIG_FILE" ]; then
    echo "[Setup] Config file not found at $CONFIG_FILE."
    exit 0
fi

update_ini() {
    local section=$1
    local key=$2
    local value=$3
    local file=$4
    sudo sed -i "s|^$key = .*|$key = $value|" "$file"
}

if [ -n "$IR_CAM" ] && [ -n "$RGB_CAM" ]; then
    echo "[Setup] Mode: IR + RGB (Preferred)"
    update_ini "Hardware" "camera_path_ir" "$IR_CAM" "$CONFIG_FILE"
    update_ini "Hardware" "camera_path_rgb" "$RGB_CAM" "$CONFIG_FILE"
    # Keep min_brightness default (40)
elif [ -n "$IR_CAM" ]; then
    echo "[Setup] Mode: IR Only"
    update_ini "Hardware" "camera_path_ir" "$IR_CAM" "$CONFIG_FILE"
    update_ini "Hardware" "camera_path_rgb" "$IR_CAM" "$CONFIG_FILE"
elif [ -n "$RGB_CAM" ]; then
    echo "[Setup] Mode: RGB Only"
    update_ini "Hardware" "camera_path_ir" "$RGB_CAM" "$CONFIG_FILE"
    update_ini "Hardware" "camera_path_rgb" "$RGB_CAM" "$CONFIG_FILE"
else
    echo ""
    echo "=============================================="
    if [ ! -t 0 ] || [ "$DEBIAN_FRONTEND" = "noninteractive" ]; then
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

# Ensure [Performance] section exists or append it
if ! grep -q "\[Performance\]" "$CONFIG_FILE"; then
    echo "" | sudo tee -a "$CONFIG_FILE"
    echo "[Performance]" | sudo tee -a "$CONFIG_FILE"
    echo "model_keep_alive_sec = $KEEP_ALIVE" | sudo tee -a "$CONFIG_FILE"
else
    # Update existing
    update_ini "Performance" "model_keep_alive_sec" "$KEEP_ALIVE" "$CONFIG_FILE"
fi


echo "[Setup] Checking Init System (Systemd vs Non-Systemd)..."
if command -v systemctl &> /dev/null && [ -d /run/systemd/system ]; then
    echo "[Setup] Systemd detected. Using Journal Logging."
    LOG_FILE=""
else
    echo "[Setup] Non-Systemd environment detected. Using File Logging."
    LOG_FILE="/var/log/linuxcampam.log"
fi

# Ensure [General] section exists
if ! grep -q "\[General\]" "$CONFIG_FILE"; then
    echo "" | sudo tee -a "$CONFIG_FILE"
    echo "[General]" | sudo tee -a "$CONFIG_FILE"
    echo "log_level = info" | sudo tee -a "$CONFIG_FILE"
    if [ -n "$LOG_FILE" ]; then
        echo "log_file = $LOG_FILE" | sudo tee -a "$CONFIG_FILE"
    fi
else
    # Only set log_file if it's missing (respect existing user config)
    if [ -n "$LOG_FILE" ]; then
        if ! grep -q "log_file" "$CONFIG_FILE"; then
            echo "log_file = $LOG_FILE" | sudo tee -a "$CONFIG_FILE"
        fi
    fi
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
elif [ -t 0 ] && [ "$DEBIAN_FRONTEND" != "noninteractive" ]; then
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
else
    # Non-interactive mode (e.g., automated apt upgrade)
    if [ "$WAS_IMMUTABLE" = true ] && command -v chattr &> /dev/null; then
        echo "[Setup] Restoring immutable lock on configuration file..."
        sudo chattr +i "$CONFIG_FILE" || true
    fi
fi
