/**
* @copyright 2025 - Max Bebök
* @license MIT
*/
#include "../project/scene/object.h"
#include "n64Mesh.h"
#include "../context.h"
#include "../project/assetManager.h"
#include <filesystem>
#include <algorithm>
#include <cmath>
#include <cstdint>

#include "scene.h"
#include "../shader/defines.h"
#include "n64/n64Material.h"

namespace fs = std::filesystem;
extern SDL_GPUSampler *texSamplerRepeat; // @TODO make sampler manager? is this even needed?

namespace
{
  constinit glm::vec4 lastPrim{};
  constinit glm::vec4 lastEnv{};
}

void Renderer::N64Mesh::fromT3DM(const Project::Assets::Model3D &model3d, Project::AssetManager &assetManager, bool includeNoMaterial)
{
  loaded = false;
  mesh.vertices.clear();
  mesh.indices.clear();
  parts.clear();

  auto &t3dmData = model3d.t3dm;
  mesh.vertexScale = model3d.autoBaseScale > 0.0f ? 1.0f / model3d.autoBaseScale : 1.0f;
  auto &models = includeNoMaterial ? t3dmData.modelsNoMat : t3dmData.models;
  parts.resize(models.size());
  auto part = parts.begin();

  uint16_t idx = 0;
  for (auto &model : models)
  {
    part->indicesOffset = mesh.indices.size();
    part->indicesCount = model.triangles.size() * 3;

    part->materialName = model.materialName;
    part->texBindings[0].texture = assetManager.getFallbackTexture()->getGPUTex();
    part->texBindings[0].sampler = texSamplerRepeat;
    part->texBindings[1] = part->texBindings[0];

    //model.material.colorCombiner
    for (auto &tri : model.triangles) {

      // UVs are S10.5 int16 and wrap past +-1024 texels. On hardware the RSP builds the
      // texture slopes from 16-bit differences, so a triangle whose corners straddle the
      // wrap still samples correctly. The preview shader interpolates them as plain
      // numbers, which squeezes ~2000 texels into that triangle (fine stripes on large
      // world-planar maps). Unwrap the corners relative to the first one like the RSP
      // does, then move the triangle back into int16 range by whole 512-texel steps
      // (a multiple of every N64 texture's repeat, mirrored ones included).
      int32_t triUV[3][2];
      bool outOfRange = false;
      for (int c = 0; c < 2; ++c) {
        int32_t base = (c == 0) ? tri.vert[0].s : tri.vert[0].t;
        int32_t lo = base, hi = base;
        for (int v = 0; v < 3; ++v) {
          int32_t raw = (c == 0) ? tri.vert[v].s : tri.vert[v].t;
          int32_t val = base + (int16_t)(uint16_t)(raw - base);
          triUV[v][c] = val;
          lo = std::min(lo, val); hi = std::max(hi, val);
        }
        if (lo < INT16_MIN || hi > INT16_MAX) {
          constexpr int32_t STEP = 512 * 32;
          int32_t mid = (lo + hi) / 2;
          int32_t shift = (int32_t)std::floor((double)mid / STEP + 0.5) * STEP;
          for (int v = 0; v < 3; ++v) triUV[v][c] -= shift;
          outOfRange = true;
        }
      }

      int vertIdx = 0;
      for (auto &vert : tri.vert) {
        const int32_t uvS = outOfRange ? triUV[vertIdx][0] : vert.s;
        const int32_t uvT = outOfRange ? triUV[vertIdx][1] : vert.t;
        ++vertIdx;

        uint8_t r = (vert.rgba >> 24) & 0xFF;
        uint8_t g = (vert.rgba >> 16) & 0xFF;
        uint8_t b = (vert.rgba >> 8) & 0xFF;
        uint8_t a = (vert.rgba >> 0) & 0xFF;

        mesh.vertices.push_back({
          {vert.pos[0], vert.pos[1], vert.pos[2]},
          vert.norm,
          {r,g,b,a},
          glm::ivec2(uvS, uvT),
          {(int16_t)vert.boneIndex, 0},
        });
        /*printf("v: %d,%d,%d norm: %d uv: %d,%d col: %08X\n",
          vert.pos[0], vert.pos[1], vert.pos[2],
          vert.norm,
          vert.s, vert.t,
          vert.rgba
        );*/
      }

      mesh.indices.push_back(idx++);
      mesh.indices.push_back(idx++);
      mesh.indices.push_back(idx++);
    }

    ++part;
  }
}

