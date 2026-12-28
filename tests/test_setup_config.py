#!/usr/bin/env python3
"""Exercise the actual setup script with temporary config and mocked privileged commands."""
import os
from pathlib import Path
import pty
import re
import shutil
import subprocess
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[1]


class ShippedConfigTest(unittest.TestCase):
    def test_face_images_are_not_saved_by_default(self):
        text = (REPO / "config" / "config.ini").read_text(encoding="utf-8")
        active = [line for line in text.splitlines()
                  if line.strip().startswith(("save_fail_images",
                                              "save_success_images"))]
        self.assertEqual(active, [])


class SetupConfigTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="linuxcampam-setup-")
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.config = self.root / "config.ini"
        self.log = self.root / "attributes.log"
        self.config.write_text("[Security]\nkde_lockscreen=auto\n")
        script = (REPO / "scripts/setup_config.sh").read_text()
        script = script.replace('CONFIG_FILE="/etc/linuxcampam/config.ini"', f'CONFIG_FILE="{self.config}"')
        self.script = self.root / "setup.sh"
        self.script.write_text(script)
        self.bin = self.root / "bin"
        self.bin.mkdir()
        self.mock("id", 'echo 0')
        self.mock("linuxcampam", 'exit 0')
        self.mock("lsattr", 'echo "----i--------- $1"')
        self.mock("chattr", 'echo "$1" >> "$TEST_ATTRIBUTE_LOG"; test "$1" != +i || test "${TEST_FAIL:-}" != restore')
        for command in ["cp", "mktemp", "chmod", "mv"]:
            self.mock(command, f'test "${{TEST_FAIL:-}}" != {command} || exit 1\nexec /usr/bin/{command} "$@"')
        self.mock("chown", 'test "${TEST_FAIL:-}" != chown')
        self.env = {**os.environ, "PATH": f"{self.bin}:/usr/bin:/bin", "TEST_ATTRIBUTE_LOG": str(self.log)}

    def mock(self, name, body):
        file = self.bin / name
        file.write_text("#!/bin/bash\n" + body + "\n")
        file.chmod(0o755)

    def run_setup(self, failure=""):
        return subprocess.run(["bash", str(self.script), "--configure-kde", "legacy"],
                              env={**self.env, "TEST_FAIL": failure}, capture_output=True, text=True)

    def test_success_preserves_sections_permissions_and_immutable_flag(self):
        self.config.write_text(" [Security] ; settings\nkde_lockscreen=auto\n [Other]\nkde_lockscreen=single_enter\n")
        self.config.chmod(0o640)
        result = self.run_setup()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("kde_lockscreen = legacy", self.config.read_text())
        self.assertIn("kde_lockscreen=single_enter", self.config.read_text())
        self.assertEqual(self.config.stat().st_mode & 0o777, 0o640)
        self.assertEqual(self.log.read_text().splitlines(), ["-i", "+i"])
        self.assertEqual(len(list(self.root.glob("*.bak"))), 1)
        self.assertEqual(list(self.root.glob(".config.ini.*")), [])

    def test_names_in_another_case_are_replaced_not_added(self):
        # A second [Security] kde_lockscreen would be a duplicate, and the daemon would not start.
        self.config.write_text("[security]\nKDE_Lockscreen=auto\n")
        result = self.run_setup()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.config.read_text(), "[security]\nkde_lockscreen = legacy\n")

    def test_each_failure_restores_immutable_flag_and_removes_temporary_file(self):
        original = self.config.read_text()
        for operation in ["mktemp", "cp", "chmod", "chown", "mv"]:
            with self.subTest(operation=operation):
                self.log.unlink(missing_ok=True)
                result = self.run_setup(operation)
                self.assertNotEqual(result.returncode, 0)
                self.assertEqual(self.log.read_text().splitlines(), ["-i", "+i"])
                self.assertEqual(self.config.read_text(), original)
                self.assertEqual(list(self.root.glob(".config.ini.*")), [])

    def test_signal_restores_immutable_flag(self):
        self.mock("cp", 'kill -TERM "$PPID"; exit 143')
        result = self.run_setup()
        self.assertEqual(result.returncode, 143)
        self.assertEqual(self.log.read_text().splitlines(), ["-i", "+i"])
        self.assertEqual(list(self.root.glob(".config.ini.*")), [])

    def test_restore_failure_is_reported(self):
        result = self.run_setup("restore")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("Cannot restore immutable flag", result.stderr)

    def test_unlocked_config_stays_unlocked(self):
        self.mock("lsattr", 'echo "-------------- $1"')
        self.assertEqual(self.run_setup().returncode, 0)
        self.assertFalse(self.log.exists())


