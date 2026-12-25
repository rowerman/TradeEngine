#include "te/tracing/config.h"

#include <cstring>

#if defined(__GNUC__) || defined(__clang__)
static_assert(__cplusplus >= 202002L, "The smoke test must use C++20 or newer");
#endif

int main(int argc, char** argv) {
  if (argc != 2) {
    return 2;
  }

  bool expected_enabled;
  if (std::strcmp(argv[1], "0") == 0) {
    expected_enabled = false;
  } else if (std::strcmp(argv[1], "1") == 0) {
    expected_enabled = true;
  } else {
    return 2;
  }
  return (TE_TRACING_ENABLED == 1) == expected_enabled ? 0 : 1;
}
