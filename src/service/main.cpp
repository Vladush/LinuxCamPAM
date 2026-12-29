
#include "auth_engine.hpp"
#include "deadline_worker.hpp"
#include "presence_actions.hpp"
#include "constants.hpp"
#include "ipc_protocol.hpp"
#include "json.hpp"
#include "logger.hpp"
#include "pending_clients.hpp"
#include "request_handler.hpp"
#include "../pam/pam_config.hpp"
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
#include <iostream>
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
#include <utility>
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
constexpr int kClientWriteTimeoutMs = 2000;
constexpr int kWorkerIpcTimeoutMs = 2000;
constexpr int kWorkerPollIntervalMs = 1000;

std::string sanitizeForLog(std::string_view input) {
  std::string sanitized;
  sanitized.reserve(input.size());
  for (char c : input) {
    const auto uc = static_cast<unsigned char>(c);
    sanitized += (std::iscntrl(uc) != 0) ? '?' : c;
  }
  return sanitized;
}

// A warning, not a refusal: a typo must not turn face login off. But it can
// leave a weaker default in force, so it must be seen.
std::string unusedSettingMessage(const std::string &name) {
  return "The setting " + name +
         " in the configuration is not used. Its name is unknown, or another"
         " setting takes its place.";
}

// Writes how many clients were dropped for one reason. Any local user can
// cause these on purpose, so each reason has its own throttle.
void reportDroppedClients(linuxcampam::EventLogThrottle &throttle,
                          std::size_t events,
                          linuxcampam::EventLogThrottle::Clock::time_point now,
                          std::string_view what) {
  const std::size_t count = throttle.take(events, now);
  if (count > 0) {
    log_warn(std::to_string(count) + std::string(what));
  }
}
} // namespace

static_assert(std::atomic<bool>::is_always_lock_free,
              "Signal handler requires lock-free atomic stores");

void signal_handler(int) noexcept {
  g_running.store(false, std::memory_order_relaxed);
}

// Serves one request. It was read completely, and the UID of the client was
// taken, before this call: nothing here waits for the client to send.
void handle_client(const linuxcampam::FileDescriptor &client_fd, uid_t uid,
                   const std::string &request, AuthEngine &engine,
                   linuxcampam::RequestContext &context) {
  log_debug("Received Request: " + sanitizeForLog(request));

  const std::string response =
      linuxcampam::handleRequest(request, uid, engine, context);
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
  // The supervisor ends this process by its process group. Keep the IR
  // emitter in that group, so it cannot outlive a timed-out verification.
  engine.setHelpersShareProcessGroup(true);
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
      const bool diagnostic = data.value("diagnostic", false);
      const int raw_level = data.at("log_level").get<int>();
      if (raw_level < static_cast<int>(LogLevel::DEBUG) ||
          raw_level > static_cast<int>(LogLevel::ERROR)) {
        return 1;
      }
      Logger::setLevel(static_cast<LogLevel>(raw_level));
      // What was there before this worker started. Its own search leaves out a
      // camera that is absent.
      engine.noteSeenCameras(
          data.at("seen_cameras").get<std::vector<std::string>>());
      // Return the reason for normal requests too. The supervisor decides from
      // it which failures count toward the lockout, and its counter is the one
      // that survives a restart of this worker.
      // A request with a job is an enrollment, a training or a camera test.
      const AuthResult result =
          data.contains("job")
              ? engine.runJob(data.at("job").get<std::string>(), user,
                              data.at("label").get<std::string>())
              : engine.verifyUserWithDetails(user, diagnostic);
      // The provider goes along, because only this process loads the models
      // for verification; show-config of the supervisor prints it.
      json response = {{"success", result.success}, {"reason", result.reason}, {"score", result.best_score},
                       {"provider", engine.getActiveProvider()},
                       {"seen_cameras", engine.seenCameraTypes()}};
      if (!linuxcampam::protocol::send_message(DeadlineWorker::CHANNEL_FD, response.dump(), kWorkerIpcTimeoutMs)) return 0;
    } catch (const std::exception &error) {
      log_error(std::string("Verification worker failed: ") + error.what());
      return 1;
    }
  }
}

