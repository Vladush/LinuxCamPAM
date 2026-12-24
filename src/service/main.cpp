
#include "auth_engine.hpp"
#include "deadline_worker.hpp"
#include "presence_actions.hpp"
#include "constants.hpp"
#include "ipc_protocol.hpp"
#include "json.hpp"
#include "logger.hpp"
#include "HardwareManager.hpp"
#include "SensorFactory.hpp"
#include "PresenceTripwire.hpp"
#include "VirtualKeyboard.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <sys/prctl.h>
#include <optional>
#include <string>
#include <pwd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unordered_map>
#include <unistd.h>
#include <vector>

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace {
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
std::atomic<bool> g_running(true);
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
std::atomic<bool> g_proximity_present(true); // Default to true so auth works if sensor is disabled

constexpr int SOCKET_PERMS = 0666; // File permissions for the UNIX socket (world-readable/writable)
constexpr int BACKLOG = 32;
constexpr int kClientReadTimeoutMs = 100;
constexpr int kClientWriteTimeoutMs = 2000;
constexpr int kWorkerIpcTimeoutMs = 2000;
constexpr int kWorkerPollIntervalMs = 1000;
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
std::string g_ir_emitter_version;

// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
std::mutex g_rate_mutex;
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
std::unordered_map<uid_t, std::chrono::steady_clock::time_point> g_last_request;
constexpr auto kMinRequestGap = std::chrono::milliseconds(250);

bool allowRequest(uid_t uid) {
  if (uid == 0) return true;
  std::scoped_lock lock(g_rate_mutex);
  const auto now = std::chrono::steady_clock::now();
  auto &last = g_last_request[uid];
  if (last.time_since_epoch().count() != 0 && now - last < kMinRequestGap) {
    return false;
  }
  last = now;
  return true;
}

std::string sanitizeForLog(std::string_view input) {
  std::string sanitized;
  sanitized.reserve(input.size());
  for (char c : input) {
    const auto uc = static_cast<unsigned char>(c);
    sanitized += (std::iscntrl(uc) != 0) ? '?' : c;
  }
  return sanitized;
}

std::string joinTailArgs(const std::vector<std::string> &args, size_t start_idx,
                         std::string_view fallback = "") {
  if (start_idx >= args.size()) {
    return std::string(fallback);
  }
  std::string joined = args.at(start_idx);
  for (size_t i = start_idx + 1; i < args.size(); ++i) {
    joined += ' ';
    joined += args.at(i);
  }
  return joined;
}
} // namespace

static_assert(std::atomic<bool>::is_always_lock_free,
              "Signal handler requires lock-free atomic stores");

void signal_handler(int) noexcept {
  g_running.store(false, std::memory_order_relaxed);
}

