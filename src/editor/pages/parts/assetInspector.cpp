/**
* @copyright 2025 - Max Bebök
* @license MIT
*/
#include "assetInspector.h"
#include "assets/scriptEditor.h"
#include "imgui.h"
#include "../editorScene.h"
#include "misc/cpp/imgui_stdlib.h"
#include "../../imgui/helper.h"
#include "../../../context.h"
#include "../../../utils/textureFormats.h"
#include "../../audioPreview.h"
#include "../../thumbnailCache.h"
#include "../../../project/component/components.h"
#include <algorithm>
#include <map>
#include <unordered_set>

using FileType = Project::FileType;

int Selecteditem  = 0;

namespace
{
  uint32_t countChildBones(const T3DM::Bone &node) {
    uint32_t count = node.children.size();
    for (const auto &child : node.children) {
      count += countChildBones(*child);
    }
    return count;
  };

  void formatTime(char *out, size_t outSize, float seconds) {
    int total = (int)seconds;
    snprintf(out, outSize, "%d:%02d", total / 60, total % 60);
  }

  // Estimated size of the converted wav64 in ROM, mirroring what audioconv64
  // produces for each compression type at the current asset settings.
  double estimateAudioRomSize(const Editor::AudioPreview::Info &info, const Project::AssetConf &conf)
  {
    double rate = conf.wavResampleRate.value != 0 ? conf.wavResampleRate.value : info.sampleRate;
    double channels = conf.wavForceMono.value ? 1 : info.channels;

    double bytesPerSec;
    switch (conf.wavCompression.value)
    {
      case 1: // VADPCM: 16 samples -> 9 bytes per channel
        bytesPerSec = rate * channels * (9.0 / 16.0);
        break;
      case 3: // Opus: audioconv64's automatic "good quality" bitrate
        bytesPerSec = (60.0 * 50.0 + rate * channels) / 8.0;
        break;
      default: // uncompressed 16-bit PCM
        bytesPerSec = rate * channels * 2.0;
        break;
    }
    return bytesPerSec * info.duration;
  }

  struct PrefabInfo
  {
    uint32_t objectCount{0};
    uint32_t triCount{0};
    std::vector<uint64_t> models{};                  // unique, in tree order
    std::unordered_set<uint64_t> textures{};
    std::map<std::string, uint32_t> componentCounts{}; // component name -> count
  };

  void collectPrefabInfo(const Project::Object &obj, PrefabInfo &info)
  {
    ++info.objectCount;
    for (const auto &comp : obj.components) {
      if (comp.id < 0 || comp.id >= (int)Project::Component::TABLE.size())continue;
      const auto &def = Project::Component::TABLE[comp.id];
      ++info.componentCounts[def.name];

      if (!def.funcGetModelUUID)continue;
      uint64_t modelUUID = def.funcGetModelUUID(comp);
      if (!modelUUID)continue;
      if (std::find(info.models.begin(), info.models.end(), modelUUID) != info.models.end())continue;
      info.models.push_back(modelUUID);

      auto modelAsset = ctx.project->getAssets().getEntryByUUID(modelUUID);
      if (!modelAsset)continue;
      for (const auto &model : modelAsset->model.t3dm.models) {
        info.triCount += model.triangles.size();
      }
      for (const auto &[name, mat] : modelAsset->model.materials) {
        if (mat.tex0.set.value && mat.tex0.texUUID.value)info.textures.insert(mat.tex0.texUUID.value);
        if (mat.tex1.set.value && mat.tex1.texUUID.value)info.textures.insert(mat.tex1.texUUID.value);
      }
    }
    for (const auto &child : obj.children) {
      if (child)collectPrefabInfo(*child, info);
    }
  }

  void drawModelThumbnail(uint64_t modelUUID, float maxSize)
  {
    if (!ctx.thumbnails)return;
    auto thumb = ctx.thumbnails->getModelTexture(modelUUID);
    float w = std::min(ImGui::GetContentRegionAvail().x - 8_px, maxSize);
    ImVec2 size{w, w};
    if (!thumb) {
      ImGui::Dummy(size);
      ImVec2 rmin = ImGui::GetItemRectMin();
      const char* txt = "Generating preview...";
      ImVec2 ts = ImGui::CalcTextSize(txt);
      ImGui::GetWindowDrawList()->AddText({rmin.x + (w - ts.x) * 0.5f, rmin.y + (w - ts.y) * 0.5f},
        ImGui::GetColorU32(ImGuiCol_TextDisabled), txt);
      return;
    }
    ImVec2 rmin = ImGui::GetCursorScreenPos();
    ImVec2 uv0, uv1;
    ctx.thumbnails->getScrubUV(rmin, {rmin.x + size.x, rmin.y + size.y}, uv0, uv1);
    ImGui::Image(ImTextureRef(thumb), size, uv0, uv1);
  }