void Renderer::N64Mesh::recreate(Renderer::Scene &sc) {
  scene = &sc;
  mesh.recreate(sc);
  loaded = true;
}

void Renderer::N64Mesh::draw(
  SDL_GPURenderPass* pass, SDL_GPUCommandBuffer *cmdBuff, UniformsObject &uniforms,
  const ObjectRef &ref
) {
  if (!scene)return;

  uint32_t flagsGlobal = uniforms.mat.flags & (LIGHT_MODE_ADD | FOG_TO_ALPHA | FOG_BLEND);
  glm::vec4 fogColor = uniforms.mat.fogColor;
  glm::vec2 fogRange = uniforms.mat.fogRange;

  int boundPipeline = -1;

  auto drawPart = [&](MeshPart &part)
  {
    uint32_t blender = uniforms.mat.blender.x;

    bool depthRead = ref.layerDepthRead;
    bool depthWrite = ref.layerDepthWrite;
    uint32_t flags = flagsGlobal;

    uint32_t slotIdx = 0;
    auto matEntry = ref.model->materials.find(part.materialName);
    if(matEntry != ref.model->materials.end()) {
      auto mat = matEntry->second;

      // Material Instance slots are numbered across the whole model in material order
      // (MaterialInstance::validateWithModel), so start at the number of dynamic textures in the
      // materials before this one. Starting every material at 0 made each placeholder preview slot 0's
      // texture (e.g. Mewtwo's forehead decal, slot 1, showed his eye).
      for(auto it = ref.model->materials.begin(); it != matEntry; ++it) {
        if(it->second.tex0.dynType.value)++slotIdx;
        if(it->second.tex1.dynType.value)++slotIdx;
      }

      auto resolveTex = [&](Project::Assets::MaterialTex &tex, int texBinding)
      {
        if (tex.set.value) {
          if(tex.dynType.value == tex.DYN_TYPE_FULL && slotIdx < 8) {
            tex = ref.matInstance->texSlots[slotIdx];
          }
          else if(tex.dynType.value == tex.DYN_TYPE_TILE && slotIdx < 8) {
            tex.offset = ref.matInstance->texSlots[slotIdx].offset;
          }
        }
        if(tex.dynType.value)++slotIdx;
        if (tex.set.value) {
          auto texEntry = ctx.project->getAssets().getEntryByUUID(tex.texUUID.value);
          if (texEntry && texEntry->texture) {
            part.texBindings[texBinding].texture = texEntry->texture->getGPUTex();
            if(scene->getStats() && !ref.isCollision) {
              scene->getStats()->textures.insert(tex.texUUID.value);
            }
          }
        }
      };

      if(ref.matInstance)
      {
        resolveTex(mat.tex0, 0);
        resolveTex(mat.tex1, 1);
        N64Material::convert(part, mat);
      }

      if(mat.fogSet.value && (flags & FOG_TO_ALPHA)) {
        flags &= ~FOG_BLEND;
        if(mat.fog.value != 0)flags |= FOG_BLEND;
      }

      if(mat.zmodeSet.value) {
        depthRead  = mat.zmode.value & 0b01;
        depthWrite = mat.zmode.value & 0b10;
      }
    }

    if(ref.matInstance && ref.matInstance->setDepth.resolve(ref.obj)) {
      auto zmode = ref.matInstance->depth.resolve(ref.obj);
      depthRead  = zmode & 0b01;
      depthWrite = zmode & 0b10;
    }

    if(int idx = Scene::n64PipelineIdx(depthRead, depthWrite); idx != boundPipeline) {
      scene->getN64Pipeline(depthRead, depthWrite).bind(pass);
      boundPipeline = idx;
    }


    if(ref.matInstance)
    {
      if(part.material.flags & UniformN64Material::FLAG_SET_PRIM_COL) {
        lastPrim = part.material.colPrim;
      } else {
        if(ref.matInstance->setPrim.resolve(ref.obj)) {
          lastPrim = ref.matInstance->prim.resolve(ref.obj);
        }
      }

      if(part.material.flags & UniformN64Material::FLAG_SET_ENV_COL) {
        lastEnv = part.material.colEnv;
      } else {
        if(ref.matInstance->setEnv.resolve(ref.obj)) {
          lastEnv = ref.matInstance->env.resolve(ref.obj);
        }
      }
    }

    uniforms.mat = part.material;
    uniforms.mat.colPrim = lastPrim;
    uniforms.mat.colEnv = lastEnv;
    uniforms.mat.blender.x = blender;
    uniforms.mat.flags |= flags;
    uniforms.mat.fogColor = fogColor;
    uniforms.mat.fogRange = fogRange;

    // @TODO: move out

    uint32_t MAX_LIGHTS = uniforms.mat.lightColor.size();

    const auto &lights = scene->getLights();
    int lightIdx = 0;
    for (auto &light : lights) {
      if (light.type == 0) {
        uniforms.mat.ambientColor = light.color;
      } else {
        if (lightIdx < (int)MAX_LIGHTS)
        {
          if(light.type == 2) {// point light
            uniforms.mat.lightDir[lightIdx] = light.pos;
            uniforms.mat.lightDir[lightIdx].w = light.size;
          } else {
            uniforms.mat.lightDir[lightIdx] = glm::vec4(light.dir, 0);
          }

          uniforms.mat.lightColor[lightIdx] = light.color;
          ++lightIdx;
        }
      }
    }

    if(ref.isCollision) {
      uniforms.mat.flags |= DRAW_SHADER_COLLISION;
    } else {
      uniforms.mat.flags &= ~DRAW_SHADER_COLLISION;
    }

    SDL_BindGPUFragmentSamplers(pass, 0, part.texBindings, 2);

    if(ref.wireOnly) {
      scene->getN64WirePipeline().bind(pass);
      boundPipeline = -1; // next part has to re-bind its regular pipeline
      uniforms.mat.flags |= DRAW_SHADER_COLLISION;
      SDL_PushGPUVertexUniformData(cmdBuff, 1, &uniforms, sizeof(uniforms));
      SDL_PushGPUFragmentUniformData(cmdBuff, 0, &uniforms, sizeof(uniforms));
      mesh.draw(pass, part.indicesOffset, part.indicesCount);
      return;
    }

    SDL_PushGPUVertexUniformData(cmdBuff, 1, &uniforms, sizeof(uniforms));
    SDL_PushGPUFragmentUniformData(cmdBuff, 0, &uniforms, sizeof(uniforms));

    mesh.draw(pass, part.indicesOffset, part.indicesCount);

    if(ref.isCollision)return;

    if(auto stats = scene->getStats()) {
      stats->triangles += part.indicesCount / 3;
      ++stats->drawCalls;
    }

    if(scene->isWireframeOverlay()) {
      // same geometry again as lines, the collision shading gives a flat, normal-tinted color
      scene->getN64WirePipeline().bind(pass);
      uniforms.mat.flags |= DRAW_SHADER_COLLISION;
      SDL_PushGPUVertexUniformData(cmdBuff, 1, &uniforms, sizeof(uniforms));
      SDL_PushGPUFragmentUniformData(cmdBuff, 0, &uniforms, sizeof(uniforms));
      mesh.draw(pass, part.indicesOffset, part.indicesCount);
      uniforms.mat.flags &= ~DRAW_SHADER_COLLISION;
      // restore the regular pipeline, later draws (and the next part) expect it bound
      scene->getN64Pipeline(depthRead, depthWrite).bind(pass);
    }
  };

  if(ref.partsIndices.empty())
  {
    for (auto &part : parts) {
      drawPart(part);
    }
  } else {
    for (auto idx : ref.partsIndices) {
      if (idx < parts.size()) {
        drawPart(parts[idx]);
      }
    }
  }
  //mesh.draw(pass);
}
