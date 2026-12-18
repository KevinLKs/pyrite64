/**
* @copyright 2026 - Max Bebök
* @license MIT
*/
#include "meshFilter.h"

#include "../../scene/object.h"
#include "../../../utils/regexMatcher.h"

namespace Project::Component::Shared
{
  const std::vector<uint32_t>& MeshFilter::filterT3DM(
    const std::vector<T3DM::Model> &models,
    Object& obj,
    bool withMaterial
  ) {
    cache.clear();
    auto &filter = meshFilter.resolve(obj.propOverrides);
    if(filter.empty())return cache;

    Utils::RegexMatcher matcher{filter};

    uint32_t idx = 0;
    for(auto &mesh : models)
    {
      auto fullName = mesh.name;
      if(withMaterial) {
        fullName += "@" + mesh.materialName;
      }

      if (matcher.matches(fullName)) {
        cache.push_back(idx);
      }
      ++idx;
    }
    return cache;
  }
}