// Loads the configuration as the daemon does at start, and as the PAM module
// does at a login, and says whether both accept it; the reason for a refusal
// goes to standard error. The package scripts call this after an upgrade.
// Without it a refused configuration shows only as a service that does not
// start, or as logins that quietly fall back to the password.
static int check_config(const char *config_path) {
  std::error_code ec;
  const bool missing = !fs::exists(config_path, ec) && !ec;

  Configuration config;
  bool accepted = config.load(config_path);
  // The PAM module has a loader of its own, and it refuses some values that
  // the daemon never reads.
  try {
    (void)load_pam_config(config_path);
  } catch (const std::exception &error) {
    std::cerr << "Configuration error (PAM module): " << error.what() << '\n';
    accepted = false;
  }

  if (!accepted) {
    std::cerr << "Configuration refused: " << config_path << '\n';
    return 1;
  }
  // Not a refusal, but worth a line: a screen locker runs the PAM module as
  // the user, and that process must be able to read the file too.
  struct stat st {};
  if (!missing && ::stat(config_path, &st) == 0 &&
      (st.st_mode & S_IROTH) == 0) {
    std::cerr << "Warning: " << config_path
              << " is not readable for other users. It must have mode 0644: a"
                 " screen locker runs the PAM module as the user and cannot use"
                 " face authentication otherwise."
              << '\n';
  }
  for (const auto &name : config.unused_settings) {
    std::cerr << "Warning: " << unusedSettingMessage(name) << '\n';
  }
  if (missing) {
    std::cout << "Configuration not found: " << config_path
              << " (the defaults are used)" << '\n';
  } else {
    std::cout << "Configuration accepted: " << config_path << '\n';
  }
  return 0;
}

