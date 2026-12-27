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
  VerificationRunner verification_runner_;
  bool helpers_share_process_group_ = false;
  std::string worker_provider_;
  // True after generateEmbedding() when the models failed, not the face.
  bool embedding_error_ = false;
  AuthResult verifyAndLog(std::string_view username, bool diagnostic);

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
