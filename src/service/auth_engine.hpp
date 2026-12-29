#pragma once

#include "config.hpp"
#include "icamera.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <opencv2/dnn.hpp>
#include <opencv2/opencv.hpp>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

// Detailed auth result for diagnostics
struct AuthResult {
  bool success = false;
  std::string reason; // Empty on success, or: "User not enrolled", "No face
                      // detected", etc.
  float best_score = 0.0f;
};

// What the result of a verification means for the next request of the user.
enum class AuthFailureKind : std::uint8_t {
  None,         // The verification succeeded.
  Credential,   // A usable frame did not show the enrolled face: no match, no
                // face, or nothing enrolled for the camera. Counts toward the
                // lockout.
  NotAttempted, // Says nothing about the camera: invalid, locked out or not
                // enrolled user, or the client went away early.
  Capture,      // All other failures: timeout, camera or model failure, dark
                // frame, camera policy, proximity re-check, a client that
                // went away late (see clientGoneReason()).
};
[[nodiscard]] AuthFailureKind classifyAuthFailure(const AuthResult &result);

// The reason for a verification that ended because its client went away,
// `elapsed` after it started. In the first half of the deadline this says
// nothing about the camera (Ctrl-C at sudo) and counts as NotAttempted. Later
// it counts as Capture: otherwise a caller could hold the camera again and
// again and hang up shortly before each deadline.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
[[nodiscard]] const char *clientGoneReason(std::chrono::milliseconds elapsed,
                                           std::chrono::milliseconds deadline);

class AuthEngine {
public:
  AuthEngine();
  ~AuthEngine() = default;

  // Rule of 5: Resource management (OpenCV pointers, mutexes) requires explicit
  // handling
  AuthEngine(const AuthEngine &) = delete;
  AuthEngine &operator=(const AuthEngine &) = delete;
  AuthEngine(AuthEngine &&) = delete;
  AuthEngine &operator=(AuthEngine &&) = delete;

  [[nodiscard]] bool init(const std::filesystem::path &config_path, bool preload_models = true);

  using VerificationRunner = std::function<AuthResult(std::string_view, bool)>;
  void setVerificationRunner(VerificationRunner runner) { verification_runner_ = std::move(runner); }

  // For the verification worker; call it before init(). The IR emitter then
  // stays in the process group of this process, so the supervisor, which
  // kills that group at the deadline, also ends a hanging emitter.
  void setHelpersShareProcessGroup(bool share) { helpers_share_process_group_ = share; }

  // For the supervisor: the provider that the verification worker reported
  // with its last reply. show-config prints it in place of the provider of
  // this process, which loads no models for verification.
  void setWorkerProvider(std::string provider) { worker_provider_ = std::move(provider); }

  // The camera types that the automatic search has found since the daemon
  // started. Verification fails when one that it needs is gone. The supervisor
  // and the worker tell each other their types with every request, because a
  // new worker does not know what was there before.
  using CameraTypes = std::set<std::string, std::less<>>;
  [[nodiscard]] const CameraTypes &seenCameraTypes() const { return seen_camera_types_; }
  void noteSeenCameras(const std::vector<std::string> &types) {
    seen_camera_types_.insert(types.begin(), types.end());
  }

  // For the supervisor: the request for the verification worker, and what its
  // reply says. readWorkerReply() throws when the reply is malformed.
  [[nodiscard]] std::string makeWorkerRequest(std::string_view username,
                                              bool diagnostic) const;
  [[nodiscard]] AuthResult readWorkerReply(const std::string &reply);

  // For the supervisor: enrollment, training and the camera test need the
  // camera and the models too. With a runner set, enrollUser(), trainUser()
  // and testCameraAndAuth() leave that work to the worker. The runner sends
  // the request to it and returns what readWorkerReply() makes of the reply.
  using JobRunner = std::function<AuthResult(const std::string &request)>;
  void setJobRunner(JobRunner runner) { job_runner_ = std::move(runner); }
  // For the worker: does the work of such a request. It does not throw for a
  // profile that cannot be used.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
  [[nodiscard]] AuthResult runJob(std::string_view job,
                                  std::string_view username,
                                  std::string_view label);

  // Operations
  [[nodiscard]] bool verifyUser(std::string_view username);
  // diagnostic selects the CLI-style log lines and image names only; the
  // returned reason is the same for both kinds of request.
  [[nodiscard]] AuthResult verifyUserWithDetails(std::string_view username,
                                                 bool diagnostic = true);
  [[nodiscard]] std::pair<bool, std::string>
  enrollUser(std::string_view username);
  // NOLINTBEGIN(bugprone-easily-swappable-parameters)
  // Risk of swapping username and label is low since they are strictly validated
  // by the request handler in request_handler.cpp. Strong types are overkill here.
  [[nodiscard]] bool setLabel(std::string_view username,
                              std::string_view label);
  [[nodiscard]] bool trainUser(std::string_view username,
                               std::string_view label = "default",
                               bool create_new = false);
  // NOLINTEND(bugprone-easily-swappable-parameters)
  [[nodiscard]] bool testCameraAndAuth();
  [[nodiscard]] bool performMaintenance();

