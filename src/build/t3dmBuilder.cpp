/**
* @copyright 2025 - Max Bebök
* @license MIT
*/
#include "projectBuilder.h"
#include "../utils/string.h"
#include <filesystem>
#include <unordered_set>
#include <cctype>

#include "../utils/binaryFile.h"
#include "../utils/fs.h"
#include "../utils/logger.h"
#include "../utils/proc.h"
#include "tiny3d/tools/gltf_importer/src/parser.h"
#include "../../n64/engine/include/renderer/material.h"
#include "../n64/ccMapping.h"
#include "../n64/libdragon.h"

namespace fs = std::filesystem;

namespace
{
  // Where a model's asset-index dependencies are kept. Outside filesystem/ (packed whole into
  // the ROM) and build/ (wiped when the asset list changes).
  fs::path modelDepsPath(const fs::path &projectPath, const std::string &outPath)
  {
    return projectPath / ".p64cache" / "model_deps" / (outPath + ".deps");
  }

  constexpr const char* MODEL_DEPS_HEADER = "p64-model-deps 1";

  std::string trimWs(const std::string &str)
  {
    auto start = str.find_first_not_of(" \t\r\n");
    if(start == std::string::npos)return "";
    auto end = str.find_last_not_of(" \t\r\n");
    return str.substr(start, end - start + 1);
  }

  // Resets the recorder even when a conversion throws.
  struct AssetIdxLogScope
  {
    Build::SceneCtx &ctx;
    AssetIdxLogScope(Build::SceneCtx &c, std::vector<std::pair<uint64_t, int64_t>> *log) : ctx{c} { ctx.assetIdxLog = log; }
    ~AssetIdxLogScope() { ctx.assetIdxLog = nullptr; }
  };

  uint32_t getDrawFlags(const Project::Assets::Material &mat)
  {
    uint32_t flags = mat.drawFlags.value;
    if(!mat.isCustom.value || !mat.ccSet.value)return flags;

    constexpr uint32_t USER_FLAGS = T3D::FLAG_CULL_FRONT | T3D::FLAG_CULL_BACK | T3D::FLAG_NO_LIGHT;
    flags = (flags & USER_FLAGS) | T3D::FLAG_DEPTH;

    auto usage = N64::CC::getUsage(mat.cc.value);
    if(usage.tex0 || usage.tex1)flags |= T3D::FLAG_TEXTURED;
    if(usage.shade || mat.fogSet.value || mat.fogToAlpha.value)flags |= T3D::FLAG_SHADED;
    return flags;
  }

