/**
* @copyright 2026 - Max Bebök
* @license MIT
*/
#include "modelPreview.h"

#include <algorithm>
#include <cmath>

#include "imgui_internal.h"
#include "glm/gtc/quaternion.hpp"
#include "glm/gtc/matrix_transform.hpp"
#include "glm/geometric.hpp"
#include "glm/trigonometric.hpp"
#include "glm/gtc/constants.hpp"

#include "../context.h"
#include "../renderer/scene.h"
#include "../renderer/n64Mesh.h"
#include "../project/assetManager.h"
#include "../utils/hash.h"

namespace
{
  constexpr float DEF_YAW   = 0.6f;
  constexpr float DEF_PITCH = -0.35f;
  constexpr float FOV       = glm::radians(50.0f);
  uint32_t nextInstance = 0;
}

Editor::ModelPreview::ModelPreview(uint64_t assetUUID_)
  : assetUUID{assetUUID_}, dummySkeleton{ctx.gpu}
{
  passId = (Utils::Hash::sha256_64bit("Editor::ModelPreview") + (++nextInstance)) & 0xFFFFFFFF;
  ctx.scene->addCopyPass(passId, [this](SDL_GPUCommandBuffer*, SDL_GPUCopyPass* cp) { onCopyPass(cp); });
  ctx.scene->addRenderPass(passId, [this](SDL_GPUCommandBuffer* c, Renderer::Scene& s) { onRenderPass(c, s); });
  fb.setClearColor({0.16f, 0.16f, 0.18f, 1.0f});
}

Editor::ModelPreview::~ModelPreview()
{
  if(ctx.scene) {
    ctx.scene->removeCopyPass(passId);
    ctx.scene->removeRenderPass(passId);
  }
}

void Editor::ModelPreview::resetView()
{
  yaw = DEF_YAW;
  pitch = DEF_PITCH;
  zoom = 1.0f;
  pan = glm::vec3{0.0f};
}

void Editor::ModelPreview::draw(float height)
{
  float width = ImGui::GetContentRegionAvail().x;
  if(width < 16.0f || height < 16.0f)return;
  ImVec2 size{width, height};

  // Render at the widget's pixel size (framebuffer scale for high-DPI displays).
  auto scale = ImGui::GetWindowViewport()->FramebufferScale;
  fb.resize(
    (uint32_t)std::max(1.0f, std::round(width * scale.x)),
    (uint32_t)std::max(1.0f, std::round(height * scale.y))
  );
  wantRender = true;

  ImVec2 pos = ImGui::GetCursorScreenPos();
  ImGui::Image(ImTextureRef(fb.getTexture()), size);

  // Invisible button on top of the image to capture mouse input.
  ImGui::SetCursorScreenPos(pos);
  ImGui::InvisibleButton("##modelPreview", size,
    ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight | ImGuiButtonFlags_MouseButtonMiddle
  );
  bool hovered = ImGui::IsItemHovered();
  bool active = ImGui::IsItemActive();
  auto &io = ImGui::GetIO();

  if(hovered) {
    // keep the wheel from scrolling the window while zooming
    ImGui::SetItemKeyOwner(ImGuiKey_MouseWheelY);
    if(io.MouseWheel != 0.0f) {
      zoom *= std::pow(0.88f, io.MouseWheel);
      zoom = std::clamp(zoom, 0.05f, 20.0f);
    }
    if(ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))resetView();
  }

  if(active) {
    glm::vec2 delta{io.MouseDelta.x, io.MouseDelta.y};
    if(ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
      yaw   -= delta.x * 0.01f;
      pitch -= delta.y * 0.01f;
      pitch = std::clamp(pitch, -glm::half_pi<float>() + 0.01f, glm::half_pi<float>() - 0.01f);
    } else if(ImGui::IsMouseDown(ImGuiMouseButton_Right) || ImGui::IsMouseDown(ImGuiMouseButton_Middle)) {
      auto asset = ctx.project->getAssets().getEntryByUUID(assetUUID);
      if(asset && asset->mesh3D) {
        float radius = glm::length(asset->mesh3D->getAABB().getHalfExtend());
        if(radius < 0.0001f)radius = 1.0f;
        float dist = radius / std::sin(FOV * 0.5f) * zoom;
        // pixels -> model units at the orbit center's depth
        float unitsPerPx = 2.0f * dist * std::tan(FOV * 0.5f) / height;
        glm::quat rot = glm::angleAxis(yaw, glm::vec3{0,1,0}) * glm::angleAxis(pitch, glm::vec3{1,0,0});
        pan -= rot * glm::vec3{1,0,0} * delta.x * unitsPerPx;
        pan += rot * glm::vec3{0,1,0} * delta.y * unitsPerPx;
      }
    }
  }

  if(hovered && !active) {
    ImGui::SetItemTooltip("Left-drag: orbit\nRight/middle-drag: pan\nWheel: zoom\nDouble-click: reset view");
  }
}

void Editor::ModelPreview::onCopyPass(SDL_GPUCopyPass* copyPass)
{
  if(!wantRender || !ctx.project)return;
  auto asset = ctx.project->getAssets().getEntryByUUID(assetUUID);
  bool skinned = asset && !asset->model.t3dm.skeletons.empty();

  // Skinned models are shown in their bind pose
  if(skinned) {
    if(!skel)skel = std::make_shared<Renderer::Skeleton>(ctx.gpu, asset->model, asset->model.autoBaseScale);
    skel->update(*copyPass);
  } else {
    skel = nullptr;
    dummySkeleton.update(*copyPass);
  }
}

