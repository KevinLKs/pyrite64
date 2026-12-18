/**
* @copyright 2026 - Max Bebök
* @license MIT
*/
#pragma once

#include <mutex>
#include <string>
#include "tiny-regex-c/re.h"

namespace Utils
{
  /**
   * Matches strings against a pattern with tiny-regex.
   * The library compiles every pattern into one shared static buffer, so the build thread
   * and the editor window must not use it at once. This holds a lock for its whole lifetime:
   * keep it short-lived, and only create one at a time per thread.
   */
  class RegexMatcher
  {
    private:
      static inline std::mutex mtx{};
      std::lock_guard<std::mutex> lock{mtx};
      re_t pattern{};

    public:
      explicit RegexMatcher(const std::string &regex) : pattern{re_compile(regex.c_str())} {}

      RegexMatcher(const RegexMatcher&) = delete;
      RegexMatcher& operator=(const RegexMatcher&) = delete;

      bool matches(const std::string &text) const {
        int length{};
        return re_matchp(pattern, text.c_str(), &length) != -1;
      }
  };
}