  bool matWriter(
    Build::SceneCtx &sceneCtx,
    std::shared_ptr<BinaryFile> f,
    const Project::Assets::Material &mat,
    int &phSlotCount // running placeholder count across the whole model
  ) {
    uint32_t flags = 0;

    auto posStart = f->getPos();
    f->write<uint32_t>(0); // set later
    f->write<uint32_t>(getDrawFlags(mat));

    int placeholders = 0;
    // Drop any placeholder past the runtime slot limit so it is built as a static texture
    // rather than one that references an unregistered slot, which corrupts memory at runtime.
    auto writeTex = [&](const Project::Assets::MaterialTex &tex) {
      bool isPlaceholder = tex.dynType.value != Project::Assets::MaterialTex::DYN_TYPE_NONE;
      bool drop = isPlaceholder && phSlotCount >= Project::Assets::MaterialTex::MAX_PLACEHOLDERS;
      if(drop) {
        Utils::Logger::log("Model exceeds " + std::to_string(Project::Assets::MaterialTex::MAX_PLACEHOLDERS)
          + " texture placeholders, the extra one was disabled", Utils::Logger::LEVEL_ERROR);
      } else if(isPlaceholder) {
        ++placeholders;
        ++phSlotCount;
      }
      Utils::BinaryFile subFile{};
      tex.build(subFile, sceneCtx, drop);
      f->writeArray(subFile.getData().data(), subFile.getSize());
    };

    if(mat.tex0.set.value) {
      flags |= P64::Renderer::Material::FLAG_TEX0;
      writeTex(mat.tex0);
    }
    if(mat.tex1.set.value) {
      flags |= P64::Renderer::Material::FLAG_TEX1;
      writeTex(mat.tex1);
    }

    if(placeholders == 2) {
      flags |= P64::Renderer::Material::FLAG_DUAL_PH;
    }

    if(mat.ccSet.value) {
      flags |= P64::Renderer::Material::FLAG_CC;
      f->write(mat.cc.value);
    }
    if(mat.blenderSet.value) {
      flags |= P64::Renderer::Material::FLAG_BLENDER;
      flags |= P64::Renderer::Material::FLAG_OVERRIDE;
      f->write(mat.blender.value);
    }
    if(mat.fogSet.value) {
      flags |= P64::Renderer::Material::FLAG_FOG;
      flags |= P64::Renderer::Material::FLAG_OVERRIDE;
      f->write(mat.fog.value);
    }
    if(mat.primColorSet.value) {
      flags |= P64::Renderer::Material::FLAG_PRIM;
      auto col = mat.primColor.value * 255.0f;
      f->write((uint8_t)col.r);
      f->write((uint8_t)col.g);
      f->write((uint8_t)col.b);
      f->write((uint8_t)col.a);
    }
    if(mat.envColorSet.value) {
      flags |= P64::Renderer::Material::FLAG_ENV;
      auto col = mat.envColor.value * 255.0f;
      f->write((uint8_t)col.r);
      f->write((uint8_t)col.g);
      f->write((uint8_t)col.b);
      f->write((uint8_t)col.a);
    }

    if(mat.zprimSet.value) {
      flags |= P64::Renderer::Material::FLAG_OVERRIDE;
      flags |= P64::Renderer::Material::FLAG_ZPRIM;
      f->write<int16_t>(mat.zprim.value);
      f->write<int16_t>(mat.zdelta.value);
    }

    if(mat.depthOffsetSet.value) {
      flags |= P64::Renderer::Material::FLAG_T3D_ZOFFSET;
      f->write<int16_t>(mat.depthOffset.value);
    }

    if(mat.vertexFX.value != 0)
    {
      flags |= P64::Renderer::Material::FLAG_T3D_VERT_FX;
      f->write<uint16_t>(mat.tex0.texSize.value[0]);
      f->write<uint16_t>(mat.tex0.texSize.value[1]);
      f->write<uint8_t>(mat.vertexFX.value);
    }

    if(mat.alphaCompSet.value) {
      flags |= P64::Renderer::Material::FLAG_ALPHA_COMP;
      flags |= P64::Renderer::Material::FLAG_OVERRIDE;
      f->write<uint8_t>(mat.alphaComp.value);
    }

    if(mat.k4k5Set.value) {
      flags |= P64::Renderer::Material::FLAG_K4K5;
      f->write<uint8_t>(mat.k4k5.value[0]);
      f->write<uint8_t>(mat.k4k5.value[1]);
    }

    if(mat.primLodSet.value) {
      flags |= P64::Renderer::Material::FLAG_PRIMLOD;
      f->write<uint8_t>(mat.primLod.value);
    }

    if(mat.aaSet.value) {
      flags |= P64::Renderer::Material::FLAG_AA;
      flags |= P64::Renderer::Material::FLAG_OVERRIDE;
      flags |= (mat.aa.value & 0b11) << 19;
    }
    if(mat.ditherSet.value) {
      flags |= P64::Renderer::Material::FLAG_DITHER;
      flags |= P64::Renderer::Material::FLAG_OVERRIDE;
      flags |= (mat.dither.value & 0b1111) << 26;
    }
    if(mat.filterSet.value) {
      flags |= P64::Renderer::Material::FLAG_FILTER;
      flags |= (mat.filter.value & 0b11) << 21;
    }
    if(mat.zmodeSet.value) {
      flags |= P64::Renderer::Material::FLAG_ZMODE;
      flags |= P64::Renderer::Material::FLAG_OVERRIDE;
      flags |= (mat.zmode.value & 0b01) << 23; // depth read  (Material::getZRead)
      flags |= ((mat.zmode.value >> 1) & 1) << 24; // depth write (Material::getZWrite)
    }
    if(mat.perspSet.value) {
      flags |= P64::Renderer::Material::FLAG_PERSP;
      flags |= (mat.persp.value ? 1 : 0) << 25;
    }

    f->posPush();
      f->setPos(posStart);
      f->write(flags);
    f->posPop();

    return true;
  }
}

