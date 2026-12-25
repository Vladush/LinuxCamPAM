#include "service/utils.hpp"
#include "../src/common/spawn_guards.hpp"
#include <array>
#include <chrono>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <signal.h>
#include <spawn.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace fs = std::filesystem;

namespace {

constexpr int kShortTimeoutMs = 150;
constexpr auto kMaxTimeoutDuration = std::chrono::milliseconds(800);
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
          "wait\n");

  const auto start = std::chrono::steady_clock::now();
  const std::string ver =
      linuxcampam::getIREmitterVersion(hang_script.string(), kShortTimeoutMs);
  const auto elapsed = std::chrono::steady_clock::now() - start;

  EXPECT_TRUE(ver.empty());
  EXPECT_LT(elapsed, kMaxTimeoutDuration);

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

TEST(UtilsTest, ExecuteCommandSpawnKillsTheProcessGroupAtTheDeadline) {
  SubreaperGuard subreaper;
  if (!subreaper.active) {
    GTEST_SKIP() << "PR_SET_CHILD_SUBREAPER unavailable in this environment";
  }

  TempScriptDir tmp("linuxcampam-spawn-hang");
  ASSERT_FALSE(tmp.dir.empty());
  const fs::path pid_file = tmp.dir / "grandchild.pid";
  const fs::path hang_script = tmp.writeScript(
      "hang_command",
      "#!/bin/sh\n"
      "sleep 30 &\n"
      "echo $! > '" +
          pid_file.string() +
          "'\n"
          "wait\n");

  const auto start = std::chrono::steady_clock::now();
  const int result = linuxcampam::execute_command_spawn(hang_script.string(),
                                                        kShortTimeoutMs);
  const auto elapsed = std::chrono::steady_clock::now() - start;

  EXPECT_EQ(result, -1);
  EXPECT_LT(elapsed, kMaxTimeoutDuration);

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