  // Multi-embedding management
  [[nodiscard]] std::vector<std::string>
  listEmbeddings(std::string_view username);
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
  [[nodiscard]] bool removeEmbedding(std::string_view username,
                                     std::string_view label);
  // Drops the captures of the user that wait for a label. True when none is
  // left.
  [[nodiscard]] bool discardPending(std::string_view username);

  // Config visibility
  [[nodiscard]] std::string getConfigString() const;
  [[nodiscard]] const Configuration &getConfig() const { return config; }
  [[nodiscard]] const std::string &getActiveProvider() const;

  // Face detection with dynamic resolution, channel normalization, and OpenCL fallback
  [[nodiscard]] cv::Mat detectFaces(const cv::Mat &frame, cv::Mat &out_faces);

  // Allows to swap out the camera implementation (e.g., using a mock for
  // testing).
  using CameraFactory = std::function<std::unique_ptr<ICamera>(
      const Configuration::CameraDefinition &)>;
  void setCameraFactory(CameraFactory factory);

  // Replaces the search for cameras, for tests. Call it before init(); the
  // backend must outlive the engine.
  void setCameraBackend(const linuxcampam::ICameraBackend *backend) {
    camera_backend_ = backend;
  }

private:
  // Lockout state must only be mutated via the auth path.
  // Tests bypass this via the friend declaration below.
  [[nodiscard]] bool isUserLockedOut(std::string_view username);
  void recordAuthAttempt(std::string_view username, bool success);

#ifdef UNIT_TESTING
  friend class AuthEngineTest;
#endif

  Configuration config;
  CameraFactory camera_factory_;
  const linuxcampam::ICameraBackend *camera_backend_ = nullptr;
  CameraTypes seen_camera_types_;
  VerificationRunner verification_runner_;
  JobRunner job_runner_;
  bool helpers_share_process_group_ = false;
  std::string worker_provider_;
  // True after generateEmbedding() when the models failed, not the face.
  bool embedding_error_ = false;
  AuthResult verifyAndLog(std::string_view username, bool diagnostic);
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
  [[nodiscard]] std::string makeJobRequest(std::string_view job,
                                           std::string_view username,
                                           std::string_view label) const;

  cv::Ptr<cv::FaceDetectorYN> detector;
  cv::Ptr<cv::FaceRecognizerSF> recognizer;

  std::filesystem::path detection_model_path;
  std::filesystem::path recognition_model_path;

  // Helper struct to hold a running camera and its config
  struct ActiveCamera {
    std::unique_ptr<ICamera> cam;
    Configuration::CameraDefinition config;
  };

  std::vector<ActiveCamera> active_cameras;

  // Internal helper to capture from a specific camera instance
  static cv::Mat captureFrame(ICamera *cam);

  // Helper to generate embedding from a frame.
  // Returns number of faces found. Populates out_embedding and out_aligned_face
  // using the largest face.
  int generateEmbedding(const cv::Mat &frame, std::vector<float> &out_embedding,
                        cv::Mat &out_aligned_face);

  // Helper to initialize active cameras from config
  void initializeActiveCameras();
  // Searches for cameras again. Does nothing when the configuration names them.
  void redetectCameras();
  [[nodiscard]] bool hasActiveCamera(std::string_view type) const;
  // True when a camera of the list is no longer the device that was found: it
  // is gone, or its device number now belongs to a camera of another kind.
  [[nodiscard]] bool activeCamerasChanged() const;
  // The kind of a camera ("ir" before "rgb") that a search has found before
  // and that is not in the list now; empty if there is none.
  [[nodiscard]] std::string_view missingSeenCamera() const;
  // The camera types that `list` and setLabel() look at: those of the list, and
  // those that a search has found before.
  [[nodiscard]] std::vector<std::string> faceDataTypes() const;

  using PerCameraCallback =
      std::function<void(const std::string &cam_id, const cv::Mat &frame,
                         bool success, float score, const std::string &msg)>;

  // Core verification logic (PAM + CLI)
  [[nodiscard]] AuthResult
  verifyUserCore(std::string_view username,
                 const PerCameraCallback &callback = nullptr);

  // Helper to calculate brightness
  [[nodiscard]] static double calculateBrightness(const cv::Mat &frame);
  void fallbackToCPU();

  // Dynamic Loading
  [[nodiscard]] bool ensureModelsLoaded();
  [[nodiscard]] bool loadModels();
  void unloadModels();

  std::chrono::steady_clock::time_point last_activity_;
  std::string active_provider_ = "CPU (Default)";

  // Lockout state
  struct LockoutState {
    int failed_attempts = 0;
    std::chrono::steady_clock::time_point lockout_until{};
  };
  std::map<std::string, LockoutState, std::less<>> lockout_map_;
  mutable std::mutex lockout_mutex_;
};
