#include "common/ipc_protocol.hpp"
#include "service/deadline_worker.hpp"
#include "json.hpp"
#include <fstream>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <csignal>

int main() {
  if (fcntl(DeadlineWorker::CHANNEL_FD, F_SETFD, FD_CLOEXEC) < 0) return 1;
  for (;;) {
    std::string request;
    if (!linuxcampam::protocol::recv_message(DeadlineWorker::CHANNEL_FD, request, 5000)) return 0;
    if (request == "exit") return 1;
    if (request == "stall") { for (;;) pause(); }
    if (request.rfind("child ", 0) == 0) {
      // Make descendant termination observable without leaving orphan zombies.
      const pid_t child = fork();
      if (child < 0) return 1;
      if (child == 0) {
        std::ofstream file(request.substr(6));
        file << getpid();
        file.close();
        for (;;) pause();
      }
      for (;;) pause();
    }
    if (request.rfind('{', 0) == 0) {
      // A request in JSON, as the supervisor sends it. The test puts the
      // reply that it wants in place of the user name.
      const auto data = nlohmann::json::parse(request);
      const auto answer = data.at("user").get<std::string>();
      if (!linuxcampam::protocol::send_message(DeadlineWorker::CHANNEL_FD, answer, 2000)) return 0;
      continue;
    }
    if (request.rfind("fd ", 0) == 0) {
      // Says what a descriptor number is in this process, so that a test can
      // see whether a pipe of the supervisor reached the worker.
      struct stat st {};
      const char *kind = "closed";
      if (fstat(std::stoi(request.substr(3)), &st) == 0) {
        kind = S_ISFIFO(st.st_mode) ? "pipe" : S_ISSOCK(st.st_mode) ? "socket" : "other";
      }
      if (!linuxcampam::protocol::send_message(DeadlineWorker::CHANNEL_FD, kind, 2000)) return 0;
      continue;
    }
    if (!linuxcampam::protocol::send_message(DeadlineWorker::CHANNEL_FD, std::to_string(getpid()), 2000)) return 0;
  }
}