class IrEmitterSetupTest(unittest.TestCase):
    """Runs the camera setup with an IR camera, no emitter tool, and a user at the terminal."""

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="linuxcampam-setup-")
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name).resolve()
        self.config = self.root / "config.ini"
        self.config.write_text("[Hardware]\ncamera_path_ir = old\ncamera_path_rgb = old\n"
                               "[Performance]\nmodel_keep_alive_sec = 0\n[General]\nlog_file =\n")
        for name in ["video0", "video2"]:
            (self.root / name).touch()
        self.packaged = self.root / "share" / "install_ir_emitter.sh"
        self.installer_log = self.root / "installer.log"
        self.network_log = self.root / "network.log"
        script = (REPO / "scripts/setup_config.sh").read_text()
        for old, new in [('CONFIG_FILE="/etc/linuxcampam/config.ini"', f'CONFIG_FILE="{self.config}"'),
                         ("in /dev/video*;", f"in {self.root}/video*;"),
                         ("/usr/share/linuxcampam/install_ir_emitter.sh", str(self.packaged))]:
            self.assertIn(old, script)
            script = script.replace(old, new)
        self.script = self.root / "setup.sh"
        self.script.write_text(script)
        # Only these commands exist, so the host's apt-get and emitter tool are hidden.
        self.bin = self.root / "bin"
        self.bin.mkdir()
        for tool in ["awk", "bash", "cat", "chmod", "cut", "grep", "mktemp", "readlink", "rm", "sed", "stat", "tee"]:
            (self.bin / tool).symlink_to(shutil.which(tool))
        self.mock("sudo", 'exec "$@"')
        # Nothing may be downloaded. A call is recorded.
        for tool in ["curl", "wget"]:
            self.mock(tool, f'echo "$@" >> "{self.network_log}"; exit 22')
        self.mock("v4l2-ctl", 'case "$2" in *video2) echo GREY ;; *) echo YUYV ;; esac')

    def mock(self, name, body):
        file = self.bin / name
        file.unlink(missing_ok=True)  # never write through a link to a host tool
        file.write_text("#!/bin/bash\n" + body + "\n")
        file.chmod(0o755)

    def installer(self, path, name):
        """Writes an installer that only records that it ran."""
        path.parent.mkdir(parents=True, exist_ok=True)
        path.parent.chmod(0o755)
        path.write_text(f'echo {name} >> "{self.installer_log}"\n')
        path.chmod(0o644)

    def installers_run(self):
        return self.installer_log.read_text().split() if self.installer_log.exists() else []

    def shared_directory(self):
        """A working directory with what another user could have put there."""
        shared = self.root / "shared"
        self.installer(shared / "scripts" / "install_ir_emitter.sh", "planted")
        return shared

    def report_owner(self, path, uid):
        """Makes stat report another owner for one path. The tests cannot chown."""
        real = shutil.which("stat")
        self.mock("stat", f'if [ "$2" = "%u %a" ] && [ "${{!#}}" = "{path}" ]; then echo "{uid} 755"; '
                          f'else exec {real} "$@"; fi')

    def run_setup(self, answer, **kwargs):
        master, slave = pty.openpty()
        self.addCleanup(os.close, master)
        self.addCleanup(os.close, slave)
        os.write(master, answer)
        return self.run_script(slave, **kwargs)

    def run_script(self, stdin, script=None, cwd=None):
        return subprocess.run([str(self.bin / "bash"), str(script or self.script)], stdin=stdin,
                              cwd=cwd or self.root,
                              env={"PATH": str(self.bin), "DEBIAN_FRONTEND": "noninteractive"},  # no lock prompt
                              capture_output=True, text=True, timeout=20)

    def assert_cameras_saved(self):
        self.assertIn(f"camera_path_ir = {self.root}/video2", self.config.read_text())
        self.assertIn(f"camera_path_rgb = {self.root}/video0", self.config.read_text())

    def install_and_skip_configuration(self, **kwargs):
        """Answers "y" to the installation and "n" to the configuration."""
        self.mock("apt-get", "exit 1")
        result = self.run_setup(b"yn\n", **kwargs)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertFalse(self.network_log.exists(), "the setup must not download anything")
        self.assert_cameras_saved()
        return result

    def assert_refused(self):
        result = self.install_and_skip_configuration()
        self.assertEqual(self.installers_run(), [])
        self.assertIn("Not running", result.stderr)
        self.assertIn("Nothing was installed", result.stdout)

    def test_installer_in_the_current_directory_is_not_run(self):
        result = self.install_and_skip_configuration(cwd=self.shared_directory())
        self.assertEqual(self.installers_run(), [])
        self.assertIn("Nothing was installed", result.stdout)
        self.assertNotIn("installed successfully", result.stdout)

    def test_packaged_installer_is_run(self):
        self.installer(self.packaged, "packaged")
        self.install_and_skip_configuration(cwd=self.shared_directory())
        self.assertEqual(self.installers_run(), ["packaged"])

    def test_installer_next_to_the_resolved_script_is_run(self):
        shared = self.shared_directory()
        link = shared / "linuxcampam-setup-config"
        link.symlink_to(self.script)
        self.installer(shared / "install_ir_emitter.sh", "next-to-link")
        self.installer(self.root / "install_ir_emitter.sh", "checkout")
        self.installer(self.packaged, "packaged")
        self.install_and_skip_configuration(script=link, cwd=shared)
        self.assertEqual(self.installers_run(), ["checkout"])

    def test_world_writable_installer_is_not_run(self):
        self.installer(self.packaged, "packaged")
        self.packaged.chmod(0o646)
        self.assert_refused()

    def test_installer_in_a_world_writable_directory_is_not_run(self):
        self.installer(self.packaged, "packaged")
        self.packaged.parent.chmod(0o1777)  # like /tmp
        self.assert_refused()

    def test_linked_installer_is_not_run(self):
        target = self.root / "elsewhere" / "real.sh"
        self.installer(target, "linked")
        self.packaged.parent.mkdir()
        self.packaged.parent.chmod(0o755)
        self.packaged.symlink_to(target)
        self.assert_refused()

    def test_installer_or_directory_of_another_user_is_not_run(self):
        self.installer(self.packaged, "packaged")
        for path in [self.packaged, self.packaged.parent]:
            with self.subTest(path=path.name):
                self.report_owner(path, os.getuid() + 1)
                self.assert_refused()

    def test_root_owned_installer_is_run_by_a_users_script(self):
        self.installer(self.packaged, "packaged")
        # The setup script belongs to a user who is not root and not the one who runs the test,
        # and the package files belong to root. This also holds when the test itself runs as root.
        real, uid = shutil.which("stat"), os.getuid() + 1
        self.mock("stat", f'if [ "$2" = "%u" ]; then echo {uid}; exit; fi\n'
                          f'case "${{!#}}" in "{self.packaged}") echo "0 644"; exit ;; '
                          f'"{self.packaged.parent}") echo "0 755"; exit ;; esac\n'
                          f'exec {real} "$@"')
        self.install_and_skip_configuration()
        self.assertEqual(self.installers_run(), ["packaged"])

    def test_without_apt_points_to_the_package_and_finishes(self):
        result = self.run_setup(b"y\n")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertNotIn("for installation", result.stdout)
        self.assertNotIn("install_ir_emitter.sh", result.stdout)
        self.assertIn("AUR", result.stdout)
        self.assertIn("ir_emitter_path", result.stdout)
        self.assert_cameras_saved()

    def test_without_apt_and_without_a_terminal_finishes(self):
        result = self.run_script(subprocess.DEVNULL)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("AUR", result.stdout)
        self.assertIn("[Paths]", result.stdout)
        self.assert_cameras_saved()

    def test_sections_in_another_case_are_not_added_again(self):
        self.config.write_text("[hardware]\ncamera_path_ir = old\ncamera_path_rgb = old\n"
                               "[performance]\nmodel_keep_alive_sec = 0\n[general]\nlog_file =\n")
        result = self.run_script(subprocess.DEVNULL)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertNotIn("[Performance]", self.config.read_text())
        self.assertNotIn("[General]", self.config.read_text())
        self.assert_cameras_saved()

    def test_non_interactive_flag_asks_nothing_at_a_terminal(self):
        """The package script passes the flag. A question during an install cannot be answered."""
        self.mock("apt-get", "exit 1")
        master, slave = pty.openpty()
        self.addCleanup(os.close, master)
        self.addCleanup(os.close, slave)
        # A terminal with no answer on it, and no DEBIAN_FRONTEND that would hide the lock
        # question: without the flag the script waits here until the timeout ends the test.
        result = subprocess.run([str(self.bin / "bash"), str(self.script), "--non-interactive"],
                                stdin=slave, cwd=self.root, env={"PATH": str(self.bin)},
                                capture_output=True, text=True, timeout=20)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("Running non-interactively", result.stdout)
        self.assertNotIn("Would you like", result.stdout + result.stderr)
        self.assertNotIn("Configuration LOCKED", result.stdout)
        self.assert_cameras_saved()

    def test_config_becomes_readable_for_screen_lockers(self):
        self.config.chmod(0o600)
        result = self.run_script(subprocess.DEVNULL)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(self.config.stat().st_mode & 0o777, 0o644)
        self.assertIn("had mode 600", result.stdout)

    def test_with_apt_still_offers_the_installer(self):
        self.mock("apt-get", "exit 1")
        result = self.run_setup(b"n\n")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("Skipping installation", result.stdout)
        self.assertNotIn("AUR", result.stdout)
        self.assert_cameras_saved()


