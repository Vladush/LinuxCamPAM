#!/bin/bash
set -euo pipefail

test -f /.dockerenv || { echo "Refusing to modify PAM outside a disposable Docker container." >&2; exit 2; }
apt-get update
apt-get install -y --no-install-recommends /package.deb
test "$(dpkg-query -W -f='${Status}' linuxcampam)" = 'install ok installed'
# A screen locker reads the config as the user.
test "$(stat -c '%a' /etc/linuxcampam/config.ini)" = 644
test "$(stat -c '%a' /etc/linuxcampam/users)" = 700
grep -q 'pam_linuxcampam.so' /etc/pam.d/common-auth

# The setup of the fresh install saved its value, also without the sudo package.
grep -qE '^model_keep_alive_sec = (0|60)$' /etc/linuxcampam/config.ini

test -s /usr/share/linuxcampam/models/face_detection_yunet_2023mar.onnx
test -s /usr/share/linuxcampam/models/face_recognition_sface_2021dec.onnx
test -s /usr/share/linuxcampam/install_ir_emitter.sh
pam_so="$(find /lib /usr/lib -name pam_linuxcampam.so 2>/dev/null | head -n 1)"
test -n "$pam_so"
for binary in \
    /usr/bin/linuxcampam \
    /usr/bin/linuxcampamd \
    /usr/bin/check_opencl \
    "$pam_so"; do
    if ! links="$(ldd "$binary" 2>&1)"; then
        printf 'Unable to check shared libraries for %s:\n%s\n' "$binary" "$links" >&2
        exit 1
    fi
    if grep -Fq 'not found' <<< "$links"; then
        printf 'Missing shared libraries for %s:\n%s\n' "$binary" "$links" >&2
        exit 1
    fi
done
linuxcampam help >/dev/null
linuxcampam version
# The camera setup asks the daemon for its camera list only if it finds the name
# of the option in the file of the daemon. A build must not leave the name out.
grep -q -e '--list-cameras' /usr/bin/linuxcampamd
# The option prints one line for each camera and never starts the service. This
# container has no camera. Not inside `test`: `set -e` does not see a command
# that fails there.
cameras="$(timeout 20 linuxcampamd --list-cameras)"
test -z "$cameras"

# Exercise an administrator edit together with a changed vendor default.
printf '\n; local lifecycle edit\n' >> /etc/linuxcampam/config.ini
cp /etc/linuxcampam/config.ini /tmp/expected.ini
printf '{}\n' > /etc/linuxcampam/users/lifecycle.json
chmod 600 /etc/linuxcampam/users/lifecycle.json
# A face image, as save_fail_images writes it.
debug_image=/var/log/linuxcampam/failed_enroll_cam_lifecycle.jpg
mkdir -p /var/log/linuxcampam
printf 'face\n' > "$debug_image"
# The log file of a system without systemd.
printf 'log\n' > /var/log/linuxcampam.log
dpkg-deb -R /package.deb /tmp/upgrade
version=$(dpkg-query -W -f='${Version}' linuxcampam)
sed -i "s/^Version: .*/Version: $version+lifecycle1/" /tmp/upgrade/DEBIAN/control
printf '\n; changed vendor default\n' >> /tmp/upgrade/etc/linuxcampam/config.ini
dpkg-deb -Znone --build /tmp/upgrade /tmp/upgrade.deb
dpkg --force-confold --install /tmp/upgrade.deb
cmp /tmp/expected.ini /etc/linuxcampam/config.ini
test "$(dpkg-query -W -f='${Version}' linuxcampam)" = "$version+lifecycle1"
test "$(stat -c '%a' /etc/linuxcampam/users)" = 700
test "$(stat -c '%a' /etc/linuxcampam/users/lifecycle.json)" = 600
grep -q 'pam_linuxcampam.so' /etc/pam.d/common-auth
test "$(grep -c '^/etc/linuxcampam/config.ini$' /var/lib/dpkg/info/linuxcampam.conffiles)" -eq 1
if compgen -G '/etc/pam.d/common-*.bak' > /dev/null; then
    echo "A backup was left in /etc/pam.d." >&2
    exit 1
fi
test -s /var/backups/linuxcampam/common-auth

fail() {
    printf '%s\n' "$1" >&2
    exit 1
}