void Editor::ModelPreview::onRenderPass(SDL_GPUCommandBuffer* cmdBuff, Renderer::Scene& scene)
{
  if(!wantRender || !ctx.project || !fb.getTexture())return;
  wantRender = false; // only render again once the widget is drawn again

  auto asset = ctx.project->getAssets().getEntryByUUID(assetUUID);
  bool canDraw = asset && asset->type == Project::FileType::MODEL_3D && asset->mesh3D;

  // the mesh uploads via a deferred copy pass, kick that off if nothing did yet
  if(canDraw && !asset->mesh3D->isLoaded()) {
    if(loadWaits++ == 0)asset->mesh3D->recreate(*ctx.scene);
    canDraw = false;
  }

  SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(
    cmdBuff, fb.getTargetInfo(), fb.getTargetInfoCount(), &fb.getDepthTargetInfo()
  );

  if(!canDraw) { // still clears the target, so nothing stale is shown
    SDL_EndGPURenderPass(pass);
    return;
  }

  if(ctx.debugMode)SDL_PushGPUDebugGroup(cmdBuff, "Model Preview");

  float vertexScale = 1.0f / asset->model.autoBaseScale;
  obj3D.setMesh(asset->mesh3D);
  obj3D.uniform = {};
  obj3D.uniform.modelMat = glm::scale(glm::mat4(1.0f), glm::vec3{vertexScale});
  obj3D.uniform.mat.flags = 0;
  obj3D.setObjectID(0);

  Utils::AABB aabb = asset->mesh3D->getAABB();
  glm::vec3 center = aabb.getCenter() + pan;
  float radius = glm::length(aabb.getHalfExtend());
  if(radius < 0.0001f)radius = 1.0f;

  glm::quat rot = glm::angleAxis(yaw, glm::vec3{0,1,0}) * glm::angleAxis(pitch, glm::vec3{1,0,0});
  float dist = radius / std::sin(FOV * 0.5f) * zoom;
  glm::vec3 fwd = rot * glm::vec3{0,0,-1};
  glm::vec3 up  = rot * glm::vec3{0,1,0};
  glm::vec3 eye = center - fwd * dist;

  float aspect = (float)fb.getWidth() / (float)std::max(1u, fb.getHeight());
  float nearZ = std::max(dist - radius * 2.0f, dist * 0.01f);
  uniGlobal = {};
  uniGlobal.projMat = glm::perspective(FOV, aspect, nearZ, dist + radius * 2.0f + glm::length(pan));
  uniGlobal.cameraMat = glm::lookAt(eye, center, up);
  uniGlobal.screenSize = {(float)fb.getWidth(), (float)fb.getHeight()};

  // Neutral studio lighting just for this render, the scene's lights are restored after.
  auto savedLights = scene.getLights();
  bool savedWire = scene.isWireframeOverlay();
  auto savedStats = scene.getStats();
  scene.setStats(nullptr);
  scene.clearLights();
  scene.addLight(Renderer::Light{ .color = {0.55f, 0.55f, 0.60f, 1.0f}, .type = 0 }); // ambient
  scene.addLight(Renderer::Light{
    .color = {1.0f, 0.98f, 0.92f, 1.0f},
    .dir = glm::normalize(fwd + glm::vec3{-0.3f, -0.6f, 0.0f}),
    .type = 1
  });

  scene.getPipeline("n64").bind(pass);
  (skel ? *skel : dummySkeleton).use(pass);
  SDL_PushGPUVertexUniformData(cmdBuff, 0, &uniGlobal, sizeof(uniGlobal));

  // Split the parts into the highlighted material (solid) and the rest (wireframe only).
  auto &models = asset->model.t3dm.models;
  std::vector<uint32_t> solidParts{}, wireParts{};
  solidParts.reserve(models.size());
  for(uint32_t i = 0; i < models.size(); ++i) {
    bool isHighlight = highlightMat.empty() || models[i].materialName == highlightMat;
    (isHighlight ? solidParts : wireParts).push_back(i);
  }
  if(solidParts.empty()) { // unknown/unused material: just show everything
    solidParts.swap(wireParts);
  }

  scene.setWireframeOverlay(wireframe);
  obj3D.draw(pass, cmdBuff, Renderer::N64Mesh::ObjectRef{
    .partsIndices = solidParts,
    .model = &asset->model,
    .matInstance = &dummyMat,
    .obj = dummyObj
  });

  if(!wireParts.empty()) {
    scene.setWireframeOverlay(false);
    obj3D.draw(pass, cmdBuff, Renderer::N64Mesh::ObjectRef{
      .partsIndices = wireParts,
      .model = &asset->model,
      .matInstance = &dummyMat,
      .obj = dummyObj,
      .wireOnly = true
    });
  }

  if(ctx.debugMode)SDL_PopGPUDebugGroup(cmdBuff);
  SDL_EndGPURenderPass(pass);

  scene.setWireframeOverlay(savedWire);
  scene.setStats(savedStats);
  scene.clearLights();
  for(auto &l : savedLights)scene.addLight(l);
}