void handle_client(int fd, AuthEngine &engine) {
  linuxcampam::FileDescriptor client_fd(fd);
  std::string request;
  if (!linuxcampam::protocol::recv_message(client_fd.get(), request,
                                           kClientReadTimeoutMs)) {
    return;
  }

  log_debug("Received Request: " + sanitizeForLog(request));

  struct ucred cred{};
  socklen_t len = sizeof(struct ucred);
  if (getsockopt(client_fd.get(), SOL_SOCKET, SO_PEERCRED, &cred, &len) == -1) {
    log_error("Failed to retrieve peer credentials.");
    return;
  }

  // Protocol: COMMAND argument via ipc_protocol.hpp
  // e.g. AUTH_REQUEST john | ADD_USER john | TRAIN_USER john default |
  // TEST_AUTH

  std::string response = "ERROR Unknown Command";
  using namespace linuxcampam::protocol;
  std::string cmd = "UNKNOWN";

  try {
    Request req = Request::deserialize(request);
    cmd = commandToString(req.cmd);
    log_debug("Command: " + commandToString(req.cmd));

    auto check_permission = [&](const std::string& target_user) -> bool {
      if (cred.uid == 0) return true; // root always allowed
      auto target_uid = linuxcampam::getUidForUsername(target_user);
      if (!target_uid) return false; // invalid user
      return cred.uid == *target_uid;
    };

    if (req.cmd != Command::GET_VERSION &&
        req.cmd != Command::GET_LOG_LEVEL && !allowRequest(cred.uid)) {
      response = "ERROR Rate limited";
      req.cmd = Command::UNKNOWN;
    }

    // Adding or refining an embedding creates a new credential for the
    // account, so it needs the same privilege as setting one: root. A matching
    // UID alone would let anyone at an unlocked session enroll their own face
    // and then pass face-authenticated sudo.
    auto check_enroll_permission = [&]() -> bool { return cred.uid == 0; };

    // Command Dispatch
    switch (req.cmd) {
    case Command::AUTH_REQUEST: {
      if (req.args.empty())
        break;
      if (!check_permission(req.args.front())) {
        // Enforce SO_PEERCRED validation. Unprivileged cross-user requests are dropped
        // to prevent local DoS attacks from tying up the camera hardware.
        response = "AUTH_FAIL";
        break;
      }

      if (engine.getConfig().proximity_enforce && !g_proximity_present.load()) {
        response = "AUTH_FAIL: Proximity sensor reports no human present";
        log_warn("Authentication rejected by proximity sensor enforcement.");
        break;
      }

      bool success = engine.verifyUser(req.args.front());
      response = success ? "AUTH_SUCCESS" : "AUTH_FAIL";
      break;
    }
    case Command::ADD_USER: {
      if (req.args.empty())
        break;
      if (!check_enroll_permission()) {
        response = "ERROR Permission Denied";
        break;
      }
      auto Result = engine.enrollUser(req.args.front());
      response =
          Result.first ? "ENROLL_SUCCESS" : ("ENROLL_FAIL " + Result.second);
      break;
    }
    case Command::TRAIN_USER: {
      if (req.args.empty())
        break;
      if (!check_enroll_permission()) {
        response = "ERROR Permission Denied";
        break;
      }
      const std::string label = joinTailArgs(req.args, 1, "default");
      bool success = engine.trainUser(req.args.front(), label, false);
      response = success ? "TRAIN_SUCCESS" : "TRAIN_FAIL";
      break;
    }
    case Command::GET_VERSION: {
      std::string ir_append =
          g_ir_emitter_version.empty()
              ? ""
              : " (IR Emitter: " + g_ir_emitter_version + ")";
#ifdef LINUXCAMPAM_VERSION
      response = std::string(LINUXCAMPAM_VERSION) + ir_append;
#else
      response = "Unknown" + ir_append;
#endif
      break;
    }
    case Command::TEST_AUTH: {
      std::string user = req.args.empty() ? "" : req.args.front();
      if (!user.empty()) {
        if (!check_permission(user)) {
          response = "ERROR Permission Denied";
          break;
        }
        log_info("Testing Auth for user: " + user);
        AuthResult result = engine.verifyUserWithDetails(user);
        std::string hw_status = "HW_OK";
        std::string auth_status =
            result.success ? "AUTH_SUCCESS" : ("AUTH_FAIL: " + result.reason);
        response = hw_status + " | " + auth_status;
      } else if (cred.uid == 0) {
        bool hw_success = engine.testCameraAndAuth();
        response = hw_success ? "HW_OK" : "HW_FAIL";
      } else {
        response = "ERROR Permission Denied";
      }
      break;
    }
    case Command::SET_LABEL: {
      if (req.args.size() < 2) {
        response = "ERROR Missing user or label";
      } else {
        // Labeling commits the pending capture from ADD_USER into a live embedding.
        if (!check_enroll_permission()) {
          response = "ERROR Permission Denied";
          break;
        }
        const std::string label = joinTailArgs(req.args, 1);
        bool success = engine.setLabel(req.args.front(), label);
        response = success ? "LABEL_SET" : "LABEL_FAIL";
      }
      break;
    }
    case Command::TRAIN_NEW: {
      if (req.args.empty()) {
        response = "ERROR Missing user";
      } else {
        if (!check_enroll_permission()) {
          response = "ERROR Permission Denied";
          break;
        }
        const std::string label = joinTailArgs(req.args, 1, "default");
        bool success = engine.trainUser(req.args.front(), label, true);
        response = success ? "TRAIN_SUCCESS" : "TRAIN_FAIL";
      }
      break;
    }

    case Command::LIST_EMBEDDINGS: {
      if (req.args.empty()) {
        response = "ERROR Missing user";
      } else {
        if (!check_permission(req.args.front())) {
          response = "ERROR Permission Denied";
          break;
        }
        auto labels = engine.listEmbeddings(req.args.front());
        if (labels.empty()) {
          response = "No embeddings found";
        } else {
          response = "Labels:";
          for (const auto &l : labels) {
            response += " " + l;
          }
        }
      }
      break;
    }
    case Command::REMOVE_EMBEDDING: {
      if (req.args.size() < 2) {
        response = "ERROR Missing user or label";
      } else {
        if (!check_permission(req.args.front())) {
          response = "ERROR Permission Denied";
          break;
        }
        const std::string label = joinTailArgs(req.args, 1);
        bool success = engine.removeEmbedding(req.args.front(), label);
        response = success ? "REMOVED" : "REMOVE_FAIL";
      }
      break;
    }
    case Command::GET_CONFIG: {
      if (cred.uid != 0) {
        response = "ERROR Permission Denied";
        break;
      }
      response = engine.getConfigString();
      break;
    }
    case Command::SET_LOG_LEVEL: {
      if (req.args.empty())
        break;
      if (cred.uid != 0) {
        response = "ERROR Permission Denied";
        break;
      }
      std::string levelStr = req.args.front();
      if (levelStr == "DEBUG") {
        Logger::setLevel(LogLevel::DEBUG);
        response = "LOG_LEVEL_DEBUG";
        log_info("Log level set to DEBUG via socket.");
      } else if (levelStr == "INFO") {
        Logger::setLevel(LogLevel::INFO);
        response = "LOG_LEVEL_INFO";
        log_info("Log level set to INFO via socket.");
      } else {
        response = "ERROR Invalid Log Level";
      }
      break;
    }
    case Command::GET_LOG_LEVEL: {
      auto lvl = Logger::getLevel();
      if (lvl == LogLevel::DEBUG)
        response = "DEBUG";
      else if (lvl == LogLevel::INFO)
        response = "INFO";
      else if (lvl == LogLevel::WARN)
        response = "WARN";
      else
        response = "ERROR";
      break;
    }
    default: {
      // response already set to unknown
      break;
    }
    }
  } catch (const std::exception &e) {
    log_error("Exception handling " + cmd + ": " + e.what());
    response = "ERROR Exception";
  } catch (...) {
    log_error("Unknown exception handling " + cmd);
    response = "ERROR Unknown Exception";
  }

  linuxcampam::protocol::send_message(client_fd.get(), response,
                                      kClientWriteTimeoutMs);
}

