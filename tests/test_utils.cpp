#include "service/utils.hpp"
#include "../src/common/device_validator.hpp"
#include "../src/common/spawn_guards.hpp"
#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <iterator>
#include <signal.h>
#include <spawn.h>
#include <sstream>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;

namespace {

constexpr int kShortTimeoutMs = 150;
constexpr auto kMaxTimeoutDuration = std::chrono::milliseconds(800);
// For a test that reads a process ID which the script wrote: the script must
// get that far before the deadline, also under an emulator such as QEMU.
constexpr int kStartedTimeoutMs = 1500;
constexpr auto kMaxStartedDuration = std::chrono::milliseconds(3000);
constexpr auto kPollStep = std::chrono::milliseconds(5);

struct TempScriptDir {
  fs::path dir;
  explicit TempScriptDir(const std::string &prefix) {
    std::string tmpl = "/tmp/" + prefix + "-XXXXXX";
    char *created = mkdtemp(tmpl.data());
    if (created != nullptr) {
      dir = created;
    }
  }
  ~TempScriptDir() {
    if (!dir.empty()) {
      std::error_code ec;
      fs::remove_all(dir, ec);
    }
  }
  TempScriptDir(const TempScriptDir &) = delete;
  TempScriptDir &operator=(const TempScriptDir &) = delete;
  TempScriptDir(TempScriptDir &&) = delete;
  TempScriptDir &operator=(TempScriptDir &&) = delete;

  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
  fs::path writeScript(const std::string &name, const std::string &content,
                       mode_t mode = 0755) const {
    fs::path path = dir / name;
    {
      std::ofstream f(path);
      f << content;
    }
    chmod(path.c_str(), mode);
    return path;
  }
};

struct SubreaperGuard {
  int previous = 0;
  bool active = false;
  SubreaperGuard() {
    if (prctl(PR_GET_CHILD_SUBREAPER, &previous) == 0 &&
        prctl(PR_SET_CHILD_SUBREAPER, 1) == 0) {
      active = true;
    }
  }
  ~SubreaperGuard() {
    if (active) {
      (void)prctl(PR_SET_CHILD_SUBREAPER, previous);
    }
  }
  SubreaperGuard(const SubreaperGuard &) = delete;
  SubreaperGuard &operator=(const SubreaperGuard &) = delete;
  SubreaperGuard(SubreaperGuard &&) = delete;
  SubreaperGuard &operator=(SubreaperGuard &&) = delete;
};

// Kills the process groups of commands that a test left running.
struct ProcessGroupKiller {
  std::vector<pid_t> leaders;
  ProcessGroupKiller() = default;
  ~ProcessGroupKiller() {
    for (const pid_t leader : leaders) {
      if (leader > 0) {
        (void)kill(-leader, SIGKILL);
      }
    }
  }
  ProcessGroupKiller(const ProcessGroupKiller &) = delete;
  ProcessGroupKiller &operator=(const ProcessGroupKiller &) = delete;
  ProcessGroupKiller(ProcessGroupKiller &&) = delete;
  ProcessGroupKiller &operator=(ProcessGroupKiller &&) = delete;
};

constexpr auto kChildWait = std::chrono::seconds(2);

// Reads the process IDs that a script wrote to path. Waits for them, because
// the script may start later than the deadline of the command.
std::vector<pid_t> waitForPids(const fs::path &path, size_t count) {
  const auto until = std::chrono::steady_clock::now() + kChildWait;
  std::vector<pid_t> pids;
  while (true) {
    pids.clear();
    std::ifstream in(path);
    pid_t pid = 0;
    while (in >> pid) {
      pids.push_back(pid);
    }
    if (pids.size() >= count || std::chrono::steady_clock::now() >= until) {
      return pids;
    }
    std::this_thread::sleep_for(kPollStep);
  }
}

// True while pid is a child of this process that has not ended. Does not
// collect it.
bool childStillRuns(pid_t pid) {
  siginfo_t info{};
  return waitid(P_PID, static_cast<id_t>(pid), &info,
                WEXITED | WNOHANG | WNOWAIT) == 0 &&
         info.si_pid == 0;
}

// Waits until the child pid has ended. Does not collect it.
bool waitUntilEnded(pid_t pid) {
  const auto until = std::chrono::steady_clock::now() + kChildWait;
  while (std::chrono::steady_clock::now() < until) {
    siginfo_t info{};
    if (waitid(P_PID, static_cast<id_t>(pid), &info,
               WEXITED | WNOHANG | WNOWAIT) != 0) {
      return false;
    }
    if (info.si_pid == pid) {
      return true;
    }
    std::this_thread::sleep_for(kPollStep);
  }
  return false;
}

// True when pid is no child of this process any more: it was collected.
bool isCollected(pid_t pid) {
  int status = 0;
  errno = 0;
  return waitpid(pid, &status, WNOHANG) == -1 && errno == ECHILD;
}

} // namespace