class IrEmitterInstallerTest(unittest.TestCase):
    """Runs install_ir_emitter.sh with mock tools. Nothing is downloaded, built or installed."""

    COMMIT = "0123456789abcdef0123456789abcdef01234567"

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="linuxcampam-installer-")
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name).resolve()
        script = (REPO / "scripts/install_ir_emitter.sh").read_text()
        root_check = 'if [ "$EUID" -ne 0 ]; then'
        self.assertIn(root_check, script)
        self.script = self.root / "install.sh"
        self.script.write_text(script.replace(root_check, "if false; then"))  # the tests also run without root
        self.build_log = self.root / "cargo.cwd"
        self.parent = self.root / "parent"
        self.parent.mkdir()
        # Only these commands exist, so nothing of the host is fetched, built or installed.
        self.bin = self.root / "bin"
        self.bin.mkdir()
        for tool in ["bash", "chmod", "mkdir", "mktemp", "readlink", "rm", "stat"]:
            (self.bin / tool).symlink_to(shutil.which(tool))
        for tool in ["apt-get", "install", "meson", "ninja"]:
            self.mock(tool, "exit 0")
        # A checkout of a Rust version: cargo is the tool that reads settings from parent directories.
        self.mock("git", 'case "$1" in\n'
                         'init) mkdir -p "$3" && : > "$3/Cargo.toml" ;;\n'
                         f'-C) if [ "$3" = rev-parse ]; then echo {self.COMMIT}; fi ;;\n'
                         'esac')
        self.mock("cargo", f'pwd > "{self.build_log}"')

    def mock(self, name, body):
        file = self.bin / name
        file.unlink(missing_ok=True)  # never write through a link to a host tool
        file.write_text("#!/bin/bash\n" + body + "\n")
        file.chmod(0o755)

    def run_installer(self, parent=None):
        env = {"PATH": str(self.bin)}
        if parent is not None:
            env["LINUXCAMPAM_BUILD_PARENT"] = str(parent)
        return subprocess.run([str(self.bin / "bash"), str(self.script), self.COMMIT], cwd=self.root, env=env,
                              capture_output=True, text=True, timeout=20)

    def assert_refused(self, result):
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("can be written by another user", result.stderr)
        self.assertFalse(self.build_log.exists(), "nothing may be built there")

    # The tests cannot chown, so stat reports the owner, the group and the mode. With the
    # real values a test that does not run as root would be refused for its owner alone.

    def test_build_directory_that_others_can_write_is_refused(self):
        self.mock("stat", 'echo "0 0 777"')
        self.assert_refused(self.run_installer(self.parent))

    def test_build_directory_of_another_user_or_group_is_refused(self):
        for owner_group_mode in ["1000 0 755", "0 1000 775"]:
            with self.subTest(stat=owner_group_mode):
                self.mock("stat", f'echo "{owner_group_mode}"')
                self.assert_refused(self.run_installer(self.parent))

    def test_build_directory_below_a_shared_directory_is_refused(self):
        # As below /tmp: the directory itself is private, the one above it is not.
        shared = self.root / "shared"
        shared.mkdir()
        private = shared / "private"
        private.mkdir(mode=0o700)
        self.mock("stat", f'if [ "${{!#}}" = "{private}" ]; then echo "0 0 700"; else echo "0 0 1777"; fi')
        self.assert_refused(self.run_installer(private))

    def test_build_directory_behind_a_link_is_used_by_its_real_path(self):
        self.mock("stat", 'echo "0 0 755"')
        link = self.root / "link"
        link.symlink_to(self.parent)
        result = self.run_installer(link)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(Path(self.build_log.read_text().strip()).parent.parent, self.parent)

    def test_build_runs_inside_a_directory_that_only_root_can_write(self):
        self.mock("stat", 'echo "0 0 755"')  # the tests cannot chown
        result = self.run_installer(self.parent)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        build = Path(self.build_log.read_text().strip())
        self.assertEqual(build.name, "src")
        self.assertEqual(build.parent.parent, self.parent)
        self.assertEqual(list(self.parent.iterdir()), [], "the build directory is removed at the end")

    def test_default_build_directory_is_below_the_home_of_root(self):
        result = self.run_installer()
        if os.geteuid() == 0:
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertTrue(self.build_log.read_text().startswith("/root/linuxcampam-ir-emitter."))
        else:
            # Only root can create it, and no other place is tried.
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("/root", result.stderr)
            self.assertFalse(self.build_log.exists())


