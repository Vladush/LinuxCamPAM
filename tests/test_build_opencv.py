#!/usr/bin/env python3
"""Test retry, backoff, verification, and source reuse in scripts/build_opencv.sh."""
import hashlib
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[1]
SCRIPT = REPO / "scripts/build_opencv.sh"


class BuildOpenCVTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="linuxcampam-opencv-")
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.bin = self.root / "bin"
        self.bin.mkdir()
        self.state = self.root / "state"
        self.state.mkdir()
        self.payload = b"fake-opencv-archive"
        self.payload_sha = hashlib.sha256(self.payload).hexdigest()
        self.payload_file = self.root / "payload.zip"
        self.payload_file.write_bytes(self.payload)
        self.wget_log = self.state / "wget.log"
        self.sleep_log = self.state / "sleep.log"
        self.cmake_log = self.state / "cmake.log"

        self.mock("sleep", 'echo "$1" >> "$TEST_SLEEP_LOG"')
        self.mock("cmake", 'printf "%s\\n" "$@" > "$TEST_CMAKE_LOG"')
        self.mock("make", "exit 0")
        self.mock("wget", """
count=0
if [ -f "$TEST_STATE/attempts" ]; then
    count="$(cat "$TEST_STATE/attempts")"
fi
count=$((count + 1))
echo "$count" > "$TEST_STATE/attempts"
echo "$*" >> "$TEST_WGET_LOG"

out=""
while [ "$#" -gt 0 ]; do
    if [ "$1" = "-O" ]; then
        out="$2"
        shift 2
    else
        shift
    fi
done

spec="$(sed -n "${count}p" "$TEST_STATE/responses")"
code="${spec%%|*}"
rest="${spec#*|}"
stderr_file="$TEST_STATE/stderr_${count}"
if [ -f "$stderr_file" ]; then
    cat "$stderr_file" >&2
fi
if [ "$code" -eq 0 ]; then
    cp "$rest" "$out"
fi
exit "$code"
""")

        self.env = {
            **os.environ,
            "PATH": f"{self.bin}:/usr/bin:/bin",
            "SKIP_DEPS": "1",
            "OPENCV_SHA256": self.payload_sha,
            "OPENCV_DOWNLOAD_RETRIES": "5",
            "OPENCV_DOWNLOAD_BACKOFF_SEC": "2",
            "OPENCV_DOWNLOAD_MAX_BACKOFF_SEC": "120",
            "TEST_STATE": str(self.state),
            "TEST_WGET_LOG": str(self.wget_log),
            "TEST_SLEEP_LOG": str(self.sleep_log),
            "TEST_CMAKE_LOG": str(self.cmake_log),
        }

    def mock(self, name, body):
        path = self.bin / name
        path.write_text("#!/bin/bash\n" + body + "\n")
        path.chmod(0o755)

    def set_responses(self, responses):
        lines = []
        for idx, (code, stderr, payload) in enumerate(responses, start=1):
            lines.append(f"{code}|{payload}")
            if stderr:
                (self.state / f"stderr_{idx}").write_text(stderr)
        (self.state / "responses").write_text("\n".join(lines) + "\n")

    def run_script(self, extra_env=None):
        env = {**self.env, **(extra_env or {})}
        return subprocess.run(
            ["bash", str(SCRIPT)],
            cwd=self.root,
            env=env,
            capture_output=True,
            text=True,
            timeout=15,
        )

    def sleeps(self):
        if not self.sleep_log.exists():
            return []
        return self.sleep_log.read_text().splitlines()

    def wget_calls(self):
        if not self.wget_log.exists():
            return []
        return self.wget_log.read_text().splitlines()

    def test_retries_429_with_exponential_backoff(self):
        archive = self.root / "out/opencv-4.12.0.zip"
        self.set_responses([
            (8, "  HTTP/1.1 429 Too Many Requests\r\n2026-12-23 ERROR 429: Too Many Requests.\n", ""),
            (8, "  HTTP/1.1 429 Too Many Requests\r\n2026-12-23 ERROR 429: Too Many Requests.\n", ""),
            (0, "", str(self.payload_file)),
        ])
        result = self.run_script({"OPENCV_DOWNLOAD_ARCHIVE": str(archive)})
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(len(self.wget_calls()), 3)
        self.assertEqual(self.sleeps(), ["2", "4"])
        self.assertEqual(archive.read_bytes(), self.payload)
        self.assertFalse(Path(f"{archive}.part").exists())

    def test_retries_503_respects_retry_after(self):
        archive = self.root / "out/opencv-4.12.0.zip"
        self.set_responses([
            (8, "  HTTP/1.1 503 Service Unavailable\r\n  Retry-After: 17\r\nERROR 503: Service Unavailable.\n", ""),
            (0, "", str(self.payload_file)),
        ])
        result = self.run_script({"OPENCV_DOWNLOAD_ARCHIVE": str(archive)})
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(len(self.wget_calls()), 2)
        self.assertEqual(self.sleeps(), ["17"])
        self.assertEqual(archive.read_bytes(), self.payload)

    def test_lowercase_retry_after_header(self):
        archive = self.root / "out/opencv-4.12.0.zip"
        self.set_responses([
            (8, "  HTTP/1.1 429 Too Many Requests\r\n  retry-after: 9\r\nERROR 429: Too Many Requests.\n", ""),
            (0, "", str(self.payload_file)),
        ])
        result = self.run_script({"OPENCV_DOWNLOAD_ARCHIVE": str(archive)})
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(self.sleeps(), ["9"])

    def test_rejects_zero_retries(self):
        archive = self.root / "out/opencv-4.12.0.zip"
        self.set_responses([(0, "", str(self.payload_file))])
        result = self.run_script({"OPENCV_DOWNLOAD_ARCHIVE": str(archive), "OPENCV_DOWNLOAD_RETRIES": "0"})
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(self.wget_calls(), [])

    def test_retries_network_error_exit_4(self):
        archive = self.root / "out/opencv-4.12.0.zip"
        self.set_responses([
            (4, "failed: Connection reset by peer.\n", ""),
            (0, "", str(self.payload_file)),
        ])
        result = self.run_script({"OPENCV_DOWNLOAD_ARCHIVE": str(archive)})
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(len(self.wget_calls()), 2)
        self.assertEqual(self.sleeps(), ["2"])
        self.assertEqual(archive.read_bytes(), self.payload)

    def test_fails_fast_on_404_without_retry(self):
        archive = self.root / "out/opencv-4.12.0.zip"
        self.set_responses([
            (8, "  HTTP/1.1 404 Not Found\r\nERROR 404: Not Found.\n", ""),
        ])
        result = self.run_script({"OPENCV_DOWNLOAD_ARCHIVE": str(archive)})
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(len(self.wget_calls()), 1)
        self.assertEqual(self.sleeps(), [])
        self.assertFalse(archive.exists())
        self.assertFalse(Path(f"{archive}.part").exists())

    def test_sha256_mismatch_fails_and_cleans_up(self):
        archive = self.root / "out/opencv-4.12.0.zip"
        bad = self.root / "bad.zip"
        bad.write_bytes(b"corrupted")
        self.set_responses([(0, "", str(bad))])
        result = self.run_script({"OPENCV_DOWNLOAD_ARCHIVE": str(archive)})
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("SHA-256 verification failed", result.stderr)
        self.assertFalse(archive.exists())
        self.assertFalse(Path(f"{archive}.part").exists())

    def test_reuses_verified_archive_without_downloading(self):
        archive = self.root / "out/opencv-4.12.0.zip"
        archive.parent.mkdir()
        archive.write_bytes(self.payload)
        result = self.run_script({"OPENCV_DOWNLOAD_ARCHIVE": str(archive)})
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(self.wget_calls(), [])
        self.assertEqual(self.sleeps(), [])

    def assert_download_path_outside_source(self, args, src):
        download_args = [arg for arg in args if arg.startswith("OPENCV_DOWNLOAD_PATH=")]
        self.assertEqual(len(download_args), 1, args)
        download_path = download_args[0].split("=", 1)[1]
        self.assertTrue(download_path.endswith("/opencv_build/build/.cache"), download_path)
        self.assertNotIn(str(src), download_path)

    def test_uses_opencv_source_dir_without_downloading(self):
        src = self.root / "opencv-src"
        src.mkdir()
        (src / "CMakeLists.txt").write_text("cmake_minimum_required(VERSION 3.16)\n")
        result = self.run_script({"OPENCV_SOURCE_DIR": str(src)})
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(self.wget_calls(), [])
        self.assertEqual(self.sleeps(), [])
        args = self.cmake_log.read_text().splitlines()
        self.assertIn(str(src), args)
        self.assertIn("CMAKE_INSTALL_LIBDIR=lib", args)
        self.assert_download_path_outside_source(args, src)
        self.assertNotIn("BUILD_JPEG=ON", args)

    def test_portable_mode_configures_bundled_codecs_and_no_lapack(self):
        src = self.root / "opencv-src"
        src.mkdir()
        (src / "CMakeLists.txt").write_text("cmake_minimum_required(VERSION 3.16)\n")
        result = self.run_script({"OPENCV_SOURCE_DIR": str(src), "OPENCV_PORTABLE": "1"})
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        args = self.cmake_log.read_text().splitlines()
        self.assert_download_path_outside_source(args, src)
        for expected in (
            "CMAKE_INSTALL_LIBDIR=lib",
            "WITH_LAPACK=OFF",
            "WITH_LIBV4L=OFF",
            "BUILD_JPEG=ON",
            "BUILD_PNG=ON",
            "BUILD_ZLIB=ON",
            "WITH_TIFF=OFF",
            "WITH_WEBP=OFF",
            "BUILD_LIST=core,videoio,imgproc,dnn,objdetect,photo",
        ):
            self.assertIn(expected, args)

    def configure_args(self, env):
        src = self.root / "opencv-src"
        src.mkdir()
        (src / "CMakeLists.txt").write_text("cmake_minimum_required(VERSION 3.16)\n")
        result = self.run_script({"OPENCV_SOURCE_DIR": str(src), **env})
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        return self.cmake_log.read_text().splitlines()

    def test_static_libraries_are_hardened(self):
        # dh and makepkg export their own flags to the test run.
        args = self.configure_args({"CFLAGS": "", "CXXFLAGS": ""})
        flags = " -fstack-protector-strong -O2 -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=2"
        self.assertIn(f"CMAKE_C_FLAGS={flags}", args)
        self.assertIn(f"CMAKE_CXX_FLAGS={flags}", args)

    def test_keeps_the_flags_and_the_fortify_level_of_the_caller(self):
        args = self.configure_args({"CFLAGS": "-O2 -Wp,-D_FORTIFY_SOURCE=3", "CXXFLAGS": "-O2"})
        self.assertIn("CMAKE_C_FLAGS=-O2 -Wp,-D_FORTIFY_SOURCE=3 -fstack-protector-strong", args)
        self.assertIn("CMAKE_CXX_FLAGS=-O2 -fstack-protector-strong", args)


if __name__ == "__main__":
    unittest.main()
