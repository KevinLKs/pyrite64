/**
* @copyright 2026 - Max Bebök
* @license MIT
*/
#pragma once
#include <cstdint>
#include <memory>
#include <string>

#include "imgui.h"

namespace Project { struct AssetManagerEntry; }

namespace Editor
{
  class ModelPreview;

  class ModelEditor
  {
    private:
      uint64_t assetUUID{};
      std::string winName{};
      bool placeholderOverflow{false};

      std::unique_ptr<ModelPreview> preview{};
      float previewHeight{0.0f};    // 0 = default, set once the window has a width
      std::string pinnedMat{};      // material picked in the preview's "Show" combo
      std::string hoveredMat{};     // material header under the mouse this frame

      void drawPreview(const Project::AssetManagerEntry &model);

    public:
      explicit ModelEditor(uint64_t assetUUID);
      ~ModelEditor();

      bool draw(ImGuiID defDockId);
      void focus() const;
  };
}