  void drawPrefabPreview(const Project::AssetManagerEntry *asset)
  {
    auto prefab = ctx.project->getAssets().getPrefabByUUID(asset->getUUID());
    if (!prefab) {
      ImGui::TextDisabled("Prefab could not be loaded");
      return;
    }

    PrefabInfo info{};
    collectPrefabInfo(prefab->obj, info);

    // The thumbnail shows the prefab's first model (hover + move the mouse to spin it).
    // Other parts of the prefab (lights, colliders, code) have no visual preview.
    static uint64_t shownModelIdx = 0;
    static uint64_t shownForPrefab = 0;
    if (shownForPrefab != asset->getUUID()) {
      shownForPrefab = asset->getUUID();
      shownModelIdx = 0;
    }
    if (shownModelIdx >= info.models.size())shownModelIdx = 0;

    if (info.models.empty()) {
      ImGui::TextDisabled("No model in this prefab");
    } else {
      drawModelThumbnail(info.models[shownModelIdx], 256_px);
      if (info.models.size() > 1) {
        auto shownModel = ctx.project->getAssets().getEntryByUUID(info.models[shownModelIdx]);
        ImGui::SetNextItemWidth(std::min(ImGui::GetContentRegionAvail().x - 8_px, 256_px));
        if (ImGui::BeginCombo("##prefabModel", shownModel ? shownModel->name.c_str() : "?")) {
          for (size_t i = 0; i < info.models.size(); ++i) {
            auto m = ctx.project->getAssets().getEntryByUUID(info.models[i]);
            ImGui::PushID((int)i);
            if (ImGui::Selectable(m ? m->name.c_str() : "(missing model)", i == shownModelIdx)) {
              shownModelIdx = i;
            }
            ImGui::PopID();
          }
          ImGui::EndCombo();
        }
        ImGui::SetItemTooltip("This prefab uses several models, pick which one to preview");
      }
    }

    if (ImGui::BeginTable("PrefabInfo", 2)) {
      auto row = [](const char* label, const std::string &value) {
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(label);
        ImGui::TableSetColumnIndex(1);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(value.c_str());
      };
      row("Root", prefab->obj.name);
      row("Objects", std::to_string(info.objectCount));
      row("Models", std::to_string(info.models.size()));
      row("Triangles", std::to_string(info.triCount));
      row("Textures", std::to_string(info.textures.size()));
      ImGui::EndTable();
    }

    if (!info.componentCounts.empty() && ImGui::TreeNodeEx("Components", ImGuiTreeNodeFlags_DefaultOpen)) {
      for (const auto &[name, count] : info.componentCounts) {
        if (count > 1) ImGui::BulletText("%s  x%u", name.c_str(), count);
        else ImGui::BulletText("%s", name.c_str());
      }
      ImGui::TreePop();
    }

    if (!info.models.empty() && ImGui::TreeNodeEx("Model Assets", ImGuiTreeNodeFlags_DefaultOpen)) {
      for (auto uuid : info.models) {
        auto m = ctx.project->getAssets().getEntryByUUID(uuid);
        ImGui::PushID((int)(uuid & 0xFFFFFFFF));
        if (ImGui::Selectable(m ? m->name.c_str() : "(missing model)")) {
          if (m) ctx.selAssetUUID = uuid; // jump to the model asset
        }
        ImGui::SetItemTooltip("Select model asset");
        ImGui::PopID();
      }
      ImGui::TreePop();
    }
  }

  void drawAudioPreview(const Project::AssetManagerEntry *asset)
  {
    bool isPlaying = Editor::AudioPreview::isPlaying(asset->path);

    if (ImGui::Button(isPlaying ? ICON_MDI_STOP " Stop" : ICON_MDI_PLAY " Play")) {
      if (isPlaying) {
        Editor::AudioPreview::stop();
      } else {
        Editor::AudioPreview::play(asset->path);
      }
      isPlaying = !isPlaying;
    }

    Editor::AudioPreview::Info info{};
    bool hasInfo = Editor::AudioPreview::getInfo(asset->path, info);

    ImGui::SameLine();
    float progress = isPlaying ? Editor::AudioPreview::getProgress() : 0.0f;

    char timeText[64]{};
    if (hasInfo) {
      char posStr[16], durStr[16];
      formatTime(posStr, sizeof(posStr), progress * info.duration);
      formatTime(durStr, sizeof(durStr), info.duration);
      snprintf(timeText, sizeof(timeText), "%s / %s", posStr, durStr);
    }
    ImGui::ProgressBar(progress, {-FLT_MIN, 0}, timeText);

    // click into the bar to seek
    if (isPlaying && ImGui::IsItemClicked()) {
      ImVec2 rMin = ImGui::GetItemRectMin();
      ImVec2 rMax = ImGui::GetItemRectMax();
      Editor::AudioPreview::seek((ImGui::GetMousePos().x - rMin.x) / (rMax.x - rMin.x));
    }

    if (hasInfo) {
      ImGui::Text("%u Hz, %s", info.sampleRate, info.channels == 1 ? "Mono" : "Stereo");

      double romSize = estimateAudioRomSize(info, asset->conf);
      if (romSize >= 1024.0 * 1024.0) {
        ImGui::Text("Est. size in ROM: %.1f MB", romSize / (1024.0 * 1024.0));
      } else {
        ImGui::Text("Est. size in ROM: %.0f KB", romSize / 1024.0);
      }
    } else {
      ImGui::TextDisabled("Failed to read audio file");
    }
  }
}

