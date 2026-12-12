"""Compile the two live SDR functions without the game, SKSE or clipboard code.

Run with a built Linux clang-cl tree and WINEPREFIX set to a test prefix,
or from a Windows developer prompt with DirectXTex on INCLUDE and LIB.
"""

import os
import re
import shlex
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build/local-clang-cl"
FEATURE = ROOT / "src/Features/ScreenshotFeature.cpp"
LIBS = ["DirectXTex.lib", "ole32.lib", "windowscodecs.lib", "uuid.lib", "kernel32.lib"]


def linux_flags():
    # Reuse the local SDK's case-sensitive file overlay and system include paths.
    commands = subprocess.check_output(["ninja", "-C", BUILD, "-t", "commands"], text=True)
    command = next(x for x in commands.splitlines() if "/Features/ScreenshotFeature.cpp" in x and "/c " in x)
    args = iter(shlex.split(command))
    for arg in args:
        if arg in ("/imsvc", "/clang:-ivfsoverlay"):
            yield arg
            yield next(args)
        elif arg.startswith(("--target=", "-fms-compatibility-version=")) or arg.endswith("/vcpkg/include"):
            yield arg


class TestScreenshotSdr(unittest.TestCase):
    def test_round_trip(self):
        source = FEATURE.read_text(encoding="utf-8")
        helpers = [re.search(rf"(?ms)^\t[^\n]* {name}\(.*?^\t\}}", source).group()
                   for name in ("PrepareSdrImage", "SaveSdrScreenshot")]
        flags = ["/MD", "/EHsc", "/std:c++20", "/O2"]
        with tempfile.TemporaryDirectory() as work:
            Path(work, "test.cpp").write_text(SMOKE.replace("// PRODUCTION", "\n".join(helpers)), encoding="utf-8")
            if os.name == "nt":
                if not shutil.which("cl") or not any((Path(p) / "DirectXTex.h").exists()
                                                    for p in os.getenv("INCLUDE", "").split(";")):
                    self.skipTest("Requires the DirectXTex Windows development environment")
                subprocess.run(["cl", *flags, "test.cpp", "/link", *LIBS], check=True, cwd=work)
                runner = [Path(work, "test.exe")]
            else:
                if not ((BUILD / "build.ninja").exists() and shutil.which("wine") and os.getenv("WINEPREFIX")):
                    self.skipTest("Requires a local clang-cl build and a test Wine prefix")
                subprocess.run(["clang-cl", *linux_flags(), *flags, "/clang:-Wno-defaulted-function-deleted",
                                "/c", "test.cpp"], check=True, cwd=work)
                subprocess.run(["lld-link", "/subsystem:console", f"/libpath:{BUILD / 'libcase'}",
                                "test.obj", *LIBS], check=True, cwd=work)
                runner = ["wine", "test.exe"]
            subprocess.run(runner, check=True, cwd=work, timeout=90)


SMOKE = r"""
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <wincodec.h>
#include <DirectXTex.h>
#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstdio>
#include <filesystem>
namespace logger { template<class... T> void error(const char*, T&&...) {} }
// PRODUCTION

bool verify(DXGI_FORMAT format, int width, int height)
{
    DirectX::ScratchImage image;
    if (FAILED(image.Initialize2D(format, width, height, 1, 1)))
        return false;
    const auto source = image.GetImage(0, 0, 0);
    const auto rgb = [](int x, int y) { return std::array{ (x+11*y)&1023, (3*x+17*y)&1023, (1023-x+y)&1023 }; };
    const auto u8 = [](int channel) { return (channel*255 + 511)/1023; };
    for (int y=0; y<height; ++y) {
        auto row = reinterpret_cast<uint32_t*>(source->pixels + y*source->rowPitch);
        for (int x=0; x<width; ++x) {
            auto [r,g,b] = rgb(x,y);
            if (format == DXGI_FORMAT_R10G10B10A2_UNORM)
                row[x] = r | (g<<10) | (b<<20) | (((x+y)&3u)<<30);
            else {
                if (format == DXGI_FORMAT_B8G8R8X8_UNORM)
                    std::swap(r,b);
                row[x] = u8(r) | (u8(g)<<8) | (u8(b)<<16);
            }
        }
    }
    for (bool png : {true,false}) {
        const auto path = png ? L"capture \u03b4.png" : L"capture \u03b4.bmp";
        if (!SaveSdrScreenshot(image,path,png))
            return false;
        DirectX::ScratchImage decoded;
        const auto flags = DirectX::WIC_FLAGS_IGNORE_SRGB | DirectX::WIC_FLAGS_FORCE_RGB;
        if (FAILED(DirectX::LoadFromWICFile(path,flags,nullptr,decoded)))
            return false;
        const auto out = decoded.GetImage(0,0,0);
        if (out->width!=width || out->height!=height || out->format!=DXGI_FORMAT_R8G8B8A8_UNORM)
            return false;
        int worst = 0;
        for (int y=0; y<height; ++y)
            for (int x=0; x<width; ++x) {
                const auto expected = rgb(x,y);
                const auto pixel = out->pixels + out->rowPitch*y + 4*x;
                for (int c=0; c<3; ++c)
                    worst = std::max(worst, std::abs(u8(expected[c])-pixel[c]));
            }
        std::printf("DXGI %d %dx%d %s max error %d\n", format,width,height,png?"png":"bmp",worst);
        if (worst>1)
            return false;
    }
    return !SaveSdrScreenshot(image,L"absent/invalid.png",true);
}

int main()
{
    if (FAILED(CoInitializeEx(nullptr,COINIT_MULTITHREADED)))
        return 2;
    const bool ok = verify(DXGI_FORMAT_R10G10B10A2_UNORM,127,85) &&
                    verify(DXGI_FORMAT_R10G10B10A2_UNORM,2559,1440) &&
                    verify(DXGI_FORMAT_R8G8B8A8_UNORM,127,85) &&
                    verify(DXGI_FORMAT_B8G8R8X8_UNORM,127,85);
    CoUninitialize();
    return ok ? 0 : 1;
}
"""


if __name__ == "__main__":
    unittest.main()
