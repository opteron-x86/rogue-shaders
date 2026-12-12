"""Exercise RS streaming decisions and chained creation hooks without a GPU or Skyrim."""

import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


TS = Path(__file__).resolve().parents[1] / "src/Features/TextureStreaming"


def between(source, first, last):
    start = source.index(first)
    return source[start:source.index(last, start)]


class TestTiledTexture(unittest.TestCase):
    def test_tiled_ownership(self):
        header = (TS / "TextureBudgetManager.h").read_text(encoding="utf-8")
        budget = (TS / "TextureBudgetManager.cpp").read_text(encoding="utf-8")
        worker = (TS / "MipStreamWorker.cpp").read_text(encoding="utf-8")
        hooks = TS.with_suffix(".cpp").read_text(encoding="utf-8")
        code = HARNESS.replace("// TILED", between(
            header, "constexpr bool IsTiledTexture(", "/** @brief Checks descriptor-level"))
        code = code.replace("// ELIGIBILITY", between(
            budget, "bool IsDescEligibleForStreaming(", "TextureCategory ClassifyTexturePath("))
        code = code.replace("// REPORT", between(
            worker, "void ReportTiledTextureOnce()", "bool IsProtectedCharacterFeature("))
        code = code.replace("// RECORDS", between(
            worker, "bool MipStreamWorker::ExcludeTiledTexture(", "void MipStreamWorker::OnNiSourceTextureDestroyed("))
        code = code.replace("// REGISTRATION", between(
            worker, "D3D11_TEXTURE2D_DESC texDesc{};", "D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};"))
        code = code.replace("// RESTREAM", between(
            worker, "D3D11_TEXTURE2D_DESC actual{};", "Util::SetResourceName(newTex.get()"))
        code = code.replace("// INVALIDATE", between(
            hooks, "void EraseStalePendingIfNonTrimmed(", "struct ID3D11Device_CreateTexture2D"))
        code = code.replace("// CREATE", between(
            hooks, "D3D11_TEXTURE2D_DESC trimmedDesc = *a_desc;", "const uint64_t actualBytes ="))
        code = code.replace("// VIEW", between(
            hooks, "D3D11_TEXTURE2D_DESC liveDesc{};", "\n\t\t\t\t}\n"))
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp)
            (path / "tiled.cpp").write_text(code, encoding="utf-8")
            if os.name == "nt":
                if not shutil.which("cl"):
                    self.skipTest("Requires a C++20 developer prompt")
                command = ["cl", "/std:c++20", "/EHsc", "/utf-8", "tiled.cpp"]
                binary = path / "tiled.exe"
            else:
                compiler = shutil.which(os.getenv("CXX", "c++"))
                if not compiler:
                    self.skipTest("Requires a C++20 compiler")
                command = [compiler, "-std=c++20", "tiled.cpp", "-o", "tiled"]
                binary = path / "tiled"
            subprocess.run(command, cwd=path, check=True)
            subprocess.run([binary], cwd=path, check=True)