int main(int argc, const char *const argv[]) {
  if (argc == 4 && std::string_view(argv[1]) == "--verification-worker")
    return verification_worker(argv[2], argv[3]);
  if (argc >= 2 && std::string_view(argv[1]) == "--check-config")
    return check_config(argc >= 3 ? argv[2] : linuxcampam::CONFIG_PATH);
  // What the automatic search sees, for linuxcampam-setup-config. No socket,
  // no models, no configuration. With this as the first argument the service
  // never starts.
  if (argc >= 2 && std::string_view(argv[1]) == "--list-cameras") {
    if (argc > 2) {
      // linuxcampam-setup-config looks for the name of the option in the file
      // of the daemon before it uses it. This message keeps the name there: a
      // build can leave out a text that is only compared.
      std::cerr << "Usage: linuxcampamd --list-cameras" << '\n';
      return 1;
    }
    std::cout << linuxcampam::describeCameras();
    return 0;
  }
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
  linuxcampam::RequestContext request_context;
  request_context.human_present = [] { return g_proximity_present.load(); };
  request_context.ir_emitter_version =
      linuxcampam::getIREmitterVersion(cfg.ir_emitter_path.string());
  std::atomic<int> active_client{-1};
  engine.setVerificationRunner([&](std::string_view user, bool diagnostic) -> AuthResult {
    const auto deadline = std::chrono::milliseconds(cfg.timeout_ms);
    const auto started = std::chrono::steady_clock::now();
    auto response =
        verification.request(engine.makeWorkerRequest(user, diagnostic),
                             deadline, active_client.load());
    if (!response) {
      // A client that went away gets a reason of its own. Early (Ctrl-C at
      // sudo) it is not a failed capture and starts no pause for the user;
      // late in the deadline it counts like a timeout.
      pollfd client{active_client.load(), POLLRDHUP, 0};
      if (client.fd >= 0 && poll(&client, 1, 0) > 0 && client.revents != 0) {
        const auto elapsed =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - started);
        return {false, clientGoneReason(elapsed, deadline), 0.0f};
      }
      return {false, "Verification timeout or worker failure", 0.0f};
    }
    AuthResult result;
    try {
      result = engine.readWorkerReply(*response);
    } catch (const std::exception &error) {
      log_error(std::string("Malformed verification worker reply: ") +
                error.what());
      return {false, "Verification timeout or worker failure", 0.0f};
    }
    // Recheck enforcement: a sensor failure during capture must revoke success too.
    if (cfg.proximity_enforce && !g_proximity_present.load())
      return {false, "Proximity sensor reports no human present", 0.0f};
    return result;
  });
  // Enrollment, training and the camera test use the same worker, with a
  // longer deadline. One request is served at a time, so face login waits
  // meanwhile, but not longer than this.
  engine.setJobRunner([&](const std::string &request) -> AuthResult {
    const auto response = verification.request(
        request, std::chrono::milliseconds(linuxcampam::ENROLL_TIMEOUT_MS),
        active_client.load());
    if (!response) {
      log_warn("Enrollment, training or camera test stopped: it took too long, "
               "the client went away, or the worker failed.");
      return {false, "Timeout or worker failure", 0.0f};
    }
    return engine.readWorkerReply(*response);
  });
  configure_logging(cfg);
  for (const auto &name : cfg.unused_settings) {
    log_warn(unusedSettingMessage(name));
  }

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
    if (status == linuxcampam::COMMAND_STILL_RUNNING) {
      log_info("Lock command is still running; it is left running.");
    } else if (status > 0) {
      // Its own exit status, or the error number when it could not start.
      log_warn("Lock command failed with status " + std::to_string(status) +
               " (its exit status, or the error number if it could not start).");
    } else if (status != 0) {
      // The command line itself was checked when the config was loaded.
      log_warn("Lock command gave no exit status: it could not be started, "
               "it was ended by a signal, or too many lock commands were "
               "still running.");
    }
    return status;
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

  // Clients that have connected and whose request is not complete yet. They
  // are polled together with the listening socket and read without waiting,
  // so one that stays silent, or sends only a part, holds nobody up.
  linuxcampam::PendingClients pending;
  linuxcampam::EventLogThrottle idle_log;
  linuxcampam::EventLogThrottle version_log;
  linuxcampam::EventLogThrottle oversize_log;
  constexpr int kIdlePollMs = 1000;
  constexpr int kPendingPollMs = 200;

  while (g_running) {
    std::vector<pollfd> fds;
    fds.push_back(pollfd{server_fd.get(), POLLIN, 0});
    pending.appendPollFds(fds);
    // With waiting clients, wake up often enough to drop the silent ones.
    const int activity = poll(fds.data(), fds.size(),
                              pending.size() == 0 ? kIdlePollMs : kPendingPollMs);
    if (activity < 0) {
      if (errno == EINTR) continue;
      log_error("poll failed: " + std::string(std::strerror(errno)));
      break;
    }
    const auto polled_at = linuxcampam::PendingClients::Clock::now();

    // First the clients of this poll, then a new connection: the list must
    // still be the one that was polled.
    const linuxcampam::PendingClients::Round round = pending.readReady(fds, 1);
    reportDroppedClients(
        idle_log, pending.dropIdle(polled_at), polled_at,
        " client connection(s) sent no complete request in time; dropped.");
    reportDroppedClients(
        version_log, round.bad_version, polled_at,
        " client request(s) of another protocol version refused. A program "
        "that loaded the PAM module before an upgrade has to be restarted.");
    reportDroppedClients(oversize_log, round.too_long, polled_at,
                         " client request(s) over the size limit refused.");
    if (round.hung_up > 0) {
      log_debug(std::to_string(round.hung_up) +
                " client(s) left before they were served.");
    }

    if (g_running && activity > 0 && (fds.front().revents & POLLIN) != 0) {
      socklen_t addrlen = sizeof(address);
      // NOLINTBEGIN(cppcoreguidelines-pro-type-reinterpret-cast)
      linuxcampam::FileDescriptor new_socket(
          accept4(server_fd.get(), reinterpret_cast<struct sockaddr *>(&address),
                  &addrlen, SOCK_CLOEXEC));
      // NOLINTEND(cppcoreguidelines-pro-type-reinterpret-cast)
      if (new_socket.isValid()) {
        // Who connects is known at once, before anything is read from it.
        struct ucred cred{};
        socklen_t cred_len = sizeof(struct ucred);
        if (getsockopt(new_socket.get(), SOL_SOCKET, SO_PEERCRED, &cred,
                       &cred_len) == -1) {
          log_error("Failed to retrieve peer credentials.");
        } else if (!pending.add(std::move(new_socket), cred.uid, polled_at)) {
          log_debug("Connection of UID " + std::to_string(cred.uid) +
                    " refused: too many open connections.");
        }
      }
    }

    for (const auto &client : round.ready) {
      if (!g_running) break;
      // Blocking execution is utilized; the camera enforces single-access exclusively.
      active_client.store(client.fd.get());
      handle_client(client.fd, client.uid, client.request, engine,
                    request_context);
      active_client.store(-1);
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
