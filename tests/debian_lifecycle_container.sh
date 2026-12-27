#!/bin/bash
set -euo pipefail

test -f /.dockerenv || { echo "Refusing to modify PAM outside a disposable Docker container." >&2; exit 2; }
apt-get update
apt-get install -y --no-install-recommends /package.deb
test "$(dpkg-query -W -f='${Status}' linuxcampam)" = 'install ok installed'
test "$(stat -c '%a' /etc/linuxcampam/users)" = 700
grep -q 'pam_linuxcampam.so' /etc/pam.d/common-auth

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

# Exercise an administrator edit together with a changed vendor default.
printf '\n; local lifecycle edit\n' >> /etc/linuxcampam/config.ini
cp /etc/linuxcampam/config.ini /tmp/expected.ini
printf '{}\n' > /etc/linuxcampam/users/lifecycle.json
chmod 600 /etc/linuxcampam/users/lifecycle.json
dpkg-deb -R /package.deb /tmp/upgrade
version=$(dpkg-query -W -f='${Version}' linuxcampam)
sed -i "s/^Version: .*/Version: $version+lifecycle1/" /tmp/upgrade/DEBIAN/control
printf '\n; changed vendor default\n' >> /tmp/upgrade/etc/linuxcampam/config.ini
dpkg-deb --build /tmp/upgrade /tmp/upgrade.deb
dpkg --force-confold --install /tmp/upgrade.deb
cmp /tmp/expected.ini /etc/linuxcampam/config.ini
test "$(dpkg-query -W -f='${Version}' linuxcampam)" = "$version+lifecycle1"
test "$(stat -c '%a' /etc/linuxcampam/users)" = 700
test "$(stat -c '%a' /etc/linuxcampam/users/lifecycle.json)" = 600
grep -q 'pam_linuxcampam.so' /etc/pam.d/common-auth
test "$(grep -c '^/etc/linuxcampam/config.ini$' /var/lib/dpkg/info/linuxcampam.conffiles)" -eq 1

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

dpkg --remove linuxcampam
cmp /tmp/expected.ini /etc/linuxcampam/config.ini
test ! -e /usr/bin/linuxcampam
test ! -e /usr/share/linuxcampam/install_ir_emitter.sh
! grep -q 'pam_linuxcampam.so' /etc/pam.d/common-auth
dpkg --purge linuxcampam
test ! -e /etc/linuxcampam/config.ini
! grep -q 'pam_linuxcampam.so' /etc/pam.d/common-auth
# User-created biometric records remain private after package removal.
test "$(stat -c '%a' /etc/linuxcampam/users)" = 700
test "$(stat -c '%a' /etc/linuxcampam/users/lifecycle.json)" = 600
echo "Install, edited-config upgrade, remove, and purge passed."