HARNESS = r"""
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <mutex>
#include <unordered_map>

using UINT = uint32_t;
using HRESULT = int;
bool SUCCEEDED(HRESULT result) { return result >= 0; }
bool FAILED(HRESULT result) { return result < 0; }
constexpr UINT D3D11_RESOURCE_MISC_TILED = 0x40000, D3D11_RESOURCE_MISC_RESOURCE_CLAMP = 0x80,
    D3D11_RESOURCE_MISC_TEXTURECUBE = 4, D3D11_RESOURCE_MISC_GENERATE_MIPS = 1,
    D3D11_RESOURCE_MISC_SHARED = 2, D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX = 256,
    D3D11_RESOURCE_MISC_SHARED_NTHANDLE = 2048, D3D11_BIND_RENDER_TARGET = 32,
    D3D11_BIND_DEPTH_STENCIL = 64, D3D11_BIND_UNORDERED_ACCESS = 128,
    D3D11_USAGE_STAGING = 3, D3D11_USAGE_DYNAMIC = 2, kMinEligibleDimension = 1024;
struct D3D11_TEXTURE2D_DESC {
    UINT Width=2048, Height=2048, MipLevels=12, ArraySize=1, BindFlags=8, MiscFlags=0, Usage=0, Format=77;
    struct { UINT Count=1; } SampleDesc;
};
struct D3D11_SUBRESOURCE_DATA { const void* pSysMem=this; UINT SysMemPitch=16; };
struct D3D11_SHADER_RESOURCE_VIEW_DESC { struct { UINT MostDetailedMip=0, MipLevels=12; } Texture2D; };
struct ID3D11Texture2D {
    D3D11_TEXTURE2D_DESC desc{};
    int refs=1;
    void GetDesc(D3D11_TEXTURE2D_DESC* d) { *d=desc; }
    void Release() { --refs; }
    ID3D11Texture2D* get() { return this; }
    ID3D11Texture2D* operator->() { return this; }
};
using ID3D11Resource = ID3D11Texture2D;
bool IsBlockCompressedFormat(UINT f) { return f == 77; }
UINT ComputeEffectiveMipLevels(UINT, UINT, UINT levels) { return levels; }
namespace logger { int count=0; void info(const char*) { ++count; } }
namespace texture_streaming {
    // TILED
    // ELIGIBILITY
    // REPORT
    struct Record { UINT mipSkip, actualMipLevels; };
    struct MipStreamWorker {
        std::atomic_uint trimmedRecordCount_{};
        mutable std::mutex pendingMutex_;
        std::unordered_map<ID3D11Texture2D*, Record> pendingCreated_;
        bool HasTrimmedPendingRecords() const { return trimmedRecordCount_ != 0; }
        void InvalidateEventLogTextureTag(ID3D11Texture2D*) {}
        bool ExcludeTiledTexture(ID3D11Texture2D*, const D3D11_TEXTURE2D_DESC* = nullptr);
        void ErasePendingCreatedTexture(ID3D11Texture2D*, bool = false);
        bool TryGetTrimmedMipLevels(ID3D11Resource*, UINT&) const;
        void tryRegister(ID3D11Texture2D& tex2d, bool& reachedMatch) {
            // REGISTRATION
            reachedMatch=true;
        }
        bool canUpload(ID3D11Texture2D& newTex) {
            bool result=false;
            // RESTREAM
            return true;
        }
    };
    // RECORDS
}
using namespace texture_streaming;
struct TextureStreaming {
    MipStreamWorker worker;
    MipStreamWorker& GetStreamWorker() { return worker; }
};
// INVALIDATE

int main() {
    D3D11_SUBRESOURCE_DATA data[12]{};
    TextureStreaming rs;
    auto* instance=&rs;
    auto& worker=rs.worker;
    D3D11_TEXTURE2D_DESC input{};
    const auto* a_desc=&input;
    const auto* a_initialData=data;
    constexpr UINT origMips=12, skip=1;
    for (auto flags : {0u, D3D11_RESOURCE_MISC_RESOURCE_CLAMP}) {
        input.MiscFlags=flags;
        assert(IsDescEligibleForStreaming(input,true,data) && CanSafelySkipMips(input,1,data));
        input.MiscFlags |= D3D11_RESOURCE_MISC_TILED;
        assert(!IsDescEligibleForStreaming(input,true,data) && !IsDescEligibleForStreaming(input,false,nullptr));
        assert(!CanSafelySkipMips(input,1,data));
    }

    // New tiled allocation at a known address, including a previous untrimmed record.
    ID3D11Texture2D liveTex{input};
    auto* a_resource=&liveTex;
    worker.pendingCreated_[a_resource]={0,12};
    EraseStalePendingIfNonTrimmed(instance,0,&a_resource,&input);
    assert(worker.pendingCreated_.empty());
    liveTex.desc.MipLevels=11;
    worker.pendingCreated_[a_resource]={1,11};
    worker.trimmedRecordCount_=1;
    UINT cached=0;
    assert(worker.TryGetTrimmedMipLevels(a_resource,cached) && cached==11);
    auto createView=[&](const D3D11_SHADER_RESOURCE_VIEW_DESC* a_desc) {
        int a_this=0, a_outSRV=0;
        auto func=[](int, auto*, auto* view, int) { return view->Texture2D.MipLevels; };
        // VIEW
        return func(a_this,a_resource,a_desc,a_outSRV);
    };
    D3D11_SHADER_RESOURCE_VIEW_DESC view{};
    assert(createView(&view)==12 && worker.pendingCreated_.empty() && !worker.HasTrimmedPendingRecords());
    worker.pendingCreated_[a_resource]={0,11};
    bool reachedMatch=false;
    worker.tryRegister(liveTex,reachedMatch);
    assert(!reachedMatch && worker.pendingCreated_.empty() && !worker.canUpload(liveTex));
    liveTex.desc.MiscFlags=D3D11_RESOURCE_MISC_RESOURCE_CLAMP;
    worker.tryRegister(liveTex,reachedMatch);
    assert(reachedMatch && createView(&view)==11 && worker.canUpload(liveTex));

    // Another CreateTexture2D hook may return a tiled object for an ordinary BC texture.
    input.MiscFlags=0;
    for (bool substitute : {false,true}) {
        ID3D11Texture2D trimmed, full;
        ID3D11Texture2D* output=nullptr;
        auto** a_outTexture=&output;
        int a_this=0, calls=0;
        auto func=[&](int, auto* d, auto* sub, auto** dst) {
            if (++calls==1) {
                assert(d->Width==1024 && d->MipLevels==11 && sub==data+1);
                trimmed.desc=*d;
                if (substitute) trimmed.desc.MiscFlags=D3D11_RESOURCE_MISC_TILED;
                *dst=&trimmed;
            } else {
                assert(*dst==nullptr && d==&input && sub==data && trimmed.refs==0);
                *dst=&full;
            }
            return 0;
        };
        auto create=[&] {
            // CREATE
            return hr;
        };
        assert(create()==0 && output==(substitute ? &full : &trimmed));
        assert(calls==(substitute ? 2 : 1) && output->refs==1);
    }
    assert(logger::count==1);
}
"""


if __name__ == "__main__":
    unittest.main()
