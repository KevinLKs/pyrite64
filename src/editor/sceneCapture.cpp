/**
* @license MIT
*/
#include "sceneCapture.h"
#include "../context.h"
#include "pages/editorScene.h"
#include "lodepng.h"

#include <stdexcept>

namespace
{
  constexpr uint32_t SIZE_MIN = 16;
  constexpr uint32_t SIZE_MAX_PX = 4096;

  glm::vec3 readVec3(const nlohmann::json &j)
  {
    if(!j.is_array() || j.size() != 3)throw std::runtime_error("expected [x, y, z]");
    return {j[0].get<float>(), j[1].get<float>(), j[2].get<float>()};
  }

  uint32_t readSize(const nlohmann::json &j, const char* key)
  {
    auto val = j.value(key, (int64_t)0);
    if(val == 0)return 0;
    if(val < SIZE_MIN || val > SIZE_MAX_PX) {
      throw std::runtime_error(std::string{key} + " must be between 16 and 4096");
    }
    return (uint32_t)val;
  }

  std::string toBase64(const std::vector<uint8_t> &data)
  {
    constexpr const char* CHARS = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out{};
    out.reserve((data.size() + 2) / 3 * 4);
    for(size_t i = 0; i < data.size(); i += 3) {
      size_t left = data.size() - i;
      uint32_t v = (uint32_t)data[i] << 16;
      if(left > 1)v |= (uint32_t)data[i+1] << 8;
      if(left > 2)v |= (uint32_t)data[i+2];
      out += CHARS[(v >> 18) & 63];
      out += CHARS[(v >> 12) & 63];
      out += left > 1 ? CHARS[(v >> 6) & 63] : '=';
      out += left > 2 ? CHARS[v & 63] : '=';
    }
    return out;
  }
}

Editor::CaptureRequest Editor::CaptureRequest::fromJSON(const nlohmann::json &j)
{
  CaptureRequest req{};

  auto view = j.value("view", std::string{"viewport"});
  if(view == "viewport")    req.view = View::Viewport;
  else if(view == "camera") req.view = View::Camera;
  else if(view == "lookat") req.view = View::LookAt;
  else if(view == "object") req.view = View::Object;
  else if(view == "top")    req.view = View::Top;
  else throw std::runtime_error("unknown view: " + view);

  req.cameraUUID = j.value("camera", 0u);
  req.objects = j.value("objects", std::vector<uint32_t>{});
  req.exclude = j.value("exclude", std::vector<uint32_t>{});
  if(j.contains("from"))req.from = readVec3(j["from"]);
  if(j.contains("at"))req.at = readVec3(j["at"]);
  if(req.view == View::LookAt && (!j.contains("from") || !req.at)) {
    throw std::runtime_error("view 'lookat' needs both 'from' and 'at'");
  }

  req.yaw = j.value("yaw", req.yaw);
  req.pitch = j.value("pitch", req.pitch);
  req.zoom = j.value("zoom", req.zoom);
  req.fov = j.value("fov", req.fov);
  req.sizeM = j.value("size", req.sizeM);
  if(!(req.zoom > 0.0f))throw std::runtime_error("zoom must be above 0");
  if(req.fov != 0.0f && !(req.fov >= 1.0f && req.fov <= 170.0f))throw std::runtime_error("fov must be between 1 and 170");
  if(req.sizeM < 0.0f)throw std::runtime_error("size must be above 0");

  req.width = readSize(j, "width");
  req.height = readSize(j, "height");

  if(j.contains("fog"))req.fog = j["fog"].get<bool>();
  req.overlays = j.value("overlays", false);
  req.collision = j.value("collision", false);
  req.wireframe = j.value("wireframe", false);
  return req;
}

nlohmann::json Editor::CaptureResult::toJSON() const
{
  std::vector<uint8_t> png{};
  if(auto err = lodepng::encode(png, rgba, width, height)) {
    throw std::runtime_error(std::string{"PNG encoding failed: "} + lodepng_error_text(err));
  }
  nlohmann::json res{
    {"width", width}, {"height", height},
    {"cameraPos", {camPos.x, camPos.y, camPos.z}},
    {"cameraDir", {camDir.x, camDir.y, camDir.z}},
    {"ortho", ortho},
    {"png", toBase64(png)},
  };
  if(ortho)res["orthoHeight"] = orthoHeight;
  return res;
}

Editor::CaptureResult Editor::captureScene(const CaptureRequest &req)
{
  if(!ctx.project || !ctx.editorScene)return {.error = "No project is open in the editor"};
  if(!ctx.project->getScenes().getLoadedScene())return {.error = "No scene is open in the editor"};
  return ctx.editorScene->capture(req);
}
