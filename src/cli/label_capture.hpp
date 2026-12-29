#pragma once

#include "../service/utils.hpp"
#include "cli_result.hpp"

#include <csignal>
#include <functional>
#include <istream>
#include <ostream>
#include <sstream>
#include <string>

// The label prompt of `linuxcampam add`. The capture that ADD_USER has taken
// waits in the user file until it gets a label. Every way out without one
// discards it.
namespace linuxcampam::cli {

// Sends one request to the service. The reply is empty when there is none.
using SendCommand = std::function<std::string(const std::string &)>;

// The exit code of a program that Ctrl-C has ended.
inline constexpr int kExitInterrupted = 128 + SIGINT;

// Set by Ctrl-C while an InterruptCatcher lives.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
inline volatile std::sig_atomic_t interrupted_flag = 0;

inline void note_interrupt(int /*signal*/) { interrupted_flag = 1; }

// While an object of this class lives, Ctrl-C does not end the program. It sets
// interrupted_flag and ends a read that is waiting.
class InterruptCatcher {
public:
  InterruptCatcher() {
    interrupted_flag = 0;
    struct sigaction action {};
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access)
    action.sa_handler = note_interrupt;
    (void)sigemptyset(&action.sa_mask);
    // No SA_RESTART: a read that is waiting has to return.
    (void)sigaction(SIGINT, &action, &previous_);
  }
  ~InterruptCatcher() { (void)sigaction(SIGINT, &previous_, nullptr); }

  InterruptCatcher(const InterruptCatcher &) = delete;
  InterruptCatcher &operator=(const InterruptCatcher &) = delete;
  InterruptCatcher(InterruptCatcher &&) = delete;
  InterruptCatcher &operator=(InterruptCatcher &&) = delete;

private:
  struct sigaction previous_ {};
};

// NOLINTBEGIN(bugprone-easily-swappable-parameters)
[[nodiscard]] inline bool label_listed(const std::string &reply,
                                       const std::string &label) {
  std::istringstream stream(reply);
  std::string token;
  while (stream >> token) {
    if (token == label) {
      return true;
    }
  }
  return false;
}

// Asks for the label of the capture and stores the capture under it. Returns
// the exit code of `linuxcampam add`.
[[nodiscard]] inline int
label_capture(const std::string &user, std::istream &in, std::ostream &out,
              std::ostream &err, const SendCommand &send,
              const volatile std::sig_atomic_t &interrupted) {
  const auto discard = [&](int exit_code) {
    const std::string reply = send("DISCARD_PENDING " + user);
    if (!capture_discarded(reply)) {
      err << "Warning: The capture was not discarded ("
          << (reply.empty() ? "no reply from the service" : reply.c_str())
          << "). The next 'add' replaces it." << '\n';
    }
    return exit_code;
  };
  const auto cancel = [&] {
    err << '\n' << "Cancelled. Embedding not saved." << '\n';
    return discard(kExitInterrupted);
  };

  // Get existing labels
  const std::string existing = send("LIST_EMBEDDINGS " + user);

  // Ask until the label is one the daemon accepts, so a capture is not lost to
  // a label with a space or another character that is not allowed.
  std::string label;
  bool first_prompt = true;
  for (;;) {
    out << "Label (default): ";
    // No read after a Ctrl-C that came while the CLI waited for the service.
    const bool got_line = interrupted == 0 && std::getline(in, label);
    if (interrupted != 0) {
      return cancel();
    }
    if (!got_line) {
      if (!first_prompt) {
        err << "Error: Embedding not saved." << '\n';
        return discard(1);
      }
      label.clear();
    }
    first_prompt = false;
    if (label.empty()) {
      label = "default";
    }
    if (linuxcampam::isValidLabel(label)) {
      break;
    }
    err << "Error: A label has 1-32 characters from [a-zA-Z0-9_.-] "
           "and does not start with a dot."
        << '\n';
  }

  // Check if label exists and confirm overwrite
  if (label_listed(existing, label)) {
    out << "Label '" << label << "' already exists. Overwrite? [y/N]: ";
    std::string confirm;
    std::getline(in, confirm);
    if (interrupted != 0) {
      return cancel();
    }
    if (confirm != "y" && confirm != "Y") {
      out << "Cancelled. Nothing was saved under this label." << '\n';
      return discard(0);
    }
  }

  const std::string reply = send("SET_LABEL " + user + " " + label);
  if (!label_saved(reply)) {
    err << "Error: Embedding not saved ("
        << (reply.empty() ? "no reply from the service" : reply.c_str())
        << ")." << '\n';
    return discard(1);
  }
  out << "Embedding saved with label: " << label << '\n';
  return 0;
}
// NOLINTEND(bugprone-easily-swappable-parameters)

} // namespace linuxcampam::cli