TEST(UtilsTest, GetIrEmitterVersionReturnsTrimmedOutput) {
  TempScriptDir tmp("linuxcampam-irver-ok");
  ASSERT_FALSE(tmp.dir.empty());
  const fs::path script = tmp.writeScript(
      "emitter", "#!/bin/sh\nif [ \"$1\" = \"-V\" ]; then printf '6.0.1\\r\\n'; fi\n");

  EXPECT_EQ(linuxcampam::getIREmitterVersion(script.string()), "6.0.1");
}

TEST(UtilsTest, GetIrEmitterVersionRejectsNonZeroExitAndControlChars) {
  TempScriptDir tmp("linuxcampam-irver-err");
  ASSERT_FALSE(tmp.dir.empty());

  const fs::path fail_script =
      tmp.writeScript("fail_emitter", "#!/bin/sh\necho '1.0.0'\nexit 1\n");
  EXPECT_TRUE(linuxcampam::getIREmitterVersion(fail_script.string()).empty());

  const fs::path ctrl_script =
      tmp.writeScript("ctrl_emitter", "#!/bin/sh\nprintf '1.0\\t0\\n'\n");
  EXPECT_TRUE(linuxcampam::getIREmitterVersion(ctrl_script.string()).empty());

  const fs::path non_exec =
      tmp.writeScript("non_exec", "#!/bin/sh\necho '1.0'\n", 0644);
  EXPECT_TRUE(linuxcampam::getIREmitterVersion(non_exec.string()).empty());
}

TEST(UtilsTest, GetIrEmitterVersionGivesTheEmitterNoInheritedDescriptors) {
  // A descriptor of the caller that is not close-on-exec: only the spawn
  // actions can keep it out of the emitter.
  std::array<int, 2> pipefd{};
  ASSERT_EQ(pipe(pipefd.data()), 0);
  linuxcampam::FileDescriptor read_fd(pipefd.at(0));
  linuxcampam::FileDescriptor write_fd(pipefd.at(1));
  ASSERT_GT(write_fd.get(), STDERR_FILENO);
  const int flags = fcntl(write_fd.get(), F_GETFD);
  ASSERT_GE(flags, 0);
  ASSERT_EQ(flags & FD_CLOEXEC, 0);

  TempScriptDir tmp("linuxcampam-irver-fds");
  ASSERT_FALSE(tmp.dir.empty());
  const std::string leaked = std::to_string(write_fd.get());
  // Prints a version only when the pipe of the caller is not open here. The
  // test is a shell builtin, so no helper process reads the descriptor.
  const fs::path script = tmp.writeScript(
      "emitter",
      "#!/bin/sh\n"
      "if [ -p \"/proc/$$/fd/" +
          leaked +
          "\" ]; then\n"
          "  exit 42\n"
          "fi\n"
          "echo 6.0.1\n");

  EXPECT_EQ(linuxcampam::getIREmitterVersion(script.string()), "6.0.1");
}

TEST(UtilsTest, GetIrEmitterVersionRejectsUnsafeOrMissingPaths) {
  EXPECT_TRUE(linuxcampam::getIREmitterVersion("").empty());
  EXPECT_TRUE(linuxcampam::getIREmitterVersion("relative/emitter").empty());
  EXPECT_TRUE(linuxcampam::getIREmitterVersion("/usr/bin/../bin/true").empty());
  EXPECT_TRUE(linuxcampam::getIREmitterVersion("/bin/true;id").empty());
  EXPECT_TRUE(
      linuxcampam::getIREmitterVersion("/nonexistent/linuxcampam-ir-emitter")
          .empty());
}

