#!/usr/bin/env python3
"""Run the real installer and Makefile with mock commands. Nothing on the system
changes: every command that writes goes through sudo, cmake or make, which are mocks."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[1]
PAM_ENABLE = "pam-auth-update --package --enable linuxcampam"


class MockedCommands(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="linuxcampam-install-")
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name).resolve()
        self.log = self.root / "commands.log"
        self.bin = self.root / "bin"
        self.bin.mkdir()
        self.mock("nproc", "echo 1")
        self.env = {"PATH": str(self.bin), "COMMAND_LOG": str(self.log)}

    def link(self, *tools):
        for tool in tools:
            (self.bin / tool).symlink_to(shutil.which(tool))

    def mock(self, name, body):
        file = self.bin / name
        file.write_text("#!/bin/bash\n" + body + "\n")
        file.chmod(0o755)

    def commands(self):
        return self.log.read_text().splitlines() if self.log.exists() else []


class InstallScriptTest(MockedCommands):
    def setUp(self):
        super().setUp()
        self.link("bash", "date", "mkdir", "sed")
        (self.root / "scripts").mkdir()
        script = (REPO / "scripts/install.sh").read_text()
        config = "/etc/linuxcampam/config.ini"
        self.assertIn(config, script)
        (self.root / "scripts/install.sh").write_text(script.replace(config, str(self.root / "config.ini")))
        (self.root / "scripts/linuxcampam.service.in").write_text("[Service]\n")
        self.mock("cmake", "exit 0")
        self.mock("make", "exit 0")
        self.mock("dpkg", "exit 1")
        self.mock("dpkg-architecture", "echo x86_64-linux-gnu")
        self.mock("sudo", 'echo "$*" >> "$COMMAND_LOG"\n'
                          'case "$*" in\n'
                          '    *setup_config.sh*) exit "${SETUP_STATUS:-0}" ;;\n'
                          '    *download_models.sh*) exit "${DOWNLOAD_STATUS:-0}" ;;\n'
                          'esac')

    def install(self, **status):
        return subprocess.run([str(self.bin / "bash"), "scripts/install.sh"], cwd=self.root,
                              env={**self.env, **status}, capture_output=True, text=True, timeout=20)

    def position(self, part):
        return next(i for i, line in enumerate(self.commands()) if part in line)

    def test_a_failed_camera_setup_does_not_stop_the_installer(self):
        result = self.install(SETUP_STATUS="1")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("WARNING: camera setup failed", result.stderr)
        self.assertLess(self.position("download_models.sh"), self.position(PAM_ENABLE))

    def test_pam_is_not_enabled_when_a_step_fails(self):
        self.assertNotEqual(self.install(DOWNLOAD_STATUS="1").returncode, 0)
        self.assertNotIn(PAM_ENABLE, self.commands())


class MakefileTest(MockedCommands):
    def setUp(self):
        super().setUp()
        self.link("echo", "mkdir")
        self.mock("cmake", 'echo "cmake $*" >> "$COMMAND_LOG"')
        self.mock("sudo", 'printf "%s\\n" "$@" >> "$COMMAND_LOG"')

    def make(self, *args):
        result = subprocess.run([shutil.which("make"), "-f", str(REPO / "Makefile"), *args], cwd=self.root,
                                env=self.env, capture_output=True, text=True, timeout=20)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_install_configures_the_usr_prefix(self):
        self.make("install")
        configure = [line for line in self.commands() if line.startswith("cmake -S")]
        self.assertEqual(len(configure), 1)
        self.assertIn("-DCMAKE_INSTALL_PREFIX=/usr", configure[0].split())

    def test_uninstall_removes_both_prefixes_models_and_logs(self):
        self.make("uninstall")
        removed = self.commands()
        for path in ["/usr/bin/detect_opencl.sh", "/usr/local/bin/linuxcampamd",
                     "/usr/local/lib/security/pam_linuxcampam.so",
                     "/etc/systemd/system/linuxcampam.service",
                     "/usr/share/linuxcampam", "/var/log/linuxcampam"]:
            self.assertIn(path, removed)
        self.assertNotIn("/etc/linuxcampam", removed)

    def test_uninstall_removes_the_configuration_when_confirmed(self):
        self.make("uninstall", "CONFIRM_PURGE=1")
        self.assertIn("/etc/linuxcampam", self.commands())


if __name__ == "__main__":
    unittest.main()