Editor::AssetInspector::AssetInspector() {
}

void Editor::AssetInspector::draw() {
  if (ctx.selAssetUUID == 0) {
    ImGui::Text("No Asset selected");
    return;
  }

  auto asset = ctx.project->getAssets().getEntryByUUID(ctx.selAssetUUID);
  if (!asset) {
    ctx.selAssetUUID = 0;
    return;
  }

  bool hasAssetConf = true;
  if (asset->type == FileType::CODE_OBJ
    || asset->type == FileType::CODE_GLOBAL
    || asset->type == FileType::PREFAB)
  {
    hasAssetConf = false;
  }

  ImGui::Text("File: %s", asset->name.c_str());

  if (hasAssetConf && ImGui::CollapsingHeader("Settings", ImGuiTreeNodeFlags_DefaultOpen))
  {
    auto confBefore = asset->conf.serialize();

    ImTable::start("Settings");

    if (asset->type == FileType::IMAGE)
    {
      ImTable::addComboBox("Format", asset->conf.format, Utils::TEX_TYPES, Utils::TEX_TYPE_COUNT);
    }
    else if (asset->type == FileType::MODEL_3D)
    {
      // Vertex positions are quantized to int16 at import. The scale is picked from the
      // model's bounds so it uses the full range, the override only exists for models
      // whose animation reaches well outside the rest pose.
      bool autoScale = asset->conf.baseScaleOverride <= 0;

      ImTable::add("Vertex-Precision");
      ImGui::Text("%.2f mm  (1/%d m)",
        1000.0f / asset->model.autoBaseScale, (int)asset->model.autoBaseScale);

      bool overrideChanged = false;
      {
        bool manual = !autoScale;
        ImTable::add("Manual Precision");
        if(ImGui::Checkbox("##manualPrecision", &manual)) {
          asset->conf.baseScaleOverride = manual ? (int)asset->model.autoBaseScale : 0;
          overrideChanged = true;
        }
        ImGui::SetItemTooltip(
          "Overrides the automatic vertex precision.\n"
          "Only needed when animation moves vertices outside the model's rest-pose bounds,\n"
          "which would otherwise clip them to the int16 range."
        );
      }

      if(!autoScale) {
        if(ImTable::add("Units Per Meter", asset->conf.baseScaleOverride)) {
          asset->conf.baseScaleOverride = std::max(asset->conf.baseScaleOverride, 1);
          overrideChanged = true;
        }
      }

      if(overrideChanged) {
        ctx.project->getAssets().reloadAssetByUUID(asset->getUUID());
      }

      ImTable::addCheckBox("Create BVH", asset->conf.gltfBVH);
    } else if (asset->type == FileType::FONT)
    {
      ImTable::add("Size", asset->conf.baseScale);
      ImTable::addProp("ID", asset->conf.fontId);

      ImTable::add("Charset");
      ImGui::InputTextMultiline("##", &asset->conf.fontCharset.value);
    }
    else if (asset->type == FileType::AUDIO)
    {
      ImTable::addProp("Force-Mono", asset->conf.wavForceMono);

      //ImTable::addProp("Sample-Rate", asset->conf.wavResampleRate);
      ImTable::addVecComboBox<ImTable::ComboEntry>("Sample-Rate", {
          { 0, "Original" },
          { 8000, "8000 Hz" },
          { 11025, "11025 Hz" },
          { 16000, "16000 Hz" },
          { 22050, "22050 Hz" },
          { 32000, "32000 Hz" },
          { 44100, "44100 Hz" },
        }, asset->conf.wavResampleRate.value
      );

      ImTable::addVecComboBox<ImTable::ComboEntry>("Compression", {
          { 0, "None" },
          { 1, "VADPCM" },
          { 3, "Opus" },
        }, asset->conf.wavCompression.value
      );
    }

    if (asset->type == FileType::EDITOR_SCRIPT)
    {
      ImTable::addCheckBox("Auto Run", asset->conf.autoRun);
      ImGui::SetItemTooltip("Runs this script whenever the project is opened");
    }
    else if (asset->type != FileType::AUDIO && asset->type != FileType::MUSIC_XM)
    {
      int compression = (int)asset->conf.compression;
      if(ImTable::addComboBox("Compression", compression, {
        "Project Default", "None",
        "Level 1 - Fast",
        "Level 2 - Good",
        "Level 3 - High",
      })) {
        asset->conf.compression = (Project::ComprTypes)compression;
      }
    }

    if (asset->type != FileType::EDITOR_SCRIPT) {
      ImTable::addCheckBox("Exclude", asset->conf.exclude);
    }

    ImTable::end();

    if (confBefore != asset->conf.serialize()) {
      ctx.project->getAssets().markAssetMetaDirty(asset->getUUID());
    }
  }

  if (ImGui::CollapsingHeader("Preview", ImGuiTreeNodeFlags_DefaultOpen)) {
    if (asset->type == FileType::IMAGE && asset->texture) {
      auto imgSize = asset->texture->getSize();

      float maxWidth = ImGui::GetContentRegionAvail().x - 8_px;
      if(maxWidth > 256_px)maxWidth = 256_px;
      float imgRatio = imgSize.x / imgSize.y;
      imgSize.x = maxWidth;
      imgSize.y = maxWidth / imgRatio;

      ImGui::Image(ImTextureRef(asset->texture->getGPUTex()), imgSize);
      ImGui::Text("%dx%dpx", asset->texture->getWidth(), asset->texture->getHeight());
    }
    if (asset->type == FileType::MODEL_3D) {
      if (ctx.thumbnails) {
        if (auto thumb = ctx.thumbnails->getModelTexture(asset->getUUID())) {
          float w = ImGui::GetContentRegionAvail().x - 8_px;
          if (w > 256_px)w = 256_px;
          ImVec2 size{w, w};
          ImVec2 rmin = ImGui::GetCursorScreenPos();
          ImVec2 uv0, uv1;
          ctx.thumbnails->getScrubUV(rmin, {rmin.x + size.x, rmin.y + size.y}, uv0, uv1);
          ImGui::Image(ImTextureRef(thumb), size, uv0, uv1);
        }
      }

      uint32_t triCount = 0;
      for (auto &model : asset->model.t3dm.models) {
        triCount += model.triangles.size();
      }

      uint32_t boneCount = 0;
      for(auto &skel : asset->model.t3dm.skeletons) {
        boneCount += countChildBones(skel);
      }

      ImGui::BeginTable("ModelInfo", 2);
      ImGui::TableNextRow();
      ImGui::TableSetColumnIndex(0);
      ImGui::AlignTextToFramePadding();
        ImGui::Text("Meshes");
        ImGui::TableSetColumnIndex(1);
        ImGui::Text("%d", static_cast<int>(asset->model.t3dm.models.size()));

      ImGui::TableNextRow();
      ImGui::TableSetColumnIndex(0);
      ImGui::AlignTextToFramePadding();
        ImGui::Text("Triangles");
        ImGui::TableSetColumnIndex(1);
        ImGui::Text("%d", triCount);

      ImGui::TableNextRow();
      ImGui::TableSetColumnIndex(0);
      ImGui::AlignTextToFramePadding();
        ImGui::Text("Bones");
        ImGui::TableSetColumnIndex(1);
        ImGui::Text("%d", boneCount);

      ImGui::TableNextRow();
      ImGui::TableSetColumnIndex(0);
      ImGui::AlignTextToFramePadding();
        ImGui::Text("Animations");
        ImGui::TableSetColumnIndex(1);
        ImGui::Text("%d", static_cast<int>(asset->model.t3dm.animations.size()));

      ImGui::EndTable();

      if(ImGui::Button(ICON_MDI_PENCIL " Open Model Editor")) {
        ctx.editorScene->openModelEditor(asset->getUUID());
      }
    }
    if (asset->type == FileType::PREFAB) {
      drawPrefabPreview(asset);
    }
    if (asset->type == FileType::AUDIO) {
      drawAudioPreview(asset);
    }
    if (asset->type == FileType::MUSIC_XM) {
      ImGui::TextDisabled("No preview available for XM modules");
    }
    if (asset->type == FileType::EDITOR_SCRIPT) {
      ScriptEditor::draw(*asset);
    }
  }
}