bool Build::buildT3DCollision(
  Project::Project &project, SceneCtx &sceneCtx,
  const std::unordered_set<std::string> &meshes,
  uint64_t orgUUID,
  uint64_t newUUID
)
{
  auto model = project.getAssets().getEntryByUUID(orgUUID);
  if(!model) {
    Utils::Logger::log("T3DM Collision Build: Model not found!", Utils::Logger::LEVEL_ERROR);
    return false;
  }

  auto fileName = Utils::toHex64(newUUID);
  auto projectPath = fs::path{project.getPath()};
  auto outPath = projectPath / "filesystem" / fileName;

  Project::AssetManagerEntry entry{
    .name = model->name,
    .path = model->path,
    .outPath = "filesystem/" + fileName,
    .romPath = "rom:/" + fileName,
    .type = Project::FileType::UNKNOWN,
  };
  entry.conf.uuid = newUUID;

  sceneCtx.collisionFiles.insert(fileName);
  // register as a ROM filesystem input, so a changed collision file triggers a DFS repack
  sceneCtx.files.push_back("filesystem/" + fileName);

  // The file name is a hash of the model UUID and the selected meshes, and the
  // collision data depends only on the GLB, so an output newer than the GLB is up to date.
  if(fs::exists(outPath) && Utils::FS::getFileAge(model->path) < Utils::FS::getFileAge(outPath)) {
    sceneCtx.addAsset(entry);
    return true;
  }

  Utils::Logger::log("Building collision: " + model->name + " -> " + fileName);

  auto collData = Build::buildCollision(model->path, meshes);
  collData.writeToFile(outPath.string());

  fs::path mkAsset = fs::path{project.conf.pathN64Inst} / "bin" / "mkasset";
  std::string cmd = mkAsset.string() + " -c 1";;
  cmd += " -o \"" + outPath.parent_path().string() + "\"";
  cmd += " \"" + outPath.string() + "\"";

  if(!sceneCtx.toolchain.runCmdSyncLogged(cmd)) {
    return false;
  }

  sceneCtx.addAsset(entry);

  return true;
}

bool Build::buildT3DMAssets(Project::Project &project, SceneCtx &sceneCtx)
{
  fs::path mkAsset = fs::path{project.conf.pathN64Inst} / "bin" / "mkasset";
  auto &models = sceneCtx.project->getAssets().getTypeEntries(Project::FileType::MODEL_3D);
  auto projectPath = fs::path{project.getPath()};

  size_t modelIdx = 0;
  size_t converted = 0;
  for (auto &listed : models)
  {
    ++modelIdx;
    auto t3dmPath = projectPath / listed.outPath;
    auto t3dmDir = t3dmPath.parent_path();

    sceneCtx.files.push_back(Utils::FS::toUnixPath(listed.outPath));

    if(assetBuildNeeded(listed, t3dmPath))
    {
      Utils::Logger::log("  Converting model " + std::to_string(modelIdx) + "/" + std::to_string(models.size())
        + ": " + listed.name);

      // Models are loaded on demand, only the ones that actually need converting are parsed.
      auto *loaded = sceneCtx.project->getAssets().getEntryByUUID(listed.getUUID());
      if(!loaded) {
        Utils::Logger::log("Model asset vanished during build: " + listed.path, Utils::Logger::LEVEL_ERROR);
        return false;
      }
      auto &model = *loaded;
      ++converted;

      fs::create_directories(t3dmDir);

      T3DM::Config config{
        .globalScale = model.model.autoBaseScale,
        .createBVH = model.conf.gltfBVH,
        .verbose = false,
        .assetPath = "assets/",
        .assetPathFull = fs::absolute(project.getPath() + "/assets").string(),
        .projectPath = projectPath,
      };

      auto &t3dm = model.model.t3dm;

      int phSlotCount = 0; // placeholder slots used so far across this model's materials
      config.materialWriter = [&sceneCtx, &model, &phSlotCount](std::shared_ptr<BinaryFile> f, const T3DM::Material &material, uint32_t matIdx) {
        auto pyriteMat = model.model.materials.find(material.name);
        if(pyriteMat != model.model.materials.end()) {
          printf("Using custom material writer for '%s'\n", material.name.c_str());
          return matWriter(sceneCtx, f, pyriteMat->second, phSlotCount);
        }
        throw std::runtime_error("Missing material: " + material.name);
      };

      // drop the old dependency list first: if this conversion fails, the model must not look up to date
      auto depsPath = modelDepsPath(projectPath, listed.outPath);
      std::error_code depsEc{};
      fs::remove(depsPath, depsEc);

      std::vector<std::pair<uint64_t, int64_t>> idxLog{};
      {
        AssetIdxLogScope logScope{sceneCtx, &idxLog};
        T3DM::writeT3DM(config, t3dm, t3dmPath.string().c_str());
      }

      int compr = (int)model.conf.compression - 1;
      if(compr < 0)compr = 1; // @TODO: pull default compression level

      std::string cmd = mkAsset.string() + " -c " + std::to_string(compr);
      cmd += " -o \"" + t3dmDir.string() + "\"";
      cmd += " \"" + t3dmPath.string() + "\"";

      if(!sceneCtx.toolchain.runCmdSyncLogged(cmd)) {
        return false;
      }

      std::string deps = std::string{MODEL_DEPS_HEADER} + "\n";
      for(auto &[uuid, idx] : idxLog) {
        deps += std::to_string(uuid) + " " + std::to_string(idx) + "\n";
      }
      fs::create_directories(depsPath.parent_path(), depsEc);
      Utils::FS::saveTextFile(depsPath, deps);
    }

    // search for all files containing *.sdata
    for (const auto &entry : fs::directory_iterator{t3dmDir}) {
      if (entry.is_regular_file()) {
        auto path = entry.path();
        auto name = entry.path().filename();

        if (path.extension() == ".sdata") {
          auto fileName = t3dmPath.stem().string();
          if (name.string().starts_with(fileName)) {
            // path relative to project
            auto relPath = fs::relative(path, projectPath).string();
            sceneCtx.files.push_back(Utils::FS::toUnixPath(relPath));
          }
        }
      }
    }
  }

  Utils::Logger::log("3D models: " + std::to_string(converted) + " converted, "
    + std::to_string(models.size() - converted) + " up to date");
  return true;
}