static void configure_logging(const Configuration &config) {
  if (config.log_level == "debug") {
    Logger::setLevel(LogLevel::DEBUG);
  } else if (config.log_level == "info") {
    Logger::setLevel(LogLevel::INFO);
  } else if (config.log_level == "warn" || config.log_level == "warning") {
    Logger::setLevel(LogLevel::WARN);
  } else if (config.log_level == "error") {
    Logger::setLevel(LogLevel::ERROR);
  }

  if (!config.log_file.empty()) {
    Logger::setLogFile(config.log_file);
  }

  // Syslog is enabled early to capture hardware initialization logs
  Logger::enableSyslog("linuxcampamd");
}

// Private worker entry point. Exec, rather than fork-and-run, avoids inherited
// OpenCV/HID thread locks. The supervisor owns the authentication deadline.
static int verification_worker(const char *config_path, std::string_view supervisor) {
  if (std::to_string(getppid()) != supervisor || prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 ||
      std::to_string(getppid()) != supervisor) return 1;
  if (fcntl(DeadlineWorker::CHANNEL_FD, F_SETFD, FD_CLOEXEC) < 0) return 1;
  AuthEngine engine;
  if (!engine.init(config_path, false)) return 1;
  configure_logging(engine.getConfig());
  for (;;) {
    pollfd pfd{DeadlineWorker::CHANNEL_FD, POLLIN, 0};
    int ready = poll(&pfd, 1, kWorkerPollIntervalMs);
    if (ready < 0 && errno == EINTR) continue;
    if (ready < 0) return 1;
    if (ready == 0) { (void)engine.performMaintenance(); continue; }
    std::string request;
    if (!linuxcampam::protocol::recv_message(DeadlineWorker::CHANNEL_FD, request, kWorkerIpcTimeoutMs)) return 0;
    try {
      auto data = json::parse(request);
      const auto user = data.at("user").get<std::string>();
      const bool diagnostic = data.at("diagnostic").get<bool>();
      const int raw_level = data.at("log_level").get<int>();
      if (raw_level < static_cast<int>(LogLevel::DEBUG) ||
          raw_level > static_cast<int>(LogLevel::ERROR)) {
        return 1;
      }
      Logger::setLevel(static_cast<LogLevel>(raw_level));
      // Return the reason for normal requests too. The supervisor decides from
      // it which failures count toward the lockout, and its counter is the one
      // that survives a restart of this worker.
      const AuthResult result = engine.verifyUserWithDetails(user, diagnostic);
      json response = {{"success", result.success}, {"reason", result.reason}, {"score", result.best_score}};
      if (!linuxcampam::protocol::send_message(DeadlineWorker::CHANNEL_FD, response.dump(), kWorkerIpcTimeoutMs)) return 0;
    } catch (const std::exception &error) {
      log_error(std::string("Verification worker failed: ") + error.what());
      return 1;
    }
  }
}

