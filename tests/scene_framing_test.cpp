#include "WallpaperEngine/Render/WallpaperState.h"

#include <cmath>
#include <cstdio>
#include <vector>

using WallpaperEngine::Render::WallpaperState;

namespace {

struct Case {
    int vw;
    int vh;
    int pw;
    int ph;
};

bool approx(float a, float b, float eps = 1e-3f) {
    return std::fabs(a - b) <= eps;
}

} // namespace

int main() {
    // Aspect ratios that previously triggered integer truncation in ZoomFillUVs
    // (e.g. int(1694 * (1920.0f / 1694.0f)) == 1919 != 1920), causing negative
    // UVs and horizontal stretching, plus portrait/ultrawide/exact-16:9 cases.
    const std::vector<Case> cases = {
        {1920, 1080, 1694, 1500},
        {1920, 1080, 1546, 1060},
        {1920, 1080, 5900, 4000},
        {1920, 1080, 3812, 2160},
        {1920, 1080, 2713, 1533},
        {1920, 1080, 4090, 2160},
        {1920, 1080, 900, 1100},
        {1920, 1080, 1728, 3840},
        {1920, 1080, 3840, 1080},
        {1920, 1080, 1920, 1080},
        {960, 540, 1694, 1500},
        {960, 540, 914, 514},
    };

    for (const Case& c : cases) {
        const float targetAspect = static_cast<float>(c.vw) / static_cast<float>(c.vh);

        // 1. ZoomFillUVs: must always crop strictly within [0, 1], centered,
        // preserving viewport aspect ratio.
        {
            WallpaperState state(WallpaperState::TextureUVsScaling::ZoomFillUVs, 0);
            state.updateState(glm::ivec4(0, 0, c.vw, c.vh), true, c.pw, c.ph);
            const auto uvs = state.getTextureUVs();
            const float uSpan = uvs.uend - uvs.ustart;
            const float vSpan = uvs.vend - uvs.vstart;
            if (uvs.ustart < -1e-5f || uvs.uend > 1.0f + 1e-5f ||
                uvs.vstart < -1e-5f || uvs.vend > 1.0f + 1e-5f ||
                uSpan <= 0.0f || vSpan <= 0.0f) {
                std::fprintf(stderr,
                             "FAIL ZoomFillUVs out-of-range (%dx%d -> %dx%d): u=[%.6f,%.6f] v=[%.6f,%.6f]\n",
                             c.pw, c.ph, c.vw, c.vh, uvs.ustart, uvs.uend, uvs.vstart, uvs.vend);
                return 1;
            }
            if (!approx(uvs.ustart + uvs.uend, 1.0f, 1e-4f) ||
                !approx(uvs.vstart + uvs.vend, 1.0f, 1e-4f)) {
                std::fprintf(stderr, "FAIL ZoomFillUVs uncentered (%dx%d -> %dx%d)\n",
                             c.pw, c.ph, c.vw, c.vh);
                return 2;
            }
            const float croppedAspect = (uSpan * static_cast<float>(c.pw)) /
                                        (vSpan * static_cast<float>(c.ph));
            if (!approx(croppedAspect, targetAspect, 2e-3f)) {
                std::fprintf(stderr,
                             "FAIL ZoomFillUVs aspect (%dx%d -> %dx%d): got %.6f want %.6f\n",
                             c.pw, c.ph, c.vw, c.vh, croppedAspect, targetAspect);
                return 3;
            }
        }

        // 2. ZoomFitUVs: one axis stays [0, 1], the other extends symmetrically
        // outside [0, 1] (letterbox/pillarbox), preserving aspect ratio.
        {
            WallpaperState state(WallpaperState::TextureUVsScaling::ZoomFitUVs, 0);
            state.updateState(glm::ivec4(0, 0, c.vw, c.vh), true, c.pw, c.ph);
            const auto uvs = state.getTextureUVs();
            const float uSpan = uvs.uend - uvs.ustart;
            const float vSpan = uvs.vend - uvs.vstart;
            if (uSpan < 1.0f - 1e-4f || vSpan < 1.0f - 1e-4f) {
                std::fprintf(stderr,
                             "FAIL ZoomFitUVs cropped instead of fit (%dx%d -> %dx%d): u=[%.6f,%.6f] v=[%.6f,%.6f]\n",
                             c.pw, c.ph, c.vw, c.vh, uvs.ustart, uvs.uend, uvs.vstart, uvs.vend);
                return 4;
            }
            if (!approx(uvs.ustart + uvs.uend, 1.0f, 1e-4f) ||
                !approx(uvs.vstart + uvs.vend, 1.0f, 1e-4f)) {
                std::fprintf(stderr, "FAIL ZoomFitUVs uncentered (%dx%d -> %dx%d)\n",
                             c.pw, c.ph, c.vw, c.vh);
                return 5;
            }
            const float fitAspect = (uSpan * static_cast<float>(c.pw)) /
                                    (vSpan * static_cast<float>(c.ph));
            if (!approx(fitAspect, targetAspect, 2e-3f)) {
                std::fprintf(stderr,
                             "FAIL ZoomFitUVs aspect (%dx%d -> %dx%d): got %.6f want %.6f\n",
                             c.pw, c.ph, c.vw, c.vh, fitAspect, targetAspect);
                return 6;
            }
        }
    }

    std::printf("scene_framing_test: PASS (%zu cases)\n", cases.size());
    return 0;
}