# The container has no systemd and no file system with the immutable flag, so
# systemctl, lsattr and chattr are stand-ins that record the calls.
mkdir -p /tmp/mock /run/systemd/system /etc/systemd/system
cat > /tmp/mock/systemctl <<'EOF'
#!/bin/sh
echo "$*" >> /tmp/systemctl.log
if [ "$1" = is-enabled ]; then test -e /tmp/unit-enabled; fi
EOF
cat > /tmp/mock/deb-systemd-invoke <<'EOF'
#!/bin/sh
echo "$*" >> /tmp/deb-systemd-invoke.log
EOF
cat > /tmp/mock/lsattr <<'EOF'
#!/bin/sh
if [ -e /tmp/immutable ]; then echo "----i--------- $1"; else echo "-------------- $1"; fi
EOF
cat > /tmp/mock/chattr <<'EOF'
#!/bin/sh
echo "$1" >> /tmp/chattr.log
if [ "$1" = +i ]; then : > /tmp/immutable; else rm -f /tmp/immutable; fi
EOF
chmod +x /tmp/mock/systemctl /tmp/mock/deb-systemd-invoke /tmp/mock/lsattr /tmp/mock/chattr
export PATH="/tmp/mock:$PATH"

install_again() {
    : > /tmp/systemctl.log
    : > /tmp/deb-systemd-invoke.log
    : > /tmp/chattr.log
    dpkg --force-confold --install /tmp/upgrade.deb > /tmp/upgrade.log 2>&1 || {
        cat /tmp/upgrade.log >&2
        exit 1
    }
}

# An unticked profile: not in the PAM files, but in the list of profiles that
# pam-auth-update has seen.
pam-auth-update --package --remove linuxcampam
grep -qx linuxcampam /var/lib/pam/seen || echo linuxcampam >> /var/lib/pam/seen
install_again
if grep -q 'pam_linuxcampam.so' /etc/pam.d/common-auth; then
    fail "The upgrade turned an unticked PAM profile on again."
fi
if grep -Eq '(^| )(enable|restart) ' /tmp/systemctl.log; then
    fail "The upgrade enabled or restarted the service."
fi
if grep -Eq '(^| )stop ' /tmp/systemctl.log /tmp/deb-systemd-invoke.log; then
    fail "The upgrade stopped the service, so try-restart would leave it stopped."
fi
grep -q 'try-restart linuxcampam.service' /tmp/systemctl.log
pam-auth-update --package --enable linuxcampam

# A config that this version refuses: the upgrade must go through and must
# say so. Without the warning, face login would stop without any message.
refusal_warning='WARNING: this version of LinuxCamPAM refuses /etc/linuxcampam/config.ini'
linuxcampamd --check-config /etc/linuxcampam/config.ini
printf '\n[Auth]\npolicy = no_such_policy\n' >> /etc/linuxcampam/config.ini
if linuxcampamd --check-config /etc/linuxcampam/config.ini; then
    echo "The daemon accepts a config with an unknown policy." >&2
    exit 1
fi
upgrade_log=$(dpkg --force-confold --install /tmp/upgrade.deb 2>&1) || {
    printf 'The upgrade failed with a refused config:\n%s\n' "$upgrade_log" >&2
    exit 1
}
if ! grep -Fq "$refusal_warning" <<< "$upgrade_log"; then
    printf 'No warning for a refused config:\n%s\n' "$upgrade_log" >&2
    exit 1
fi
# With the accepted config again, the upgrade prints no such warning.
cp /tmp/expected.ini /etc/linuxcampam/config.ini
upgrade_log=$(dpkg --force-confold --install /tmp/upgrade.deb 2>&1) || {
    printf 'The upgrade failed with the accepted config:\n%s\n' "$upgrade_log" >&2
    exit 1
}
if grep -Fq "$refusal_warning" <<< "$upgrade_log"; then
    printf 'Warning for an accepted config:\n%s\n' "$upgrade_log" >&2
    exit 1
fi

# A mode that keeps screen lockers out: accepted, but the upgrade must say so.
chmod 600 /etc/linuxcampam/config.ini
upgrade_log=$(dpkg --force-confold --install /tmp/upgrade.deb 2>&1) || {
    printf 'The upgrade failed with a config of mode 600:\n%s\n' "$upgrade_log" >&2
    exit 1
}
if ! grep -Fq 'Warning: /etc/linuxcampam/config.ini is not readable' <<< "$upgrade_log"; then
    printf 'No warning for a config of mode 600:\n%s\n' "$upgrade_log" >&2
    exit 1
fi
chmod 644 /etc/linuxcampam/config.ini

# An administrator's own unit ("systemctl edit --full") stays.
unit=$(dpkg -L linuxcampam | grep '/systemd/system/linuxcampam\.service$')
own=/etc/systemd/system/linuxcampam.service
{ cat "$unit"; echo '# local change'; } > "$own"
cp "$own" /tmp/own.service
install_again
cmp /tmp/own.service "$own"

