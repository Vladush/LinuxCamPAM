#!/bin/bash
set -e

# Build
echo "Building..."
mkdir -p build
cd build
cmake ..
make -j$(nproc)

# Install Binaries
echo "Installing Binaries..."
BINDIR="/usr/local/bin"
if command -v dpkg >/dev/null 2>&1 && dpkg -S /usr/bin/linuxcampamd >/dev/null 2>&1; then
    BINDIR="/usr/bin"
fi
# Stop service to release lock
if command -v systemctl &> /dev/null && [ -d /run/systemd/system ]; then
    sudo systemctl stop linuxcampam || true
fi
sudo cp --remove-destination linuxcampamd "$BINDIR"/
sudo cp --remove-destination linuxcampam "$BINDIR"/
sudo cp --remove-destination ../scripts/detect_opencl.sh "$BINDIR"/
sudo chmod +x "$BINDIR"/detect_opencl.sh

# Install PAM Module

# Detect Multiarch path (e.g., x86_64-linux-gnu, i386-linux-gnu, aarch64-linux-gnu)
if command -v dpkg-architecture &> /dev/null; then
    LIB_ARCH=$(dpkg-architecture -qDEB_HOST_MULTIARCH)
else
    LIB_ARCH=$(uname -m)-linux-gnu
fi

echo "Detected Architecture Path: $LIB_ARCH"
sudo cp --remove-destination pam_linuxcampam.so /lib/$LIB_ARCH/security/pam_linuxcampam.so

# Config & Models
echo "Setting up Config & Models..."
# Explicit modes: a screen locker reads the config as the user, whatever the
# umask of this shell is.
sudo install -d -m 0755 /etc/linuxcampam
sudo mkdir -p /etc/linuxcampam/users
sudo chmod 700 /etc/linuxcampam/users
sudo mkdir -p /usr/share/linuxcampam/models
sudo mkdir -p /var/log/linuxcampam

if [ -f /etc/linuxcampam/config.ini ]; then
    echo "Existing config found. Installing new defaults to config.ini.new to preserve local settings..."
    sudo cp ../config/config.ini /etc/linuxcampam/config.ini.new
    RUN_SETUP=false
else
    sudo install -m 0644 ../config/config.ini /etc/linuxcampam/config.ini
    RUN_SETUP=true
fi

# Run Smart Config Setup only for fresh installs
if [ "$RUN_SETUP" = true ]; then
    echo "Detecting cameras and updating config..."
    # A machine without a camera or without v4l2-ctl still gets the rest.
    sudo ../scripts/setup_config.sh "$@" ||
        echo "WARNING: camera setup failed. Run 'sudo ./scripts/setup_config.sh' after the installation." >&2
else
    echo "Skipping automatic camera detection to preserve your existing configuration."
fi

# Download verified models using the pinned, checksummed helper.
MODEL_DIR="/usr/share/linuxcampam/models"
sudo mkdir -p "$MODEL_DIR"
sudo env MODEL_DIR="$MODEL_DIR" ../scripts/download_models.sh

# Service
echo "Installing Service..."
if [ -d /run/systemd/system ]; then
    # The first line tells the Debian package that it may move this unit aside.
    {
        echo "# Installed by LinuxCamPAM scripts/install.sh. The Debian package moves a unit with this line aside."
        sed "s|@CMAKE_INSTALL_FULL_BINDIR@|$BINDIR|g" ../scripts/linuxcampam.service.in
    } | sudo tee /etc/systemd/system/linuxcampam.service >/dev/null
    sudo systemctl daemon-reload
    # sudo systemctl enable --now linuxcampam.service
fi

# PAM comes last: when a step above fails, the logins stay as they were.
# Install PAM Profile (Safe Method)
echo "Installing PAM Profile..."
sudo mkdir -p /usr/share/pam-configs
sudo cp ../config/linuxcampam_pam_profile /usr/share/pam-configs/linuxcampam

# Update PAM (Automatic Backup & Activate)
echo "Backing up & Updating PAM..."
TIMESTAMP=$(date +%Y%m%d_%H%M%S)
for file in common-auth common-account common-password common-session; do
    if [ -f "/etc/pam.d/$file" ]; then
        sudo cp "/etc/pam.d/$file" "/etc/pam.d/$file.$TIMESTAMP.bak"
    fi
done

# Non-interactive update via profile
sudo pam-auth-update --package --enable linuxcampam

if [ -d /run/systemd/system ]; then
    echo "Done! Run 'sudo systemctl start linuxcampam' to start."
else
    echo "Non-systemd init detected. Please install init script manually."
    echo "Service binary installed to $BINDIR/linuxcampamd"
fi