class CameraConfigTest(unittest.TestCase):
    """Runs the camera setup on a copy of the shipped config.ini. Each camera is a
    file that holds its pixel formats."""

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="linuxcampam-setup-")
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name).resolve()
        self.config = self.root / "config.ini"
        self.shipped = (REPO / "config/config.ini").read_text()
        self.config.write_text(self.shipped)
        self.log = self.root / "attributes.log"
        script = (REPO / "scripts/setup_config.sh").read_text()
        for old, new in [('CONFIG_FILE="/etc/linuxcampam/config.ini"', f'CONFIG_FILE="{self.config}"'),
                         ("in /dev/video*;", f"in {self.root}/video*;"),
                         ("/dev/video[0-9]", f"{self.root}/video[0-9]"),
                         ("/dev/v4l/by-", f"{self.root}/by-")]:
            self.assertIn(old, script)
            script = script.replace(old, new)
        self.script = self.root / "setup.sh"
        self.script.write_text(script)
        self.bin = self.root / "bin"
        self.bin.mkdir()
        for tool in ["awk", "bash", "cat", "chmod", "cut", "grep", "rm", "sed", "stat", "tee"]:
            (self.bin / tool).symlink_to(shutil.which(tool))
        self.mock("sudo", 'exec "$@"')
        self.mock("v4l2-ctl", '[ -e "$2" ] || exit 1\ncat "$2"')
        self.camera("video0", "YUYV")
        self.camera("video2", "GREY")
        # The names that udev gives the two cameras.
        self.rgb = self.udev_name("by-path", "pci-0000:00:14.0-usb-0:5:1.0-video-index0", "video0")
        self.ir = self.udev_name("by-path", "pci-0000:00:14.0-usb-0:6:1.2-video-index0", "video2")

    def mock(self, name, body):
        file = self.bin / name
        file.unlink(missing_ok=True)  # never write through a link to a host tool
        file.write_text("#!/bin/bash\n" + body + "\n")
        file.chmod(0o755)

    def camera(self, name, formats):
        (self.root / name).write_text(formats + "\n")

    def udev_name(self, folder, name, target):
        (self.root / folder).mkdir(exist_ok=True)
        (self.root / folder / name).symlink_to(self.root / target)
        return self.device(f"{folder}/{name}")

    def daemon_lists(self, text):
        """A daemon that prints these lines for --list-cameras, as the real one prints what
        its search sees."""
        self.mock("linuxcampamd", 'if [ "$1" = --list-cameras ]; then cat <<LIST\n' + text + '\nLIST\n'
                                  'else exit 9; fi')

    def assert_no_camera_named(self, values):
        """No line names a camera for the daemon, so the daemon searches itself."""
        self.assertNotIn(("Hardware", "camera_path_ir"), values)
        self.assertNotIn(("Hardware", "camera_path_rgb"), values)

    def device(self, name):
        return str(self.root / name)

    def run_setup(self, stdin=subprocess.DEVNULL):
        return subprocess.run([str(self.bin / "bash"), str(self.script)], stdin=stdin, cwd=self.root,
                              env={"PATH": str(self.bin)}, capture_output=True, text=True, timeout=20)

    def at_terminal(self, answer=b""):
        master, slave = pty.openpty()
        self.addCleanup(os.close, master)
        self.addCleanup(os.close, slave)
        os.write(master, answer)
        return self.run_setup(slave)

    def succeed(self):
        result = self.run_setup()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        return result

    def active(self):
        """The active keys, by section. A duplicate key fails, as it does in the daemon."""
        values, section = {}, ""
        for line in self.config.read_text().splitlines():
            line = re.split("[;#]", line)[0].strip()
            if line.startswith("["):
                section = line[1:-1].strip()
            elif line:
                key, value = [part.strip() for part in line.split("=", 1)]
                self.assertNotIn((section, key), values)
                values[(section, key)] = value.strip('"')
        return values

    def with_hardware(self, line):
        self.assertIn("[Hardware]\n", self.shipped)
        self.config.write_text(self.shipped.replace("[Hardware]\n", "[Hardware]\n" + line + "\n"))

    def locked(self):
        self.mock("lsattr", 'echo "----i--------- $1"')
        self.mock("chattr", f'echo "$1" >> "{self.log}"')

    def attribute_changes(self):
        return self.log.read_text().split()

    def test_shipped_config_gets_preferred_cameras_and_keep_alive(self):
        """A line that names a camera ends the search of the daemon, and with it the
        checks of the cameras. So the setup saves the cameras as preferences for that
        search, and names none."""
        result = self.succeed()
        values = self.active()
        self.assert_no_camera_named(values)
        self.assertEqual(values["Hardware", "preferred_camera_ir"], self.ir)
        self.assertEqual(values["Hardware", "preferred_camera_rgb"], self.rgb)
        self.assertIn("Mode: IR + RGB", result.stdout)
        self.assertIn("has the preferred cameras", result.stdout)
        self.assertIn("Config updated", result.stdout)
        self.assertIn(values["Performance", "model_keep_alive_sec"], ["0", "60"])
        written = iter(self.config.read_text().splitlines())
        self.assertTrue(all(line in written for line in self.shipped.splitlines()),
                        "every shipped line stays, in its order")

    def test_a_later_run_keeps_the_preferred_camera(self):
        """Also when the name does not fit the camera that is found now: the daemon then
        searches as if there were no preference, and the administrator decides."""
        self.succeed()
        # The camera is now at another port.
        Path(self.ir).unlink()
        self.udev_name("by-path", "pci-0000:00:14.0-usb-0:7:1.2-video-index0", "video2")
        result = self.succeed()
        self.assertEqual(self.active()["Hardware", "preferred_camera_ir"], self.ir)
        self.assertIn("Kept 'preferred_camera_ir", result.stdout)
        self.assertNotIn("Kept 'preferred_camera_rgb", result.stdout)

    def test_preferred_camera_of_the_file_is_kept(self):
        """The administrator may prefer another camera than the first one."""
        self.camera("video4", "YUYV")
        external = self.udev_name("by-path", "pci-0000:00:14.0-usb-0:9:1.0-video-index0", "video4")
        self.with_hardware(f"preferred_camera_rgb = {external}")
        result = self.succeed()
        values = self.active()
        self.assertEqual(values["Hardware", "preferred_camera_rgb"], external)
        self.assertEqual(values["Hardware", "preferred_camera_ir"], self.ir)
        self.assertIn("Kept 'preferred_camera_rgb", result.stdout)

    def test_by_path_name_is_taken_before_a_by_id_name(self):
        """The two sensors of one camera module share a by-id name, and the link can point
        to the other sensor after the next start. A by-path name has the interface."""
        self.udev_name("by-id", "usb-Maker_Module-video-index0", "video2")
        self.succeed()
        self.assertEqual(self.active()["Hardware", "preferred_camera_ir"], self.ir)

    def test_cameras_are_classified_as_the_daemon_classifies_them(self):
        """The script's own look at the pixel formats says the opposite here. With two
        opinions the setup would save a preferred camera that the daemon does not use."""
        self.camera("video0", "GREY\nNV12")  # for the script alone: a colour camera
        self.camera("video2", "Y10B")        # for the script alone: an IR camera
        # A line of another form is not used.
        self.daemon_lists(f"ir /etc/passwd\nir {self.device('video0')}\ngeneric {self.device('video2')}")
        result = self.succeed()
        values = self.active()
        self.assert_no_camera_named(values)
        # self.rgb is the udev name of video0, and self.ir that of video2.
        self.assertEqual(values["Hardware", "preferred_camera_ir"], self.rgb)
        self.assertEqual(values["Hardware", "preferred_camera_rgb"], self.ir)
        self.assertIn("Using the camera search of the daemon", result.stdout)
        # The script says what it thinks of the only IR camera of the daemon.
        self.assertIn("NOTE: " + self.device("video0") + " may also offer a colour format", result.stdout)

    def test_second_choice_of_the_daemon_is_not_put_into_a_line_that_names_a_camera(self):
        """The daemon does not check the kind of a camera that the file names. So neither an
        IR camera that may also offer colour, nor a camera without a known format, goes there."""
        self.camera("video0", "GREY\nNV12")
        self.with_hardware(f"camera_path_ir = {self.device('video9')}\ncamera_path_rgb = old")
        self.daemon_lists(f"ir {self.device('video0')}\ngeneric {self.device('video2')}")
        result = self.succeed()
        values = self.active()
        self.assertEqual(values["Hardware", "camera_path_ir"], self.device("video9"))
        self.assertEqual(values["Hardware", "camera_path_rgb"], "old")
        self.assertIn("Kept the camera_path_ir line", result.stdout)
        self.assertIn("Kept the camera_path_rgb line", result.stdout)

    def test_first_choice_of_the_daemon_updates_a_line_that_names_a_camera(self):
        self.with_hardware("camera_path_ir = old\ncamera_path_rgb = old")
        self.daemon_lists(f"rgb {self.device('video0')}\nir {self.device('video2')}")
        self.succeed()
        values = self.active()
        self.assertEqual(values["Hardware", "camera_path_ir"], self.ir)
        self.assertEqual(values["Hardware", "camera_path_rgb"], self.rgb)

    def test_first_camera_of_a_type_in_the_list_of_the_daemon_is_taken(self):
        self.camera("video4", "YUYV")
        self.camera("video6", "GREY")
        self.daemon_lists("\n".join(f"{kind} {self.device(name)}" for kind, name in
                                    [("rgb", "video0"), ("ir", "video2"), ("rgb", "video4"), ("ir", "video6")]))
        self.succeed()
        values = self.active()
        self.assertEqual(values["Hardware", "preferred_camera_ir"], self.ir)
        self.assertEqual(values["Hardware", "preferred_camera_rgb"], self.rgb)

    def test_ir_camera_without_a_colour_format_is_taken_before_one_with(self):
        """The search of the daemon knows fewer colour formats than the script. Both
        cameras are IR cameras for it; the one with only grey formats is the safer choice."""
        self.camera("video0", "GREY\nNV12")
        self.daemon_lists(f"ir {self.device('video0')}\nir {self.device('video2')}")
        result = self.succeed()
        values = self.active()
        self.assertEqual(values["Hardware", "preferred_camera_ir"], self.ir)
        self.assertNotIn(("Hardware", "preferred_camera_rgb"), values)
        self.assertNotIn("NOTE:", result.stdout)

    def test_colour_camera_is_taken_before_one_without_a_known_format(self):
        """Such a camera is "generic" for the daemon. It may give no picture at all."""
        self.daemon_lists(f"generic {self.device('video2')}\nrgb {self.device('video0')}")
        self.succeed()
        values = self.active()
        self.assertEqual(values["Hardware", "preferred_camera_rgb"], self.rgb)
        self.assertNotIn(("Hardware", "preferred_camera_ir"), values)

    def test_camera_list_of_the_daemon_needs_no_v4l2_ctl(self):
        (self.bin / "v4l2-ctl").unlink()
        self.daemon_lists(f"rgb {self.device('video0')}\nir {self.device('video2')}")
        self.succeed()
        values = self.active()
        self.assertEqual(values["Hardware", "preferred_camera_ir"], self.ir)
        self.assertEqual(values["Hardware", "preferred_camera_rgb"], self.rgb)

    def test_daemon_that_finds_no_camera_is_believed(self):
        """Its empty list is the answer. The script does not look for cameras on its own."""
        self.daemon_lists("")
        result = self.succeed()
        values = self.active()
        self.assertNotIn(("Hardware", "preferred_camera_ir"), values)
        self.assertNotIn(("Hardware", "preferred_camera_rgb"), values)
        self.assertIn("No cameras detected", result.stdout)

    def test_daemon_that_cannot_list_cameras_is_not_started(self):
        """An older daemon takes an option that it does not know as a start of the service."""
        started = self.root / "daemon-started"
        self.mock("linuxcampamd", f': > "{started}"')
        result = self.succeed()
        self.assertFalse(started.exists())
        self.assertNotIn("Using the camera search of the daemon", result.stdout)
        self.assertEqual(self.active()["Hardware", "preferred_camera_ir"], self.ir)

    def test_daemon_whose_list_fails_is_not_used(self):
        self.mock("linuxcampamd", "# knows --list-cameras, but fails\nexit 3")
        result = self.succeed()
        self.assertNotIn("Using the camera search of the daemon", result.stdout)
        self.assertEqual(self.active()["Hardware", "preferred_camera_ir"], self.ir)

    def test_a_failed_write_of_a_preferred_camera_is_reported(self):
        self.mock("sed", f'[ "$1" != -i ] || exit 1\nexec {shutil.which("sed")} "$@"')
        result = self.run_setup()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("could not set preferred_camera_ir", result.stderr)
        self.assertNotIn("Config updated", result.stdout)

    def test_camera_without_a_udev_name_is_not_saved_as_preferred(self):
        """A number says nothing about the camera after the next start."""
        Path(self.ir).unlink()
        result = self.succeed()
        values = self.active()
        self.assertNotIn(("Hardware", "preferred_camera_ir"), values)
        self.assertEqual(values["Hardware", "preferred_camera_rgb"], self.rgb)
        self.assertIn("udev has no name for", result.stdout)

        Path(self.rgb).unlink()
        self.config.write_text(self.shipped)
        result = self.succeed()
        values = self.active()
        self.assert_no_camera_named(values)
        self.assertNotIn(("Hardware", "preferred_camera_ir"), values)
        self.assertNotIn(("Hardware", "preferred_camera_rgb"), values)
        self.assertIn("No camera is saved", result.stdout)

    def test_camera_lines_of_the_file_are_updated(self):
        self.with_hardware("camera_path_ir = old\ncamera_path_rgb = old")
        result = self.succeed()
        values = self.active()
        self.assertEqual(values["Hardware", "camera_path_ir"], self.ir)
        self.assertEqual(values["Hardware", "camera_path_rgb"], self.rgb)
        # The daemon does not search with these lines, so a preference would not be used.
        self.assertNotIn(("Hardware", "preferred_camera_ir"), values)
        self.assertNotIn(("Hardware", "preferred_camera_rgb"), values)
        self.assertNotIn("preferred cameras", result.stdout)
        # The camera is now at another port.
        Path(self.ir).unlink()
        moved = self.udev_name("by-path", "pci-0000:00:14.0-usb-0:7:1.2-video-index0", "video2")
        self.succeed()
        self.assertEqual(self.active()["Hardware", "camera_path_ir"], moved)

    def test_only_the_key_of_its_own_section_is_set(self):
        self.with_hardware("camera_path_ir = old\ncamera_path_rgb = old")
        self.config.write_text(self.config.read_text() + "\n[Camera.extra]\ncamera_path_ir = keep\n")
        self.succeed()
        values = self.active()
        self.assertEqual(values["Camera.extra", "camera_path_ir"], "keep")
        self.assertEqual(values["Hardware", "camera_path_ir"], self.ir)
        self.assertEqual(values["Hardware", "camera_path_rgb"], self.rgb)

    def test_udev_name_that_the_daemon_refuses_is_not_saved(self):
        self.with_hardware("camera_path_ir = old\ncamera_path_rgb = old")
        Path(self.rgb).unlink()
        self.udev_name("by-path", "platform-soc@0-video-index0", "video0")
        by_id = self.udev_name("by-id", "usb-Maker_Camera-video-index0", "video0")
        self.succeed()
        values = self.active()
        self.assertEqual(values["Hardware", "camera_path_ir"], self.ir)
        # The daemon does not accept "@" in a name.
        self.assertEqual(values["Hardware", "camera_path_rgb"], by_id)

    def test_line_with_a_number_follows_a_camera_without_a_udev_name(self):
        Path(self.ir).unlink()
        self.with_hardware("camera_path_ir = old\ncamera_path_rgb = old")
        self.succeed()
        values = self.active()
        self.assertEqual(values["Hardware", "camera_path_ir"], self.device("video2"))
        self.assertEqual(values["Hardware", "camera_path_rgb"], self.rgb)

    def test_udev_name_in_the_file_is_not_replaced_by_a_number(self):
        """A number can belong to another camera after the next start."""
        self.with_hardware(f"camera_path_ir = {self.ir}\ncamera_path_rgb = old")
        Path(self.ir).unlink()
        result = self.succeed()
        values = self.active()
        self.assertEqual(values["Hardware", "camera_path_ir"], self.ir)
        self.assertEqual(values["Hardware", "camera_path_rgb"], self.rgb)
        self.assertIn("Kept 'camera_path_ir", result.stdout)

    def test_by_id_name_in_the_file_is_kept(self):
        """It names the camera itself, here one that is not connected now. The setup does
        not put the IR camera that it finds in its place."""
        by_id = self.udev_name("by-id", "usb-Maker_IR-video-index0", "video9")
        self.with_hardware(f"camera_path_ir = {by_id}\ncamera_path_rgb = old")
        result = self.succeed()
        values = self.active()
        self.assertEqual(values["Hardware", "camera_path_ir"], by_id)
        self.assertEqual(values["Hardware", "camera_path_rgb"], self.rgb)
        self.assertIn("Kept 'camera_path_ir", result.stdout)

    def test_second_name_of_the_same_camera_is_kept(self):
        other = self.udev_name("by-path", "pci-0000:00:14.0-usbv2-0:6:1.2-video-index0", "video2")
        self.with_hardware(f"camera_path_ir = {other}")
        self.succeed()
        self.assertEqual(self.active()["Hardware", "camera_path_ir"], other)

    def test_empty_camera_line_is_not_filled(self):
        """For the daemon an empty line names no camera, so it searches itself."""
        (self.root / "video2").unlink()
        self.with_hardware("camera_path_ir =\ncamera_path_rgb =")
        result = self.succeed()
        values = self.active()
        self.assertEqual(values["Hardware", "camera_path_rgb"], "")
        self.assertEqual(values["Hardware", "camera_path_ir"], "")
        self.assertNotIn("WARNING: kept", result.stdout)
        # The camera that was found is a preference for that search.
        self.assertEqual(values["Hardware", "preferred_camera_rgb"], self.rgb)

    def test_file_with_a_camera_list_gets_no_preferred_camera(self):
        """With [Cameras] names the daemon does not search, so nothing would use it."""
        self.config.write_text(self.shipped + "\n[Cameras]\nnames = front\n\n[Camera.front]\npath = old\n")
        result = self.succeed()
        values = self.active()
        self.assertNotIn(("Hardware", "preferred_camera_ir"), values)
        self.assertNotIn(("Hardware", "preferred_camera_rgb"), values)
        self.assertNotIn("No camera is saved", result.stdout)
        self.assertNotIn("preferred cameras", result.stdout)

    def test_missing_or_spaced_sections_are_added_once(self):
        for text in ["[Hardware]\n", "[Hardware]\n[ Performance ]\nmodel_keep_alive_sec = 5\n"
                                     "[ General ]\nlog_level = debug\n"]:
            with self.subTest(text=text):
                self.config.write_text(text)
                self.succeed()
                self.succeed()
                values = self.active()
                self.assertIn(("Performance", "model_keep_alive_sec"), values)
                self.assertIn(("General", "log_level"), values)
                self.assertEqual(values["General", "log_file"], "/var/log/linuxcampam.log")

    def test_a_failed_write_is_reported(self):
        self.with_hardware("camera_path_ir = old")
        self.mock("sed", f'[ "$1" != -i ] || exit 1\nexec {shutil.which("sed")} "$@"')
        result = self.run_setup()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("could not set camera_path_ir", result.stderr)
        self.assertNotIn("Config updated", result.stdout)

    def test_saves_without_the_sudo_command(self):
        (self.bin / "sudo").unlink()
        self.with_hardware("camera_path_ir = old")
        self.succeed()
        values = self.active()
        self.assertEqual(values["Hardware", "camera_path_ir"], self.ir)
        self.assertIn(values["Performance", "model_keep_alive_sec"], ["0", "60"])

    def test_colour_camera_alone_is_only_a_preferred_camera(self):
        """The setup may run with the IR camera switched off, or not ready after the start.
        A line that names the colour camera alone would then accept a face without the IR
        camera. A preference does not: the daemon still searches and misses the IR camera."""
        (self.root / "video2").unlink()
        for formats in ["YUYV", "GREY\nYUYV", "GREY\nNV12"]:
            with self.subTest(formats=formats):
                self.config.write_text(self.shipped)
                self.camera("video0", formats)
                result = self.succeed()
                values = self.active()
                self.assert_no_camera_named(values)
                self.assertEqual(values["Hardware", "preferred_camera_rgb"], self.rgb)
                self.assertNotIn(("Hardware", "preferred_camera_ir"), values)
                self.assertIn("Mode: RGB Only", result.stdout)

    def test_ir_camera_alone_is_only_a_preferred_camera(self):
        (self.root / "video0").unlink()
        result = self.succeed()
        values = self.active()
        self.assert_no_camera_named(values)
        self.assertEqual(values["Hardware", "preferred_camera_ir"], self.ir)
        self.assertNotIn(("Hardware", "preferred_camera_rgb"), values)
        self.assertIn("Mode: IR Only", result.stdout)

    def test_line_of_the_camera_that_was_found_is_updated(self):
        (self.root / "video2").unlink()
        self.with_hardware("camera_path_rgb = old")
        self.succeed()
        values = self.active()
        self.assertEqual(values["Hardware", "camera_path_rgb"], self.rgb)
        self.assertNotIn(("Hardware", "camera_path_ir"), values)
        self.assertNotIn(("Hardware", "preferred_camera_rgb"), values)

    def test_line_of_a_camera_type_that_was_not_found_is_kept(self):
        """Also when it names the colour camera, as older versions of the setup wrote it:
        the setup cannot tell that from an IR camera whose number another camera has now."""
        (self.root / "video2").unlink()
        for name in ["video0", "video9"]:
            with self.subTest(camera=name):
                self.with_hardware(f"camera_path_ir = {self.device(name)}")
                result = self.succeed()
                values = self.active()
                self.assertEqual(values["Hardware", "camera_path_ir"], self.device(name))
                self.assertNotIn(("Hardware", "camera_path_rgb"), values)
                # One named camera is enough: the daemon does not search then.
                self.assertNotIn(("Hardware", "preferred_camera_rgb"), values)
                self.assertIn("WARNING: kept 'camera_path_ir", result.stdout)

    def test_rgb_line_is_kept_when_only_the_ir_camera_is_found(self):
        (self.root / "video0").unlink()
        self.with_hardware(f"camera_path_rgb = {self.device('video2')}")
        result = self.succeed()
        values = self.active()
        self.assertEqual(values["Hardware", "camera_path_rgb"], self.device("video2"))
        self.assertNotIn(("Hardware", "camera_path_ir"), values)
        self.assertIn("WARNING: kept 'camera_path_rgb", result.stdout)

    def test_lock_comes_back_without_v4l2_ctl(self):
        self.locked()
        (self.bin / "v4l2-ctl").unlink()
        self.assertEqual(self.run_setup().returncode, 1)
        self.assertEqual(self.attribute_changes(), ["-i", "+i"])

    def test_lock_comes_back_without_a_camera(self):
        self.locked()
        for name in ["video0", "video2"]:
            (self.root / name).unlink()
        self.assertEqual(self.at_terminal().returncode, 1)
        self.assertEqual(self.attribute_changes(), ["-i", "+i"])

    def test_lock_comes_back_after_a_signal(self):
        self.locked()
        self.mock("sed", 'if [ "$1" = -i ]; then kill -TERM "$PPID"; exit 143; fi\n'
                         f'exec {shutil.which("sed")} "$@"')
        self.assertEqual(self.run_setup().returncode, 143)
        self.assertEqual(self.attribute_changes(), ["-i", "+i"])

    def test_failed_restore_of_the_lock_is_reported(self):
        self.locked()
        self.mock("chattr", 'test "$1" != +i')
        result = self.run_setup()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("Cannot restore immutable flag", result.stderr)

    def test_declined_lock_stays_off(self):
        self.locked()
        result = self.at_terminal(b"n\n")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(self.attribute_changes(), ["-i"])


if __name__ == "__main__":
    unittest.main()