int main(int argc, const char *const argv[]) {
  if (argc == 4 && std::string_view(argv[1]) == "--verification-worker")
    return verification_worker(argv[2], argv[3]);
  (void)signal(SIGINT, signal_handler);
  (void)signal(SIGTERM, signal_handler);

  // Parse args
  for (int i = 1; i < argc; ++i) {
    std::string arg = argv[i];
    if (arg == "--debug" || arg == "-d") {
      Logger::setLevel(LogLevel::DEBUG);
      log_debug("Debug logging enabled via command line.");
    }
  }

  // Ensure run directory exists.
  const std::string socket_path = linuxcampam::SOCKET_PATH;
  fs::path p(socket_path);
  std::error_code ec;
  if (p.has_parent_path()) {
    fs::create_directories(p.parent_path(), ec);
    if (ec) {
      log_error("Failed to create socket directory '" +
                p.parent_path().string() + "': " + ec.message());
      return 1;
    }
    const auto dir_status = fs::status(p.parent_path(), ec);
    if (ec || !fs::is_directory(dir_status)) {
      log_error("Socket directory is not usable: " + ec.message());
      return 1;
    }
    if (geteuid() == 0 &&
        (dir_status.permissions() & fs::perms::others_write) !=
            fs::perms::none) {
      log_error("Socket directory must not be world-writable");
      return 1;
    }
  }

  // Config path. Do not fall back to a CWD-relative file when running as root.
  std::string config_path = linuxcampam::CONFIG_PATH;
  if (!fs::exists(config_path, ec) && !ec && geteuid() != 0) {
    config_path = "config.ini";
  }

  log_info("Starting LinuxCamPAM Service...");
  log_info("Loading Config: " + config_path);

  // OpenCL cache is wiped to prevent system hangs caused by stale kernels following Mesa updates.
  fs::path home = "/root";
  if (auto user_home = linuxcampam::getHomeDir(getuid())) {
    home = *user_home;
  }
  const fs::path opencv_cache = home / ".cache" / "opencv";
  if (fs::exists(opencv_cache, ec) && !ec) {
    fs::remove_all(opencv_cache, ec);
    if (ec) {
      log_debug("OpenCL cache cleanup failed: " + ec.message());
    } else {
      log_debug("Cleared OpenCL cache");
    }
  }

  const fs::path self_exe = fs::read_symlink("/proc/self/exe", ec);
  if (ec || self_exe.empty()) {
    log_error("Failed to resolve /proc/self/exe: " + ec.message());
    return 1;
  }
  const fs::path absolute_config = fs::absolute(config_path, ec);
  if (ec) {
    log_error("Failed to resolve config path: " + ec.message());
    return 1;
  }
  DeadlineWorker verification(
      {self_exe.string(), "--verification-worker", absolute_config.string(),
       std::to_string(getpid())});
  AuthEngine engine;
  // Initialize Engine
  if (!engine.init(config_path, false)) {
    log_error("AuthEngine init failed, shutting down.");
    return 1;
  }

  // Apply log settings from config
  const auto &cfg = engine.getConfig();
  g_ir_emitter_version =
      linuxcampam::getIREmitterVersion(cfg.ir_emitter_path.string());
  std::atomic<int> active_client{-1};
  engine.setVerificationRunner([&](std::string_view user, bool diagnostic) -> AuthResult {
    json request = {{"user", user}, {"diagnostic", diagnostic},
                    {"log_level", static_cast<int>(Logger::getLevel())}};
    auto response = verification.request(request.dump(),
                                         std::chrono::milliseconds(cfg.timeout_ms),
                                         active_client.load());
    if (!response) return {false, "Verification timeout or worker failure", 0.0f};
    auto result = json::parse(*response);
    // Recheck enforcement: a sensor failure during capture must revoke success too.
    if (cfg.proximity_enforce && !g_proximity_present.load())
      return {false, "Proximity sensor reports no human present", 0.0f};
    return {result.at("success").get<bool>(), result.at("reason").get<std::string>(),
            result.at("score").get<float>()};
  });
  configure_logging(cfg);

  // Fail-secure: if proximity is enforced, do not assume presence before sensor initializes
  if (cfg.proximity_enforce) {
    g_proximity_present.store(false);
  }

  // Proximity Sensor Integration Lifecycle
  // Declare VirtualKeyboard first so it outlives tripwire.
  // This ensures the polling thread is fully joined before the fd is closed.
  VirtualKeyboard vkb;
  PresenceActions presence_actions(cfg, [&] {
    if (!vkb.emit_wakeup()) log_warn("Failed to emit wake event via VirtualKeyboard");
  }, [&] {
    log_info("Walk-away deadline reached, locking screen...");
    const int status = linuxcampam::execute_command_spawn(cfg.lock_command);
    if (status != 0) log_warn("Lock command failed: " + std::to_string(status));
  });
  std::optional<HardwareManager> hw_manager;
  SensorFactory sensor_factory;
  PresenceTripwire tripwire(sensor_factory);
  ScopedWorker proximity_init_worker;

  if (cfg.proximity_sensor == Configuration::ProximitySensorMode::AUTO || cfg.proximity_sensor == Configuration::ProximitySensorMode::ENABLED) {
    proximity_init_worker = ScopedWorker([&cfg, &hw_manager, &tripwire, &presence_actions]() {
      try {
        std::string hw_id = cfg.proximity_sensor_id;
        std::string i2c_addr;
        std::error_code ec;

        std::string expected_path = "/sys/bus/acpi/devices/" + hw_id + ":00/physical_node";
        if (fs::exists(expected_path, ec)) {
          auto target = fs::read_symlink(expected_path, ec);
          if (!ec) {
            i2c_addr = target.filename().string();
          }
        }

        if (i2c_addr.empty()) {
          for (const auto& entry : fs::directory_iterator("/sys/bus/acpi/devices/", ec)) {
            if (entry.path().filename().string().find(hw_id) != std::string::npos) {
              if (auto phys = entry.path() / "physical_node"; fs::exists(phys, ec)) {
                auto target = fs::read_symlink(phys, ec);
                if (!ec) {
                  i2c_addr = target.filename().string();
                  break;
                }
              }
            }
          }
        }

        if (!i2c_addr.empty()) {
          hw_manager.emplace(i2c_addr);
          if (hw_manager->seize_sensor()) {
            if (std::optional<std::string> hidraw_node = hw_manager->get_hidraw_node(); hidraw_node) {
              if (!tripwire.start(*hidraw_node, HardwareId(hw_id), [&presence_actions](bool present, int confidence) {
                g_proximity_present.store(present);
                presence_actions.observe(present, confidence);
              })) {
                log_warn("Failed to start PresenceTripwire.");
              } else {
                log_info("Proximity sensor started successfully on " + *hidraw_node);
              }
            } else if (cfg.proximity_sensor == Configuration::ProximitySensorMode::ENABLED) {
              log_warn("Proximity sensor set to enabled, but hidraw node could not be resolved.");
            }
          } else {
            log_warn("Failed to seize hardware sensor.");
          }
        } else if (cfg.proximity_sensor == Configuration::ProximitySensorMode::ENABLED) {
          log_warn("Proximity sensor set to enabled, but hardware node was not found.");
        }
      } catch (const std::exception &e) {
        log_warn("Proximity sensor initialization failed: " + std::string(e.what()));
      } catch (...) {
        log_warn("Proximity sensor initialization failed with unknown error.");
      }
    });
  }

  // Socket Setup
  linuxcampam::FileDescriptor server_fd(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
  struct sockaddr_un address = {};

  if (!server_fd.isValid()) {
    perror("socket failed");
    return 1;
  }

  address.sun_family = AF_UNIX;
  if (socket_path.size() >= sizeof(address.sun_path)) {
    log_error("Socket path is too long");
    return 1;
  }
  // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-array-to-pointer-decay)
  std::memcpy(address.sun_path, socket_path.data(), socket_path.size());
  // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index)
  address.sun_path[socket_path.size()] = '\0';

  (void)unlink(socket_path.c_str()); // Remove old socket
  // NOLINTBEGIN(cppcoreguidelines-pro-type-reinterpret-cast)
  if (bind(server_fd.get(), reinterpret_cast<struct sockaddr *>(&address),
           sizeof(address)) < 0) {
    // NOLINTEND(cppcoreguidelines-pro-type-reinterpret-cast)
    perror("bind failed");
    return 1;
  }

  if (chmod(socket_path.c_str(), SOCKET_PERMS) != 0) {
    log_error("Failed to chmod socket: " + std::string(std::strerror(errno)));
    return 1;
  }

  if (listen(server_fd.get(), BACKLOG) < 0) {
    perror("listen");
    return 1;
  }

  log_info("Listening on " + socket_path);

  while (g_running) {
    pollfd server_poll{server_fd.get(), POLLIN, 0};
    const int activity = poll(&server_poll, 1, 1000);
    if (activity < 0) {
      if (errno == EINTR) continue;
      log_error("poll failed: " + std::string(std::strerror(errno)));
      break;
    }

    if (g_running && activity > 0 && (server_poll.revents & POLLIN) != 0) {
      int new_socket = -1;
      socklen_t addrlen = sizeof(address);
      // NOLINTBEGIN(cppcoreguidelines-pro-type-reinterpret-cast)
      new_socket =
          accept4(server_fd.get(), reinterpret_cast<struct sockaddr *>(&address),
                  &addrlen, SOCK_CLOEXEC);
      // NOLINTEND(cppcoreguidelines-pro-type-reinterpret-cast)
      if (new_socket >= 0) {
        // Blocking execution is utilized; the camera enforces single-access exclusively.
        active_client.store(new_socket);
        handle_client(new_socket, engine);
        active_client.store(-1);
      }
    }

    // Always evaluate maintenance and walk-away lock timeout regardless of socket activity
    (void)engine.performMaintenance();
  }

  proximity_init_worker.join();
  tripwire.stop();
  // hw_manager will automatically release the sensor upon destruction

  (void)unlink(socket_path.c_str());
  log_info("Stopped.");
  return 0;
}
