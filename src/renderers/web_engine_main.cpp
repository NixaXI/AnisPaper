#include "renderer_child.h"

#include <malloc.h>

int main(int argc, char **argv) {
  ::mallopt(M_ARENA_MAX, 2);
  ::mallopt(M_MMAP_THRESHOLD, 128 * 1024);
  ::mallopt(M_TRIM_THRESHOLD, 256 * 1024);
  return runRendererChild(argc, argv);
}
