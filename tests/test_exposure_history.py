"""Run the production meter's menu guards and save-reset code without Skyrim or a GPU."""

import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


SRC = Path(__file__).resolve().parents[1] / "src"
PP = SRC / "Features/PostProcessing"


def between(source, first, last):
    start = source.index(first)
    return source[start:source.index(last, start)]


class TestExposureHistory(unittest.TestCase):
    def test_world_pass_and_save_boundaries(self):
        state = (SRC / "State.h").read_text(encoding="utf-8")
        post = PP.with_suffix(".h").read_text(encoding="utf-8")
        meter = (PP / "HistogramAutoExposure.cpp").read_text(encoding="utf-8")
        local = (PP / "LocalExposure.cpp").read_text(encoding="utf-8")
        code = HARNESS.replace("// MENUS", "\n".join(
            between(state, "bool " + name + "() const", "\n")
            for name in ("IsMainOrLoadingMenuOpen", "IsFullScreenMenuOpen")))
        code = code.replace("// LIFECYCLE", between(
            post, "void GameReset()", "virtual void PostPostLoad()").replace(" override", ""))
        code = code.replace("// RESET", between(
            meter, "void HistogramAutoExposure::ResetMeterHistory()", "void HistogramAutoExposure::SetupResources()"))
        code = code.replace("// PREEXPOSURE", between(
            meter, "float HistogramAutoExposure::GetPreExposure()", "HistogramAutoExposure::ExposureParameters"))
        # Stop each Draw where the resource-dependent work starts. Count only passes that reach it.
        code = code.replace("// HISTOGRAM", between(
            meter, "void HistogramAutoExposure::Draw(", "// Resolve active render dimensions"))
        code = code.replace("// LOCAL", between(
            local, "bool LocalExposure::HasCurrentOutput()", "// Resolve active render dimensions"))
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp)
            (path / "meter.cpp").write_text(code, encoding="utf-8")
            if os.name == "nt":
                if not shutil.which("cl"):
                    self.skipTest("Requires a C++20 developer prompt")
                command = ["cl", "/std:c++20", "/EHsc", "/utf-8", f"/I{PP}", "meter.cpp"]
                binary = path / "meter.exe"
            else:
                compiler = shutil.which(os.getenv("CXX", "c++"))
                if not compiler:
                    self.skipTest("Requires a C++20 compiler")
                command = [compiler, "-std=c++20", f"-I{PP}", "meter.cpp", "-o", "meter"]
                binary = path / "meter"
            subprocess.run(command, cwd=path, check=True)
            subprocess.run([binary], cwd=path, check=True)


