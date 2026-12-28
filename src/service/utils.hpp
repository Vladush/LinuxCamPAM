#pragma once
#include "constants.hpp"
#include "../common/resources.hpp"
#include "../common/user_lookup.hpp"

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <vector>
#include <filesystem>
#include <optional>
namespace linuxcampam {

// Camera Utilities

// Abstract interface for camera device interaction
class ICameraBackend {
public:
  ICameraBackend() = default;
  virtual ~ICameraBackend() = default;

  ICameraBackend(const ICameraBackend &) = delete;
  ICameraBackend &operator=(const ICameraBackend &) = delete;
  ICameraBackend(ICameraBackend &&) = delete;
  ICameraBackend &operator=(ICameraBackend &&) = delete;

  // Returns a list of paths to potential camera devices (e.g., /dev/video0)
  [[nodiscard]] virtual std::vector<std::string> getDevicePaths() const = 0;

  // Returns true if the device at path supports video capture
  [[nodiscard]] virtual bool
  isVideoCaptureDevice(std::string_view path) const = 0;

  // Returns a list of supported pixel formats (V4L2_PIX_FMT_*) for the device
  [[nodiscard]] virtual std::vector<uint32_t>
  getPixelFormats(std::string_view path) const = 0;
};

// Concrete implementation using real V4L2 calls
class RealCameraBackend : public ICameraBackend {
public:
  [[nodiscard]] std::vector<std::string> getDevicePaths() const override;
  [[nodiscard]] bool
  isVideoCaptureDevice(std::string_view path) const override;
  [[nodiscard]] std::vector<uint32_t>
  getPixelFormats(std::string_view path) const override;
};

// Core logic with dependency injection
[[nodiscard]] std::string classifyCameraType(std::string_view device_path,
                                             const ICameraBackend &backend);
[[nodiscard]] std::vector<std::pair<std::string, std::string>>
enumerateCameras(const ICameraBackend &backend);
// The cameras as the search sees them, one "<type> <device>" per line, in the
// order of the search. "linuxcampamd --list-cameras" prints this, and the
// camera setup reads it, so that only this code decides what an IR camera is.
[[nodiscard]] std::string describeCameras(const ICameraBackend &backend);

// Default wrappers using RealCameraBackend
[[nodiscard]] std::string classifyCameraType(std::string_view device_path);
[[nodiscard]] std::vector<std::pair<std::string, std::string>>
enumerateCameras();
[[nodiscard]] std::string describeCameras();

// Helpers
[[nodiscard]] std::string getIREmitterVersion(
    std::string_view path,
    int timeout_ms = linuxcampam::IR_EMITTER_VERSION_TIMEOUT_MS);

// The form an executable path from the configuration must have: absolute,
// without "..", and only letters, digits and / . _ - (no spaces, no shell
// metacharacters). Does not look at the file system.
[[nodiscard]] bool hasSafeExecutablePathSyntax(std::string_view path);

// The syntax above, and the path is a regular executable file.
[[nodiscard]] bool isSafeExecutablePath(std::string_view path);

// Computes ms remaining until deadline.
// Clamps to [0, INT_MAX] to prevent infinite poll() blocks.
[[nodiscard]] int
poll_remaining_ms(std::chrono::steady_clock::time_point deadline,
                  std::chrono::steady_clock::time_point now);

// Splits a command line into its arguments, as execute_command_spawn() runs
// it: no shell, single and double quotes, backslash escapes. Nothing when the
// line is empty, too long, has a control character or does not end its quotes.
// The config loader uses it, so that a malformed lock_command is found at
// start and not when the screen must be locked.
[[nodiscard]] std::optional<std::vector<std::string>>
splitCommandLine(const std::string &command_line);

// execute_command_spawn() returns this for a command that was still running
// at the deadline.
inline constexpr int COMMAND_STILL_RUNNING = -2;
// So many such commands may run at the same time. One more is killed at its
// own deadline, and the older ones are left alone.
inline constexpr size_t MAX_RUNNING_COMMANDS = 8;

// Execute a shell-free command using posix_spawnp and wait for it up to the
// deadline. Returns its exit status, the error number of the spawn when it
// could not start, or -1 when the command line is not valid or the command
// did not exit by itself. A command that is still running at the deadline is
// not killed: a screen locker that stays in the foreground would unlock the
// screen. It is collected when a later call finds that it has ended.
[[nodiscard]] int execute_command_spawn(
    const std::string &command_line,
    int timeout_ms = linuxcampam::LOCK_COMMAND_TIMEOUT_MS);

// Security Utils
[[nodiscard]] bool isValidUsername(std::string_view username);
[[nodiscard]] bool isValidLabel(std::string_view label);
[[nodiscard]] bool isValidEmbedding(const std::vector<float> &embedding);
[[nodiscard]] std::optional<std::filesystem::path> getHomeDir(uid_t uid);

} // namespace linuxcampam
