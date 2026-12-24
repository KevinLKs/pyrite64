/**
* @license MIT
*/
#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "json.hpp"
#include "glm/vec3.hpp"

/**
 * Renders the open scene into an offscreen image, without touching the user's viewport,
 * the window or its focus. Used by the MCP bridge ("op": "capture").
 */
namespace Editor
{
  struct CaptureRequest
  {
    enum class View { Viewport, Camera, LookAt, Object, Top };

    View view{View::Viewport};
    uint32_t cameraUUID{0};          // Camera: object with a camera component, 0 = first one
    std::vector<uint32_t> objects{}; // Object/Top: what to frame, empty = whole scene
    std::vector<uint32_t> exclude{}; // left out of the image and the framing, with their children
    glm::vec3 from{};                // LookAt
    std::optional<glm::vec3> at{};   // LookAt: target, Top: center

    // Object: direction the camera looks in. yaw 0 looks towards -Z, negative pitch looks down
    float yaw{35.0f};
    float pitch{-25.0f};
    float zoom{1.0f};
    float fov{0.0f};   // degrees, 0 = default of the view
    float sizeM{0.0f}; // Top: visible height in meters, 0 = fit

    uint32_t width{0};  // 0 = default of the view
    uint32_t height{0};

    std::optional<bool> fog{}; // unset = same as the user's viewport (off for Object/Top)
    bool overlays{false};      // grid, icons, selection and light/camera lines
    bool collision{false};     // collision meshes and colliders
    bool wireframe{false};

    // Throws std::exception on malformed input
    static CaptureRequest fromJSON(const nlohmann::json &j);
  };

  struct CaptureResult
  {
    std::string error{}; // empty = success
    uint32_t width{0};
    uint32_t height{0};
    std::vector<uint8_t> rgba{};
    glm::vec3 camPos{};
    glm::vec3 camDir{};
    bool ortho{false};
    float orthoHeight{0.0f}; // visible height in meters if ortho

    // Encodes the image (base64 PNG) plus camera info. Slow-ish, but safe off the main thread.
    [[nodiscard]] nlohmann::json toJSON() const;
  };

  // Renders and reads back synchronously. Main thread only, works while minimized.
  CaptureResult captureScene(const CaptureRequest &req);
}