# Units that LinuxCamPAM wrote are moved aside: an old static unit, one that
# starts /usr/local/bin, one with the mark of install.sh, a plain copy.
touch /tmp/unit-enabled
printf '%s\n' '[Unit]' 'Description=LinuxCamPAM Facial Authentication Service' \
    'After=network.target' '' '[Service]' \
    'ExecStartPre=-/usr/bin/env linux-enable-ir-emitter run' \
    'ExecStart=/usr/bin/env detect_opencl.sh /usr/bin/env linuxcampamd' \
    'Restart=always' 'User=root' 'Group=root' '' '[Install]' \
    'WantedBy=multi-user.target' > "$own"
install_again
test ! -e "$own"
grep -qx 'reenable linuxcampam.service' /tmp/systemctl.log
rm /tmp/unit-enabled
printf '[Service]\nExecStart=/usr/local/bin/detect_opencl.sh /usr/local/bin/linuxcampamd\n' > "$own"
install_again
test ! -e "$own"
{ echo '# Installed by LinuxCamPAM scripts/install.sh.'; cat /tmp/own.service; } > "$own"
install_again
test ! -e "$own"
cp "$unit" "$own"
install_again
test ! -e "$own"

# A locked config.ini: unlocked for dpkg, locked again afterwards.
unlocked_and_locked=$(printf '%s\n' -i +i)
touch /tmp/immutable
install_again
test "$(cat /tmp/chattr.log)" = "$unlocked_and_locked"
test -e /tmp/immutable

# A newer package whose preinst fails after it unlocked the file and moved a
# unit of LinuxCamPAM aside.
dpkg-deb -R /package.deb /tmp/broken
sed -i "s/^Version: .*/Version: $version+lifecycle2/" /tmp/broken/DEBIAN/control
sed -i 's/^exit 0$/exit 1/' /tmp/broken/DEBIAN/preinst
dpkg-deb -Znone --build /tmp/broken /tmp/broken.deb
cp "$unit" "$own"
touch /tmp/unit-enabled
: > /tmp/chattr.log
if dpkg --install /tmp/broken.deb; then
    fail "The package with a failing preinst was installed."
fi
test "$(cat /tmp/chattr.log)" = "$unlocked_and_locked"
test -e /tmp/immutable
# The unit is back, and no mark is left that would enable the service at the
# next upgrade.
cmp "$unit" "$own"
test ! -e /var/lib/linuxcampam/unit-moved
test ! -e /var/lib/linuxcampam/unit-backup
rm "$own" /tmp/unit-enabled

dpkg --remove linuxcampam
test ! -e /tmp/immutable
cmp /tmp/expected.ini /etc/linuxcampam/config.ini
test ! -e /usr/bin/linuxcampam
test ! -e /usr/share/linuxcampam/install_ir_emitter.sh
# Not `! grep ...`: `set -e` ignores the status of a command that is inverted
# with `!`, so such a line can never fail.
if grep -q 'pam_linuxcampam.so' /etc/pam.d/common-auth; then
    fail "The PAM module is still configured after the removal."
fi

# An install after a removal turns PAM and the service on and locks the file.
install_again
grep -q 'pam_linuxcampam.so' /etc/pam.d/common-auth
grep -qx 'enable linuxcampam.service' /tmp/systemctl.log
grep -qx 'restart linuxcampam.service' /tmp/systemctl.log
test -e /tmp/immutable

dpkg --remove linuxcampam
test ! -e /tmp/immutable
# Upgrade and removal keep the face images; the purge deletes them.
test -f "$debug_image"
purge_log=$(dpkg --purge linuxcampam 2>&1) || {
    printf 'The purge failed:\n%s\n' "$purge_log" >&2
    exit 1
}
test ! -e /etc/linuxcampam/config.ini
test ! -e /var/lib/linuxcampam
test ! -e /var/backups/linuxcampam
test ! -e /var/log/linuxcampam
test ! -e /var/log/linuxcampam.log
kept_notice='Face data of enrolled users is kept in /etc/linuxcampam/users.'
if ! grep -Fq "$kept_notice" <<< "$purge_log"; then
    printf 'The purge does not name the kept face data:\n%s\n' "$purge_log" >&2
    exit 1
fi
test -s /etc/pam.d/common-auth
if grep -q 'pam_linuxcampam.so' /etc/pam.d/common-auth; then
    fail "The PAM module is still configured after the purge."
fi
# User-created biometric records remain private after package removal.
test "$(stat -c '%a' /etc/linuxcampam/users)" = 700
test "$(stat -c '%a' /etc/linuxcampam/users/lifecycle.json)" = 600
echo "Install, upgrades, aborted upgrade, removal, reinstall, and purge passed."
