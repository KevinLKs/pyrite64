/**
* @copyright 2026 - Max Bebök
* @license MIT
*/
#pragma once
#include <cstdint>
#include <memory>
#include <string>

#include "imgui.h"

#include "../renderer/framebuffer.h"
#include "../renderer/object.h"
#include "../renderer/skeleton.h"
#include "../renderer/uniforms.h"
#include "../project/component/shared/materialInstance.h"
#include "../project/scene/object.h"

namespace Renderer { class Scene; }

namespace Editor
{
  // Small interactive 3D view of a single model asset, rendered into its own
  // framebuffer and shown as an ImGui image (used by the model editor window).
  // Left-drag orbits, right/middle-drag pans, mouse-wheel zooms, double-click resets.
  // Only renders on frames where draw() was called, so hidden previews cost nothing.
  class ModelPreview
  {
    public:
      explicit ModelPreview(uint64_t assetUUID);
      ~ModelPreview();

      ModelPreview(const ModelPreview&) = delete;
      ModelPreview& operator=(const ModelPreview&) = delete;

      // Draws the preview widget filling the available width at the given height.
      void draw(float height);

      // Material to isolate: its meshes stay solid, everything else is drawn as a wireframe.
      // Empty shows the whole model normally.
      void setHighlightMaterial(const std::string &name) { highlightMat = name; }

      void resetView();

      bool wireframe{false};

    private:
      uint64_t assetUUID{};
      uint32_t passId{};

      Renderer::Framebuffer fb{};
      Renderer::Object obj3D{};
      Renderer::Skeleton dummySkeleton;
      std::shared_ptr<Renderer::Skeleton> skel{};
      Renderer::UniformGlobal uniGlobal{};
      Project::Object dummyObj{};
      Project::Component::Shared::MaterialInstance dummyMat{};

      // orbit camera around the model's bounding-box center
      float yaw{0.6f};
      float pitch{-0.35f};
      float zoom{1.0f};      // multiplier on the fit-to-bounds distance
      glm::vec3 pan{0.0f};   // offset from the bounds center, in model space
      bool wantRender{false};
      int loadWaits{0};

      std::string highlightMat{};

      void onCopyPass(SDL_GPUCopyPass* copyPass);
      void onRenderPass(SDL_GPUCommandBuffer* cmdBuff, Renderer::Scene& scene);
  };
}
