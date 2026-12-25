/**
* @copyright 2026 - Max Bebök
* @license MIT
*/
#include "preferences.h"

#include "../utils/prop.h"
#include "../utils/json.h"
#include "../utils/jsonBuilder.h"
#include "../utils/proc.h"

#include <algorithm>
#include <cctype>

namespace fs = std::filesystem;

namespace
{
  fs::path getPrefsPath() {
    return Utils::Proc::getAppDataPath() / "preferences.json";
  }

  const Editor::Preferences DEF{};

  // One spelling per project file: "C:/a/b", "C:\\a\\b" and "C:\\a\\x\\..\\b" are the same project.
  std::string cleanPath(const std::string &path) {
    return fs::path{path}.lexically_normal().make_preferred().string();
  }

  bool isSamePath(const std::string &a, const std::string &b) {
    auto cleanA = cleanPath(a);
    auto cleanB = cleanPath(b);
    #ifdef _WIN32
      // Windows ignores upper/lower case in paths
      return std::ranges::equal(cleanA, cleanB, [](unsigned char x, unsigned char y) {
        return std::tolower(x) == std::tolower(y);
      });
    #else
      return cleanA == cleanB;
    #endif
  }
}

void Editor::Preferences::load()
{
  auto doc = Utils::JSON::loadFile(getPrefsPath());
  if(doc.is_object()) {
    keymapPreset = (Editor::Input::KeymapPreset)doc.value("keymapPreset", 0);
    if (doc.contains("keymap")) keymap.deserialize(doc["keymap"], keymapPreset);
    else applyKeymapPreset();

    themeName = doc.value("themeName", DEF.themeName);
    recentProjects.clear();
    if (doc.contains("recentProjects") && doc["recentProjects"].is_array()) {
      for (const auto &e : doc["recentProjects"]) {
        // Lists saved by older versions can hold one project twice, the first is the most recent
        auto path = cleanPath(e.value("path", ""));
        bool isKnown = std::ranges::any_of(recentProjects, [&](const RecentProject &r) { return isSamePath(r.path, path); });
        if (!isKnown) recentProjects.push_back({path, e.value("name", ""), e.value("cardImage", "")});
      }
    }
    // keys renamed with the switch to meters, so pre-meter values are dropped
    zoomSpeed = doc.value("zoomSpeedMeters", DEF.zoomSpeed);
    moveSpeed = doc.value("moveSpeedMeters", DEF.moveSpeed);
    panSpeed = doc.value("panSpeed", DEF.panSpeed);
    lookSpeed = doc.value("lookSpeed", DEF.lookSpeed);
    invertWheelY = doc.value("invertWheelY", DEF.invertWheelY);
    renderFactorAA = doc.value("renderFactorAA", DEF.renderFactorAA);
    useVSync = doc.value("useVSync", DEF.useVSync);
    fpsLimit = doc.value("fpsLimit", DEF.fpsLimit);
    showRotAsEuler = doc.value("showRotAsEuler", DEF.showRotAsEuler);
    mouseWheelModifiesSpeed = doc.value("mouseWheelModifiesSpeed", DEF.mouseWheelModifiesSpeed);
    viewportLockMode = doc.value("viewportLockMode", DEF.viewportLockMode);
    pathSC64Deployer = doc.value("pathSC64Deployer", DEF.pathSC64Deployer);
    sc64UploadArgs = doc.value("sc64UploadArgs", DEF.sc64UploadArgs);
    sc64SdFolder = doc.value("sc64SdFolder", DEF.sc64SdFolder);
    colliderColor = DEF.colliderColor;
    if (doc.contains("colliderColor")
        && doc["colliderColor"].is_array()
        && doc["colliderColor"].size() >= 3
        && doc["colliderColor"][0].is_number()
        && doc["colliderColor"][1].is_number()
        && doc["colliderColor"][2].is_number()) {
      // Read each channel explicitly because GLM vectors are not deserialised by nlohmann
      colliderColor = {
        doc["colliderColor"][0].get<float>(),
        doc["colliderColor"][1].get<float>(),
        doc["colliderColor"][2].get<float>()
      };
    }
  } else {
    applyKeymapPreset();
  }
}

void Editor::Preferences::save()
{
  auto recents = nlohmann::json::array();
  for (const auto &r : recentProjects) {
    recents.push_back({{"path", r.path}, {"name", r.name}, {"cardImage", r.cardImage}});
  }

  std::string json = Utils::JSON::Builder{}
    .set("keymapPreset", (uint32_t)keymapPreset)
    .set("keymap", keymap.serialize(keymapPreset))
    .set("themeName", themeName)
    .set("recentProjects", recents)
    .set("zoomSpeedMeters", zoomSpeed)
    .set("moveSpeedMeters", moveSpeed)
    .set("panSpeed", panSpeed)
    .set("lookSpeed", lookSpeed)
    .set("invertWheelY", invertWheelY)
    .set("renderFactorAA", renderFactorAA)
    .set("useVSync", useVSync)
    .set("fpsLimit", fpsLimit)
    .set("showRotAsEuler", showRotAsEuler)
    .set("mouseWheelModifiesSpeed", mouseWheelModifiesSpeed)
    .set("viewportLockMode", viewportLockMode)
    .set("pathSC64Deployer", pathSC64Deployer)
    .set("sc64UploadArgs", sc64UploadArgs)
    .set("sc64SdFolder", sc64SdFolder)
    .set("colliderColor", nlohmann::json::array({
      colliderColor.r, colliderColor.g, colliderColor.b
    }))
    .toString();
  auto prefPath = getPrefsPath();
  printf("Saving prefs to %s\n", prefPath.c_str());
  Utils::FS::saveTextFile(prefPath, json);
}

void Editor::Preferences::addRecentProject(const std::string &path, const std::string &name, const std::string &cardImage)
{
  constexpr size_t MAX_RECENTS = 12;
  std::erase_if(recentProjects, [&](const RecentProject &r) { return isSamePath(r.path, path); });
  recentProjects.insert(recentProjects.begin(), {cleanPath(path), name, cardImage});
  if (recentProjects.size() > MAX_RECENTS) recentProjects.resize(MAX_RECENTS);
}

void Editor::Preferences::removeRecentProject(const std::string &path)
{
  // copy, since 'path' can point into the list that is changed here
  std::erase_if(recentProjects, [path = path](const RecentProject &r) { return isSamePath(r.path, path); });
}

void Editor::Preferences::applyKeymapPreset()
{
  keymap = getCurrentKeymapPreset();
}

Editor::Input::Keymap Editor::Preferences::getCurrentKeymapPreset() const
{
  if (keymapPreset == Input::KeymapPreset::Blender) {
    return Input::blenderKeymap;
  }
  return Input::standardKeymap;
}
