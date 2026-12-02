#include "metal_vertex_constant_arena_tests.h"
int main(int argc, char **argv) {
    @autoreleasepool {
        [NSApplication sharedApplication];
        try {
            if (argc == 2 && !std::strcmp(argv[1], "--cache"))
                DarkRecomp::MetalVertexConstantArenaRegression::runCache();
            else
                DarkRecomp::MetalVertexConstantArenaRegression::run();
            std::fprintf(stderr, "[MetalVertexConstantArenaTests] PASS raw4096, tail255, same-encoder fallback, held3, partial proof/depth/query\n");
            return 0;
        } catch (const std::exception &e) {
            std::fprintf(stderr, "[MetalVertexConstantArenaTests] FAIL %s\n", e.what());
            return 1;
        }
    }
}
