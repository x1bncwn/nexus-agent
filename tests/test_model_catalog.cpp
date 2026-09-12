// Pins model_catalog.h context-length resolution: known models get their real
// window, unknown ids return 0, empty returns 0, longest-match wins.
#include <cstdio>
#include <string>

#include "model_catalog.h"

static int failures = 0;
#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
      ++failures;                                                      \
    }                                                                  \
  } while (0)

int main() {
  using nexus::catalogContextLength;

  CHECK(catalogContextLength("") == 0);
  CHECK(catalogContextLength("totally-unknown/model/v1") == 0);
  CHECK(catalogContextLength("openai/whisper-1") == 0);

  CHECK(catalogContextLength("deepseek-ai/deepseek-v4-pro-0813") == 1000000);
  CHECK(catalogContextLength("deepseek-ai/deepseek-v4-flash-0731") == 1000000);
  CHECK(catalogContextLength("deepseek-ai/deepseek-v3.2") == 1000000);
  CHECK(catalogContextLength("deepseek-ai/deepseek-r1") == 128000);
  CHECK(catalogContextLength("deepseek-ai/deepseek-coder-6.7b-instruct") == 128000);
  CHECK(catalogContextLength("qwen/qwen3-coder") == 200000);
  CHECK(catalogContextLength("google/gemma-2-2b") == 8192);
  CHECK(catalogContextLength("meta/llama-4-maverick") == 200000);

  if (failures == 0) std::printf("model_catalog tests PASSED\n");
  return failures == 0 ? 0 : 1;
}