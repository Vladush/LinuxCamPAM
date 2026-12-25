#!/usr/bin/env python3
"""Exercise the actual setup script with temporary config and mocked privileged commands."""
import os
from pathlib import Path
import pty
import shutil
import subprocess
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[1]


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
        self.root = Path(self.temp.name)
        self.config = self.root / "config.ini"
        self.config.write_text("[Hardware]\ncamera_path_ir = old\ncamera_path_rgb = old\n"
                               "[Performance]\nmodel_keep_alive_sec = 0\n[General]\nlog_file =\n")
        for name in ["video0", "video2"]:
            (self.root / name).touch()
        script = (REPO / "scripts/setup_config.sh").read_text()
        for old, new in [('CONFIG_FILE="/etc/linuxcampam/config.ini"', f'CONFIG_FILE="{self.config}"'),
                         ("in /dev/video*;", f"in {self.root}/video*;"),
                         ("/usr/share/linuxcampam/install_ir_emitter.sh", f"{self.root}/no-installer")]:
            self.assertIn(old, script)
            script = script.replace(old, new)
        self.script = self.root / "setup.sh"
        self.script.write_text(script)
        # Only these commands exist, so the host's apt-get and emitter tool are hidden.
        self.bin = self.root / "bin"
        self.bin.mkdir()
        for tool in ["awk", "bash", "cat", "cut", "grep", "mktemp", "rm", "sed", "tee"]:
            (self.bin / tool).symlink_to(shutil.which(tool))
        self.mock("sudo", 'exec "$@"')
        self.mock("curl", "exit 22")  # never download anything
        self.mock("v4l2-ctl", 'case "$2" in *video2) echo GREY ;; *) echo YUYV ;; esac')

    def mock(self, name, body):
        file = self.bin / name
        file.write_text("#!/bin/bash\n" + body + "\n")
        file.chmod(0o755)

    def run_setup(self, answer):
        master, slave = pty.openpty()
        self.addCleanup(os.close, master)
        self.addCleanup(os.close, slave)
        os.write(master, answer)
        return self.run_script(slave)

    def run_script(self, stdin):
        return subprocess.run([str(self.bin / "bash"), str(self.script)], stdin=stdin, cwd=self.root,
                              env={"PATH": str(self.bin), "DEBIAN_FRONTEND": "noninteractive"},  # no lock prompt
                              capture_output=True, text=True, timeout=20)

    def assert_cameras_saved(self):
        self.assertIn(f"camera_path_ir = {self.root}/video2", self.config.read_text())
        self.assertIn(f"camera_path_rgb = {self.root}/video0", self.config.read_text())

    def test_without_apt_points_to_the_package_and_finishes(self):
        result = self.run_setup(b"y\n")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertNotIn("Fetching install script", result.stdout)
        self.assertIn("AUR", result.stdout)
        self.assertIn("ir_emitter_path", result.stdout)
        self.assert_cameras_saved()

    def test_without_apt_and_without_a_terminal_finishes(self):
        result = self.run_script(subprocess.DEVNULL)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("AUR", result.stdout)
        self.assertIn("[Paths]", result.stdout)
        self.assert_cameras_saved()

    def test_with_apt_still_offers_the_installer(self):
        self.mock("apt-get", "exit 1")
        result = self.run_setup(b"n\n")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("Skipping installation", result.stdout)
        self.assertNotIn("AUR", result.stdout)
        self.assert_cameras_saved()


USER_SETTINGS = """# IR camera
[["usb-04f2:b7e8-0001-if02-index0".savelist]]
unit = 14
selector = 6
control = [1, 3, 2, 0]

[["/dev/v4l/by-path/pci-0000:00:14.0-usb-0:8:1.2-video-index0".blacklist]]
unit = 4
selector = 1
"""