HARNESS = r"""
#include "ExposureTiming.h"
#include <array>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <initializer_list>
#include <memory>
struct State {
    uint32_t frameCount = 42;
    bool isMainMenuOpen{}, isLoadingMenuOpen{}, isMapMenuOpen{}, isStatsMenuOpen{};
    struct { unsigned RenderToUI{}; } permutationData;
    // MENUS
};
struct PostProcessing {
    std::atomic_bool referenceInvalidated{}, exposureResetPending{};
    // LIFECYCLE
};
struct D3D11_MAPPED_SUBRESOURCE { void* pData; };
constexpr int D3D11_MAP_READ = 1, D3D11_MAP_FLAG_DO_NOT_WAIT = 2;
bool SUCCEEDED(int value) { return value == 0; }
struct Context {
    unsigned polls = 0;
    int Map(float* old, int, int, int, D3D11_MAPPED_SUBRESOURCE* out) {
        ++polls;
        out->pData = old;
        return 0;
    }
    void Unmap(float*, int) {}
};
namespace globals {
    State* state;
    namespace d3d { Context* context; }
}
struct TextureInfo {};
bool AllShadersReady(std::initializer_list<int*>) { return true; }
struct HistogramAutoExposure {
    PostProcessing* owner;
    int histogramCS{}, histogramAvgCS{}, dispatches{};
    bool resetAdaptation{}, histogramPending{true}, adaptationPending{true};
    float preExposureLuminance = 4, lightningHoldRemaining = 0.17f;
    unsigned preExposureCompletedFrame = 39, historyCount = 12, historyNext = 12;
    int64_t adaptationReadbackFrame = 41;
    std::array<std::unique_ptr<float>, 3> preExposureReadback{};
    struct Readback {
        bool ready = false;
        bool Ready(Context*) const { return ready; }
    };
    std::array<Readback, 3> preExposureCopy{};
    std::array<bool, 3> preExposureReadbackPending{};
    std::array<unsigned, 3> preExposureReadbackFrames{40, 41, 42};
    struct Parameters {
        float ExposureTarget = .18f, CompensationEV = 0;
        struct { float x = .01f, y = 10.f; } LuminanceRange;
    };
    bool IsActive() { return true; }
    Parameters GetExposureParameters() { return {}; }
    void ResetMeterHistory();
    float GetPreExposure();
    void Draw(TextureInfo&);
};
struct LocalExposure {
    uint64_t outputFrame = UINT64_MAX;
    int setupCS{}, downsampleCS{}, blurHorizontalCS{}, blurVerticalCS{}, gridCS{};
    bool HasCurrentOutput() const;
    void Draw(TextureInfo&);
};
// RESET
// PREEXPOSURE
// HISTOGRAM
    ++dispatches;
}
// LOCAL
    outputFrame = state->frameCount;
}
int main() {
    State state;
    Context context;
    globals::state = &state;
    globals::d3d::context = &context;
    PostProcessing post;
    HistogramAutoExposure meter{&post};
    LocalExposure local;
    TextureInfo scene;
    // A world pass can be followed by item UI in the same frame, even when paused.
    meter.Draw(scene);
    local.Draw(scene);
    assert(meter.dispatches == 1 && local.HasCurrentOutput());
    for (unsigned flags = 1; flags < 32; ++flags) {
        state.isMainMenuOpen = flags & 1;
        state.isLoadingMenuOpen = flags & 2;
        state.isMapMenuOpen = flags & 4;
        state.isStatsMenuOpen = flags & 8;
        state.permutationData.RenderToUI = flags & 16;
        meter.Draw(scene);
        local.Draw(scene);
        assert(meter.dispatches == 1 && !local.HasCurrentOutput() && !meter.resetAdaptation);
    }
    state = {};
    assert(local.HasCurrentOutput());
    ++state.frameCount;
    assert(!local.HasCurrentOutput());
    local.Draw(scene);
    assert(local.HasCurrentOutput());
    for (auto& sample : meter.preExposureReadback)
        sample = std::make_unique<float>(8.f);
    meter.preExposureReadbackPending.fill(true);
    assert(meter.GetPreExposure() > 0.04f && context.polls == 0);
    assert(meter.preExposureReadbackPending[0] && meter.preExposureCompletedFrame == 39);
    meter.preExposureCopy[2].ready = true;
    assert(meter.GetPreExposure() < 0.03f && context.polls == 1);
    assert(meter.preExposureCompletedFrame == 42 && !meter.preExposureReadbackPending[2]);
    *meter.preExposureReadback[0] = 2.f;
    *meter.preExposureReadback[1] = 3.f;
    meter.preExposureCopy[0].ready = meter.preExposureCopy[1].ready = true;
    assert(meter.GetPreExposure() < 0.03f && context.polls == 3);
    assert(meter.preExposureCompletedFrame == 42);
    meter.preExposureReadbackPending.fill(true);
    post.GameReset();
    assert(meter.GetPreExposure() == 1.f && context.polls == 3);
    assert(meter.resetAdaptation && meter.lightningHoldRemaining == 0);
    assert(!meter.histogramPending && !meter.adaptationPending && meter.adaptationReadbackFrame == -1);
    assert(!meter.historyCount && !meter.historyNext && !meter.preExposureCompletedFrame);
    meter.resetAdaptation = false;
    meter.Draw(scene);
    assert(meter.dispatches == 2 && !meter.resetAdaptation);
    // A load may straddle a final world frame. Hand-off paths bypass GetPreExposure.
    post.GameLoaded();
    state.isMapMenuOpen = true;
    meter.Draw(scene);
    assert(meter.dispatches == 2 && meter.resetAdaptation);
    state.isMapMenuOpen = false;
    meter.Draw(scene);
    assert(meter.dispatches == 3 && meter.resetAdaptation);
}
"""


if __name__ == "__main__":
    unittest.main()
