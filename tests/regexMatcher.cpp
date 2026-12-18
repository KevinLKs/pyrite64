/**
* @copyright 2026 - Max Bebök
* @license MIT
*/
#include "doctest/doctest.h"

#include <atomic>
#include <thread>
#include <vector>

#include "utils/regexMatcher.h"

namespace
{
  int countMatches(const std::string &filter, const std::vector<std::string> &names) {
    Utils::RegexMatcher matcher{filter};
    int count = 0;
    for(auto &name : names)count += matcher.matches(name) ? 1 : 0;
    return count;
  }
}

TEST_SUITE("RegexMatcher")
{
  TEST_CASE("matches mesh names")
  {
    std::vector<std::string> names{"Town_Ground", "Town_Stairs_Col", "Town_Wall@pt_brick"};
    CHECK(countMatches("_Ground", names) == 1);
    CHECK(countMatches("Col$", names) == 1);
    CHECK(countMatches("@pt_[a-z]*$", names) == 1);
    CHECK(countMatches("Nope", names) == 0);
  }

  TEST_CASE("two threads don't disturb each other")
  {
    std::vector<std::string> names{};
    for(int i = 0; i < 250; ++i)names.push_back("Town_c" + std::to_string(i) + (i % 50 ? "_Ground" : "_Col"));

    std::atomic<bool> stop{false};
    std::thread other{[&] {
      while(!stop) {
        countMatches("@pt_[a-z]*$", names);
        countMatches("_Ground", names);
      }
    }};
    int wrong = 0;
    for(int i = 0; i < 20000; ++i)wrong += countMatches("_Col", names) != 5;
    stop = true;
    other.join();
    CHECK(wrong == 0);
  }
}