class IrEmitterRootConfigTest(IrEmitterSetupTest):
    """The emitter tool is already installed, but root has no configuration for it."""

    def setUp(self):
        super().setUp()
        self.root_config = self.root / "root-home/linux-enable-ir-emitter.toml"
        script = self.script.read_text()
        old = 'IRE_ROOT_CONFIG="/root/.config/linux-enable-ir-emitter.toml"'
        self.assertIn(old, script)
        self.script.write_text(script.replace(old, f'IRE_ROOT_CONFIG="{self.root_config}"'))
        self.home = self.root / "home"
        self.user_config = self.home / ".config/linux-enable-ir-emitter.toml"
        self.calls = self.root / "emitter-calls.log"
        for tool in ["id", "install", "test"]:
            (self.bin / tool).symlink_to(shutil.which(tool))
        self.readers = self.root / "readers.log"
        self.mock("sudo", f'if [ "$1" = -u ]; then echo "$2 $3" >> "{self.readers}"; shift 2; fi; exec "$@"')
        self.mock("getent", f'test "$2" = alice && echo "alice:x:1000:1000::{self.home}:/bin/bash"')
        self.mock("clear", "")
        self.mock("stty", "")
        self.mock_emitter("7.0.0")

    def mock_emitter(self, version):
        self.mock("linux-enable-ir-emitter",
                  f'if [ "$1" = -V ]; then echo "linux-enable-ir-emitter {version}"; '
                  f'else echo "$*" >> "{self.calls}"; exit "${{TEST_EMITTER_EXIT:-0}}"; fi')

    def save_user_config(self, text=USER_SETTINGS):
        self.user_config.parent.mkdir(parents=True, exist_ok=True)
        self.user_config.write_text(text)
        self.user_config.chmod(0o644)

    def run_script(self, stdin, **extra):
        return subprocess.run([str(self.bin / "bash"), str(self.script)], stdin=stdin, cwd=self.root,
                              env={"PATH": str(self.bin), "DEBIAN_FRONTEND": "noninteractive",
                                   "SUDO_USER": "alice", **extra},
                              capture_output=True, text=True, timeout=20)

    # The inherited cases need a system without the tool.
    test_without_apt_points_to_the_package_and_finishes = None
    test_without_apt_and_without_a_terminal_finishes = None
    test_with_apt_still_offers_the_installer = None

    def finished(self, result):
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assert_cameras_saved()
        return result.stdout

    def test_copies_the_users_config_for_root_only(self):
        self.save_user_config()
        self.finished(self.run_setup(b"y\n"))
        self.assertEqual(self.root_config.read_text(), USER_SETTINGS)
        self.assertEqual(self.root_config.stat().st_mode & 0o777, 0o600)
        self.assertEqual(self.readers.read_text(), "alice cat\n")  # never read as root
        self.assertFalse(self.calls.exists())

    def test_refuses_a_config_that_names_other_files(self):
        for entry in ['[["/dev/watchdog".savelist]]', '[["/etc/passwd".savelist]]',
                      '[["/dev/v4l/by-id/../../watchdog".savelist]]', '[["/dev/v\\u0069deo0".savelist]]',
                      '"/dev/watchdog" = { savelist = [] }', "[['/dev/watchdog'.savelist]]"]:
            with self.subTest(entry=entry):
                self.save_user_config(f"{USER_SETTINGS}{entry}\nunit = 1\nselector = 1\ncontrol = [1]\n")
                output = self.finished(self.run_setup(b"yn"))
                self.assertIn("not for a video device", output)
                self.assertNotIn("sudo install", output)
                self.assertFalse(self.root_config.exists())

    def test_an_unreadable_config_is_not_copied(self):
        self.save_user_config()
        self.mock("sudo", 'test "$1" != -u && exec "$@"')
        self.finished(self.run_setup(b"yn"))
        self.assertFalse(self.root_config.exists())

    def test_declining_the_copy_offers_to_configure_as_root(self):
        self.save_user_config()
        self.finished(self.run_setup(b"ny"))
        self.assertFalse(self.root_config.exists())
        self.assertEqual(self.calls.read_text(), "configure\n")

    def test_without_a_user_config_offers_to_configure_as_root(self):
        output = self.finished(self.run_setup(b"y\n"))
        self.assertIn(str(self.root_config), output)
        self.assertEqual(self.calls.read_text(), "configure\n")

    def test_declining_everything_changes_nothing_and_shows_the_command(self):
        output = self.finished(self.run_setup(b"n\n"))
        self.assertIn("sudo linux-enable-ir-emitter configure", output)
        self.assertFalse(self.root_config.exists())
        self.assertFalse(self.calls.exists())

    def test_a_failed_configuration_does_not_stop_the_setup(self):
        master, slave = pty.openpty()
        self.addCleanup(os.close, master)
        self.addCleanup(os.close, slave)
        os.write(master, b"y\n")
        self.finished(self.run_script(slave, TEST_EMITTER_EXIT="1"))

    def test_existing_root_config_is_left_alone(self):
        self.save_user_config()
        self.root_config.parent.mkdir()
        self.root_config.write_text("root settings\n")
        self.assertNotIn("WARNING", self.finished(self.run_setup(b"y\n")))
        self.assertEqual(self.root_config.read_text(), "root settings\n")

    def test_version_6_keeps_its_config_elsewhere(self):
        self.mock_emitter("6.1.2")
        self.assertNotIn("WARNING", self.finished(self.run_setup(b"y\n")))
        self.assertFalse(self.calls.exists())

    def test_without_a_terminal_only_warns(self):
        self.save_user_config()
        output = self.finished(self.run_script(subprocess.DEVNULL))
        self.assertIn(str(self.root_config), output)
        self.assertFalse(self.root_config.exists())
        self.assertFalse(self.calls.exists())


if __name__ == "__main__":
    unittest.main()