#ifdef LINUXCAMPAMD_EXECUTABLE
static int runDaemonCapture(std::vector<std::string> args,
                            const fs::path &log_path) {
  if (args.empty()) {
    return -1;
  }
  linuxcampam::spawn::SpawnFileActionsGuard actions;
  if (!actions.init()) {
    return -1;
  }
  constexpr mode_t kLogMode = 0600;
  if (posix_spawn_file_actions_addopen(actions.get(), STDIN_FILENO, "/dev/null",
                                       O_RDONLY, 0) != 0 ||
      posix_spawn_file_actions_addopen(actions.get(), STDOUT_FILENO,
                                       log_path.c_str(),
                                       O_WRONLY | O_CREAT | O_TRUNC,
                                       kLogMode) != 0 ||
      posix_spawn_file_actions_adddup2(actions.get(), STDOUT_FILENO,
                                       STDERR_FILENO) != 0) {
    return -1;
  }

  std::vector<char *> argv;
  argv.reserve(args.size() + 1);
  std::transform(args.begin(), args.end(), std::back_inserter(argv),
                 // cppcheck-suppress constParameterReference
                 [](std::string &arg) { return arg.data(); });
  argv.push_back(nullptr);

  pid_t pid = -1;
  if (posix_spawn(&pid, args.front().c_str(), actions.get(), nullptr,
                  argv.data(), environ) != 0 ||
      pid <= 0) {
    return -1;
  }

  int status = 0;
  while (waitpid(pid, &status, 0) == -1) {
    if (errno != EINTR) {
      return -1;
    }
  }
  return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

// What --check-config writes about an accepted file, standard error included.
static std::string checkConfigOutput(const fs::path &config) {
  const fs::path log = config.string() + ".log";
  if (runDaemonCapture({LINUXCAMPAMD_EXECUTABLE, "--check-config",
                        config.string()},
                       log) != 0) {
    return "refused";
  }
  const std::ifstream in(log);
  std::ostringstream content;
  content << in.rdbuf();
  return content.str();
}

TEST(UtilsTest, DaemonCheckConfigNamesTheModeThatScreenLockersNeed) {
  TempScriptDir tmp("linuxcampam-config-mode");
  ASSERT_FALSE(tmp.dir.empty());
  const std::string content =
      "[Cameras]\nnames=cam\n[Camera.cam]\npath=/dev/video0\ntype=rgb\n";

  const fs::path closed = tmp.writeScript("closed.ini", content, 0600);
  const std::string warning = checkConfigOutput(closed);
  EXPECT_NE(warning.find("Warning: "), std::string::npos) << warning;
  EXPECT_NE(warning.find("must have mode 0644"), std::string::npos) << warning;

  const fs::path readable = tmp.writeScript("readable.ini", content, 0644);
  const std::string accepted = checkConfigOutput(readable);
  EXPECT_NE(accepted.find("Configuration accepted"), std::string::npos)
      << accepted;
  EXPECT_EQ(accepted.find("Warning: "), std::string::npos) << accepted;
}

TEST(UtilsTest, DaemonCheckConfigReportsWhetherTheConfigIsAccepted) {
  TempScriptDir tmp("linuxcampam-check-config");
  ASSERT_FALSE(tmp.dir.empty());
  const fs::path good = tmp.writeScript(
      "good.ini",
      "[Cameras]\nnames=cam\n[Camera.cam]\npath=/dev/video0\ntype=rgb\n");
  // An IR camera must not be optional under the adaptive policy.
  const fs::path bad = tmp.writeScript(
      "bad.ini", "[Auth]\npolicy=adaptive\n[Cameras]\nnames=ir\n"
                 "[Camera.ir]\npath=/dev/video0\ntype=ir\nmandatory=false\n");
  // Only the PAM module reads this key, and it refuses the value. The
  // daemon alone would start with this file, and every login would fall
  // back to the password.
  const fs::path pam_bad = tmp.writeScript(
      "pam_bad.ini",
      "[Security]\nrequire_confirmation=maybe\n"
      "[Cameras]\nnames=cam\n[Camera.cam]\npath=/dev/video0\ntype=rgb\n");

  // The real daemon binary, as the package scripts call it. It only loads
  // the file and exits: no socket, no camera, no models.
  const auto check = [](const fs::path &config) {
    return linuxcampam::execute_command_spawn(
        std::string("\"") + LINUXCAMPAMD_EXECUTABLE + "\" --check-config \"" +
        config.string() + "\"");
  };
  EXPECT_EQ(check(good), 0);
  EXPECT_EQ(check(bad), 1);
  EXPECT_EQ(check(pam_bad), 1);
}

TEST(UtilsTest, DaemonCheckConfigNamesASettingThatIsNotUsed) {
  TempScriptDir tmp("linuxcampam-unused-setting");
  ASSERT_FALSE(tmp.dir.empty());
  const fs::path typo = tmp.writeScript(
      "typo.ini", "[Auth]\npolcy=strict\n[Cameras]\nnames=cam\n"
                  "[Camera.cam]\npath=/dev/video0\ntype=rgb\n");
  const std::string output = checkConfigOutput(typo);
  EXPECT_NE(output.find("Warning: The setting Auth.polcy"), std::string::npos)
      << output;
  EXPECT_NE(output.find("Configuration accepted"), std::string::npos)
      << output;
}

TEST(UtilsTest, DaemonListsTheCamerasOfTheSearchAndExits) {
  TempScriptDir tmp("linuxcampam-list-cameras");
  ASSERT_FALSE(tmp.dir.empty());
  // The real daemon binary, as the camera setup calls it. It must not start
  // the service: no socket, no models, no configuration.
  const fs::path list = tmp.dir / "cameras.txt";
  ASSERT_EQ(runDaemonCapture({LINUXCAMPAMD_EXECUTABLE, "--list-cameras"}, list),
            0);

  // The machine of the test may have cameras or not. Every line has the form
  // that the setup reads: a type of the search, a space, a video device.
  std::ifstream in(list);
  std::string line;
  while (std::getline(in, line)) {
    const size_t space = line.find(' ');
    ASSERT_NE(space, std::string::npos) << line;
    const std::string type = line.substr(0, space);
    EXPECT_TRUE(type == "ir" || type == "rgb" || type == "generic") << line;
    EXPECT_TRUE(linuxcampam::isStandardVideoDeviceString(line.substr(space + 1)))
        << line;
  }

  // With a further argument the daemon prints its usage and stops. It must not
  // go on and start the service. The setup script also looks for the name of
  // the option in the file of the daemon, and this text keeps it there.
  const fs::path usage = tmp.dir / "usage.txt";
  EXPECT_NE(runDaemonCapture({LINUXCAMPAMD_EXECUTABLE, "--list-cameras",
                              "--debug"},
                             usage),
            0);
  const std::ifstream usage_in(usage);
  std::ostringstream usage_text;
  usage_text << usage_in.rdbuf();
  EXPECT_NE(usage_text.str().find("Usage: linuxcampamd --list-cameras"),
            std::string::npos)
      << usage_text.str();
}
#endif

TEST(UtilsTest, ExecutablePathSyntaxAllowsOnlyPlainCharacters) {
  EXPECT_TRUE(linuxcampam::hasSafeExecutablePathSyntax(
      "/usr/local/bin/linux-enable-ir-emitter"));
  EXPECT_TRUE(
      linuxcampam::hasSafeExecutablePathSyntax("/opt/tool_1.2/bin/emitter"));

  for (const std::string path :
       {"", "relative/emitter", "/opt/../bin/emitter", "/opt/my tools/emitter",
        "/opt/c++/emitter", "/bin/true;id", "/opt/$HOME/emitter",
        "/opt/emitter\n", "/opt/'emitter'"}) {
    SCOPED_TRACE(path);
    EXPECT_FALSE(linuxcampam::hasSafeExecutablePathSyntax(path));
  }
}

TEST(UtilsTest, SafeExecutablePathNeedsTheSyntaxAndAnExecutableFile) {
  TempScriptDir tmp("linuxcampam-exec-path");
  ASSERT_FALSE(tmp.dir.empty());

  const fs::path good = tmp.writeScript("emitter", "#!/bin/sh\nexit 0\n");
  EXPECT_TRUE(linuxcampam::isSafeExecutablePath(good.string()));

  // These files exist and are executable, so only the character rule
  // refuses them.
  const fs::path plus = tmp.writeScript("emit+ter", "#!/bin/sh\nexit 0\n");
  EXPECT_FALSE(linuxcampam::isSafeExecutablePath(plus.string()));
  const fs::path spaced = tmp.writeScript("emit ter", "#!/bin/sh\nexit 0\n");
  EXPECT_FALSE(linuxcampam::isSafeExecutablePath(spaced.string()));

  const fs::path non_exec =
      tmp.writeScript("plain", "#!/bin/sh\nexit 0\n", 0644);
  EXPECT_FALSE(linuxcampam::isSafeExecutablePath(non_exec.string()));
  EXPECT_FALSE(
      linuxcampam::isSafeExecutablePath((tmp.dir / "missing").string()));
  EXPECT_FALSE(linuxcampam::isSafeExecutablePath(tmp.dir.string()));
}

TEST(UtilsTest, GetIrEmitterVersionTimesOutAndReapsProcessGroup) {
  SubreaperGuard subreaper;
  if (!subreaper.active) {
    GTEST_SKIP() << "PR_SET_CHILD_SUBREAPER unavailable in this environment";
  }

  TempScriptDir tmp("linuxcampam-irver-hang");
  ASSERT_FALSE(tmp.dir.empty());
  const fs::path pid_file = tmp.dir / "grandchild.pid";
  const fs::path hang_script = tmp.writeScript(
      "hang_emitter",
      "#!/bin/sh\n"
      "sleep 30 &\n"
      "echo $! > '" +
          pid_file.string() +
          "'\n"
          "exec sleep 30\n");

  // The script must have started its child and written the ID before the
  // deadline, also under an emulator: so this deadline is not a short one.
  const auto start = std::chrono::steady_clock::now();
  const std::string ver = linuxcampam::getIREmitterVersion(
      hang_script.string(), kStartedTimeoutMs);
  const auto elapsed = std::chrono::steady_clock::now() - start;

  EXPECT_TRUE(ver.empty());
  EXPECT_LT(elapsed, kMaxStartedDuration);

  pid_t grandchild = -1;
  {
    std::ifstream pf(pid_file);
    pf >> grandchild;
  }
  ASSERT_GT(grandchild, 0);

  int status = 0;
  pid_t reaped = 0;
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(1);
  while (std::chrono::steady_clock::now() < until) {
    reaped = waitpid(grandchild, &status, WNOHANG);
    if (reaped != 0) {
      break;
    }
    std::this_thread::sleep_for(kPollStep);
  }
  EXPECT_EQ(reaped, grandchild);
  if (reaped == 0) {
    (void)kill(grandchild, SIGKILL);
    (void)waitpid(grandchild, &status, 0);
  }
  EXPECT_TRUE(WIFSIGNALED(status));
  EXPECT_EQ(WTERMSIG(status), SIGKILL);
}

// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
extern char **environ;

TEST(UtilsTest, AddCloseInheritedFdsFallbackClosesNonCloexecFdInChild) {
  std::array<int, 2> pipefd{};
  ASSERT_EQ(pipe(pipefd.data()), 0);
  linuxcampam::FileDescriptor read_fd(pipefd.at(0));
  linuxcampam::FileDescriptor write_fd(pipefd.at(1));
  ASSERT_GT(write_fd.get(), STDERR_FILENO);

  const int flags = fcntl(write_fd.get(), F_GETFD);
  ASSERT_GE(flags, 0);
  ASSERT_EQ(flags & FD_CLOEXEC, 0);

  TempScriptDir tmp("linuxcampam-closefrom-fallback");
  ASSERT_FALSE(tmp.dir.empty());
  const fs::path probe = tmp.writeScript(
      "check_fd.sh",
      "#!/bin/sh\n"
      "if [ -e \"/proc/$$/fd/$1\" ]; then\n"
      "  target=$(readlink \"/proc/$$/fd/$1\")\n"
      "  case \"$target\" in\n"
      "    pipe:*) exit 42 ;;\n"
      "  esac\n"
      "fi\n"
      "exit 0\n");

  linuxcampam::spawn::SpawnFileActionsGuard actions;
  ASSERT_TRUE(actions.init());
  ASSERT_EQ(linuxcampam::spawn::addCloseInheritedFdsFallback(
                actions.get(), STDERR_FILENO + 1),
            0);

  std::string probe_str = probe.string();
  std::string fd_arg = std::to_string(write_fd.get());
  std::array<char *, 3> argv = {probe_str.data(), fd_arg.data(), nullptr};
  pid_t pid = -1;
  ASSERT_EQ(posix_spawn(&pid, probe_str.c_str(), actions.get(), nullptr,
                        argv.data(), environ),
            0);
  ASSERT_GT(pid, 0);

  int status = 0;
  pid_t waited = -1;
  while ((waited = waitpid(pid, &status, 0)) < 0 && errno == EINTR) {}
  ASSERT_EQ(waited, pid);
  EXPECT_TRUE(WIFEXITED(status));
  EXPECT_EQ(WEXITSTATUS(status), 0);
}

// --- execute_command_spawn: runs the lock command of the config ---

TEST(UtilsTest, ExecuteCommandSpawnReturnsTheExitStatus) {
  TempScriptDir tmp("linuxcampam-spawn-status");
  ASSERT_FALSE(tmp.dir.empty());
  const fs::path ok = tmp.writeScript("ok", "#!/bin/sh\nexit 0\n");
  const fs::path seven = tmp.writeScript("seven", "#!/bin/sh\nexit 7\n");
  const fs::path killed = tmp.writeScript("killed", "#!/bin/sh\nkill -9 $$\n");

  EXPECT_EQ(linuxcampam::execute_command_spawn(ok.string()), 0);
  EXPECT_EQ(linuxcampam::execute_command_spawn(seven.string()), 7);
  // A command that ends by a signal has no exit status.
  EXPECT_EQ(linuxcampam::execute_command_spawn(killed.string()), -1);
  // The first word is looked up in PATH, as the lock command of a config is.
  EXPECT_EQ(linuxcampam::execute_command_spawn("true"), 0);
  EXPECT_NE(linuxcampam::execute_command_spawn(
                "/nonexistent/linuxcampam-lock-command"),
            0);
}

TEST(UtilsTest, ExecuteCommandSpawnSplitsArgumentsWithQuotesAndEscapes) {
  TempScriptDir tmp("linuxcampam-spawn-args");
  ASSERT_FALSE(tmp.dir.empty());
  const fs::path out = tmp.dir / "args.txt";
  const fs::path script = tmp.writeScript(
      "print_args",
      "#!/bin/sh\n"
      "for a in \"$@\"; do printf '%s\\n' \"$a\"; done > '" +
          out.string() + "'\n");

  const std::string command =
      script.string() +
      " plain 'two words' \"double quoted\" back\\ slash\ttab";
  ASSERT_EQ(linuxcampam::execute_command_spawn(command), 0);

  std::vector<std::string> lines;
  {
    std::ifstream in(out);
    std::string line;
    while (std::getline(in, line)) {
      lines.push_back(line);
    }
  }
  EXPECT_EQ(lines, (std::vector<std::string>{"plain", "two words",
                                             "double quoted", "back slash",
                                             "tab"}));
}

TEST(UtilsTest, ExecuteCommandSpawnRejectsMalformedCommandLines) {
  constexpr size_t kTooLong = 4097;
  EXPECT_EQ(linuxcampam::execute_command_spawn(""), -1);
  EXPECT_EQ(linuxcampam::execute_command_spawn("   "), -1);
  EXPECT_EQ(linuxcampam::execute_command_spawn("true 'unterminated"), -1);
  EXPECT_EQ(linuxcampam::execute_command_spawn("true \"unterminated"), -1);
  EXPECT_EQ(linuxcampam::execute_command_spawn("true \\"), -1);
  EXPECT_EQ(
      linuxcampam::execute_command_spawn(std::string("true ") + '\x01'), -1);
  EXPECT_EQ(linuxcampam::execute_command_spawn(std::string(kTooLong, 'a')),
            -1);
  EXPECT_EQ(linuxcampam::execute_command_spawn("true", 0), -1);
  EXPECT_EQ(linuxcampam::execute_command_spawn("true", -1), -1);
}

TEST(UtilsTest, SplitCommandLineGivesTheArgumentsOrNothing) {
  // The config loader asks this function about lock_command, so both must
  // agree with what execute_command_spawn() runs.
  const auto args = linuxcampam::splitCommandLine(
      "swaylock -f -c '00 00 00' \"a b\" c\\ d");
  ASSERT_TRUE(args.has_value());
  if (args.has_value()) {
    EXPECT_EQ(*args, (std::vector<std::string>{"swaylock", "-f", "-c",
                                               "00 00 00", "a b", "c d"}));
  }

  for (const char *bad :
       {"", "   ", "true 'unterminated", "true \"unterminated", "true \\"}) {
    EXPECT_FALSE(linuxcampam::splitCommandLine(bad).has_value()) << bad;
  }
}

TEST(UtilsTest, ExecuteCommandSpawnLeavesACommandRunningAtTheDeadline) {
  SubreaperGuard subreaper;
  if (!subreaper.active) {
    GTEST_SKIP() << "PR_SET_CHILD_SUBREAPER unavailable in this environment";
  }

  TempScriptDir tmp("linuxcampam-spawn-hang");
  ASSERT_FALSE(tmp.dir.empty());
  const fs::path pid_file = tmp.dir / "pids";
  // Like a screen locker that stays in the foreground, with a child.
  const fs::path hang_script = tmp.writeScript(
      "hang_command",
      "#!/bin/sh\n"
      "sleep 30 &\n"
      "echo \"$$ $!\" > '" +
          pid_file.string() +
          "'\n"
          "exec sleep 30\n");

  ProcessGroupKiller killer;
  const auto start = std::chrono::steady_clock::now();
  const int result = linuxcampam::execute_command_spawn(hang_script.string(),
                                                        kShortTimeoutMs);
  const auto elapsed = std::chrono::steady_clock::now() - start;

  // The caller is not kept waiting, and it can tell this from a failure.
  EXPECT_EQ(result, linuxcampam::COMMAND_STILL_RUNNING);
  EXPECT_LT(elapsed, kMaxTimeoutDuration);

  const std::vector<pid_t> pids = waitForPids(pid_file, 2);
  ASSERT_EQ(pids.size(), 2U);
  const pid_t leader = pids.at(0);
  const pid_t child = pids.at(1);
  ASSERT_GT(leader, 0);
  ASSERT_GT(child, 0);
  killer.leaders.push_back(leader);

  // Nothing was killed: a kill of the process group would end both.
  EXPECT_TRUE(childStillRuns(leader));
  EXPECT_EQ(kill(child, 0), 0);

  // The command ends later (here the test ends it). The next command
  // collects it, so no dead process stays behind.
  ASSERT_EQ(kill(-leader, SIGKILL), 0);
  ASSERT_TRUE(waitUntilEnded(leader));
  // Once it is collected, its ID may belong to another process.
  killer.leaders.clear();
  EXPECT_EQ(linuxcampam::execute_command_spawn("true"), 0);
  EXPECT_TRUE(isCollected(leader));

  // The child of the command now belongs to this process.
  int status = 0;
  pid_t reaped = 0;
  const auto until = std::chrono::steady_clock::now() + kChildWait;
  while (std::chrono::steady_clock::now() < until) {
    reaped = waitpid(child, &status, WNOHANG);
    if (reaped != 0) {
      break;
    }
    std::this_thread::sleep_for(kPollStep);
  }
  EXPECT_EQ(reaped, child);
}

TEST(UtilsTest, ExecuteCommandSpawnEndsOnlyTheNewestOfTooManyCommands) {
  constexpr int kTinyTimeoutMs = 20;
  TempScriptDir tmp("linuxcampam-spawn-many");
  ASSERT_FALSE(tmp.dir.empty());

  // Writes its process ID and then stays, like a locker in the foreground.
  const auto hang_script = [&tmp](const std::string &name,
                                  const fs::path &pid_file) {
    return tmp.writeScript(name, "#!/bin/sh\n"
                                 "echo $$ > '" +
                                     pid_file.string() +
                                     "'\n"
                                     "exec sleep 30\n");
  };

  ProcessGroupKiller killer;
  for (size_t i = 0; i < linuxcampam::MAX_RUNNING_COMMANDS; ++i) {
    const fs::path pid_file = tmp.dir / ("pid" + std::to_string(i));
    const fs::path script = hang_script("hang" + std::to_string(i), pid_file);
    ASSERT_EQ(
        linuxcampam::execute_command_spawn(script.string(), kTinyTimeoutMs),
        linuxcampam::COMMAND_STILL_RUNNING);
    const std::vector<pid_t> written = waitForPids(pid_file, 1);
    ASSERT_EQ(written.size(), 1U);
    ASSERT_GT(written.front(), 0);
    killer.leaders.push_back(written.front());
  }
  const std::vector<pid_t> pids = killer.leaders;

  // One more than allowed. It gets its deadline and is then ended, as every
  // command was before. The deadline is long enough for it to write its ID.
  const fs::path extra_pid_file = tmp.dir / "pid_extra";
  const fs::path extra = hang_script("hang_extra", extra_pid_file);
  EXPECT_EQ(linuxcampam::execute_command_spawn(extra.string(), kShortTimeoutMs),
            -1);
  const std::vector<pid_t> extra_pid = waitForPids(extra_pid_file, 1);
  // Without an ID it was ended before it could write one.
  if (!extra_pid.empty()) {
    EXPECT_TRUE(isCollected(extra_pid.front()));
  }

  // None of the older ones was touched: one of them may hold the screen.
  for (size_t i = 0; i < pids.size(); ++i) {
    EXPECT_TRUE(childStillRuns(pids.at(i))) << "command " << i;
  }

  // The test ends them. The next command collects them all.
  for (const pid_t pid : pids) {
    (void)kill(-pid, SIGKILL);
  }
  for (size_t i = 0; i < pids.size(); ++i) {
    EXPECT_TRUE(waitUntilEnded(pids.at(i))) << "command " << i;
  }
  // Once they are collected, their IDs may belong to other processes.
  killer.leaders.clear();
  EXPECT_EQ(linuxcampam::execute_command_spawn("true"), 0);
  for (size_t i = 0; i < pids.size(); ++i) {
    EXPECT_TRUE(isCollected(pids.at(i))) << "command " << i;
  }
}

TEST(UtilsTest, ExecuteCommandSpawnGivesTheCommandNoInheritedDescriptors) {
  std::array<int, 2> pipefd{};
  ASSERT_EQ(pipe(pipefd.data()), 0);
  linuxcampam::FileDescriptor read_fd(pipefd.at(0));
  linuxcampam::FileDescriptor write_fd(pipefd.at(1));
  ASSERT_GT(write_fd.get(), STDERR_FILENO);

  const int flags = fcntl(write_fd.get(), F_GETFD);
  ASSERT_GE(flags, 0);
  ASSERT_EQ(flags & FD_CLOEXEC, 0);

  TempScriptDir tmp("linuxcampam-spawn-fds");
  ASSERT_FALSE(tmp.dir.empty());
  // Exit 42: the pipe of the caller is still open. Exit 43: stdin, stdout or
  // stderr is not /dev/null.
  const fs::path probe = tmp.writeScript(
      "check_fds.sh",
      "#!/bin/sh\n"
      "if [ -p \"/proc/$$/fd/$1\" ]; then\n"
      "  exit 42\n"
      "fi\n"
      "for fd in 0 1 2; do\n"
      "  [ \"/proc/$$/fd/$fd\" -ef /dev/null ] || exit 43\n"
      "done\n"
      "exit 0\n");

  EXPECT_EQ(linuxcampam::execute_command_spawn(
                probe.string() + " " + std::to_string(write_fd.get())),
            0);
}