void Build::invalidateModelsForAssetList(Project::Project &project, SceneCtx &sceneCtx)
{
  // A built model stores its textures as asset-table indices, so when the asset list changes a model
  // is only still valid if every index it looked up is unchanged. Each conversion records those
  // lookups (see modelDepsPath); a model with no record, a malformed one, or any moved index is
  // deleted here so the normal up-to-date check rebuilds it.
  auto &models = project.getAssets().getTypeEntries(Project::FileType::MODEL_3D);
  auto projectPath = fs::path{project.getPath()};

  auto pathKey = [](const fs::path &p) {
    auto str = fs::absolute(p).lexically_normal().generic_string();
    for(auto &c : str)c = (char)std::tolower((unsigned char)c);
    return str;
  };

  // built models whose source is gone (removed, moved or excluded) would still be packed into the ROM
  std::unordered_set<std::string> modelOutputs{};
  for(auto &listed : models) {
    if(!listed.outPath.empty())modelOutputs.insert(pathKey(projectPath / listed.outPath));
  }
  size_t orphans = 0;
  {
    std::error_code ec{};
    std::vector<fs::path> toRemove{};
    for(const auto &entry : fs::recursive_directory_iterator(projectPath / "filesystem", ec)) {
      if(entry.is_regular_file() && entry.path().extension() == ".t3dm" && !modelOutputs.contains(pathKey(entry.path()))) {
        toRemove.push_back(entry.path());
      }
    }
    for(auto &path : toRemove) {
      fs::remove(path, ec);
      ++orphans;
    }
  }

  size_t kept = 0, rebuilt = 0;
  for(auto &listed : models)
  {
    if(listed.outPath.empty())continue;
    auto t3dmPath = projectPath / listed.outPath;
    if(!fs::exists(t3dmPath))continue; // will be built anyway

    bool valid = false;
    auto depsPath = modelDepsPath(projectPath, listed.outPath);
    if(fs::exists(depsPath))
    {
      auto lines = Utils::splitString(Utils::FS::loadTextFile(depsPath), '\n');
      valid = !lines.empty() && trimWs(lines[0]) == MODEL_DEPS_HEADER;
      for(size_t i=1; valid && i<lines.size(); ++i)
      {
        auto line = trimWs(lines[i]);
        if(line.empty())continue;
        auto space = line.find(' ');
        if(space == std::string::npos) { valid = false; break; }
        try {
          uint64_t uuid = std::stoull(line.substr(0, space));
          int64_t idx = std::stoll(line.substr(space + 1));
          auto it = sceneCtx.assetUUIDToIdx.find(uuid);
          int64_t idxNow = it == sceneCtx.assetUUIDToIdx.end() ? -1 : (int64_t)it->second;
          if(idxNow != idx)valid = false;
        } catch(...) {
          valid = false;
        }
      }
    }

    if(valid) {
      ++kept;
    } else {
      std::error_code ec{};
      fs::remove(t3dmPath, ec);
      ++rebuilt;
    }
  }

  Utils::Logger::log("Asset list changed: " + std::to_string(kept) + " models keep their asset indices, "
    + std::to_string(rebuilt) + " will be rebuilt, " + std::to_string(orphans) + " unused removed");
}