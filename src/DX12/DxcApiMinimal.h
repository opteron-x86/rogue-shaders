#pragma once

// Minimal MIT-compatible ABI COM interface definitions for Microsoft DirectX Shader Compiler (dxcompiler.dll).
// Allows runtime LoadLibrary("dxcompiler.dll") + GetProcAddress("DxcCreateInstance") without requiring
// the Windows SDK's dxcapi.h header in cross-compile sysroots.

#include <guiddef.h>
#include <objidl.h>
#include <unknwn.h>

#ifndef __DXC_API__
#	define __DXC_API__

#	ifndef DXC_CP_ACP
#		define DXC_CP_ACP 0
#	endif

#	ifndef DXC_CP_UTF16
#		define DXC_CP_UTF16 1200
#	endif

#	ifndef DXC_CP_UTF8
#		define DXC_CP_UTF8 65001
#	endif

using DxcCreateInstanceProc = HRESULT(WINAPI*)(REFCLSID rclsid, REFIID riid, LPVOID* ppv);

// Official DXC CLSIDs
// {6245d6af-66e0-48fd-80b4-4d271796748c}
inline constexpr GUID CLSID_DxcUtils = {
	0x6245d6af, 0x66e0, 0x48fd, { 0x80, 0xb4, 0x4d, 0x27, 0x17, 0x96, 0x74, 0x8c }
};

// {73e22d93-e6ce-47f3-b5bf-f0664f39c1b0}
inline constexpr GUID CLSID_DxcCompiler = {
	0x73e22d93, 0xe6ce, 0x47f3, { 0xb5, 0xbf, 0xf0, 0x66, 0x4f, 0x39, 0xc1, 0xb0 }
};

struct DxcBuffer
{
	LPCVOID Ptr;
	SIZE_T Size;
	UINT Encoding;
};

using DxcText = DxcBuffer;
using IDxcBuffer = DxcBuffer;

struct DxcDefine
{
	LPCWSTR Name;
	LPCWSTR Value;
};

enum DXC_OUT_KIND : UINT32
{
	DXC_OUT_NONE = 0,
	DXC_OUT_OBJECT = 1,
	DXC_OUT_ERRORS = 2,
	DXC_OUT_PDB = 3,
	DXC_OUT_SHADER_HASH = 4,
	DXC_OUT_DISASSEMBLY = 5,
	DXC_OUT_HLSL = 6,
	DXC_OUT_TEXT = 7,
	DXC_OUT_REFLECTION = 8,
	DXC_OUT_ROOT_SIGNATURE = 9,
	DXC_OUT_EXTRA_OUTPUTS = 10,
	DXC_OUT_REMARKS = 11,
	DXC_OUT_TIME_REPORT = 12,
	DXC_OUT_TIME_TRACE = 13,
	DXC_OUT_LAST = DXC_OUT_TIME_TRACE,
	DXC_OUT_NUM_ENUMS,
	DXC_OUT_FORCE_DWORD = 0xFFFFFFFF
};

struct IDxcCompilerArgs;

struct __declspec(uuid("8ba5fb08-5195-40e2-ac58-0d989c3a0102")) IDxcBlob : public IUnknown
{
	virtual LPVOID STDMETHODCALLTYPE GetBufferPointer(void) = 0;
	virtual SIZE_T STDMETHODCALLTYPE GetBufferSize(void) = 0;
};

struct __declspec(uuid("7241d424-2646-4191-97c0-98e96e42fc68")) IDxcBlobEncoding : public IDxcBlob
{
	virtual HRESULT STDMETHODCALLTYPE GetEncoding(_Out_ BOOL* pKnown, _Out_ UINT32* pCodePage) = 0;
};

struct __declspec(uuid("a3f84eab-0faa-497e-a39c-ee6ed60b2d84")) IDxcBlobWide : public IDxcBlobEncoding
{
	virtual LPCWSTR STDMETHODCALLTYPE GetStringPointer(void) = 0;
	virtual SIZE_T STDMETHODCALLTYPE GetStringLength(void) = 0;
};

using IDxcBlobUtf16 = IDxcBlobWide;

struct __declspec(uuid("3da636c9-ba71-4024-a301-30cbf125305b")) IDxcBlobUtf8 : public IDxcBlobEncoding
{
	virtual LPCSTR STDMETHODCALLTYPE GetStringPointer(void) = 0;
	virtual SIZE_T STDMETHODCALLTYPE GetStringLength(void) = 0;
};

struct __declspec(uuid("7f61fc7d-950d-467f-b3e3-3c02fb49187c")) IDxcIncludeHandler : public IUnknown
{
	virtual HRESULT STDMETHODCALLTYPE LoadSource(_In_z_ LPCWSTR pFilename, _COM_Outptr_result_maybenull_ IDxcBlob** ppIncludeSource) = 0;
};

struct __declspec(uuid("cedb484a-d4e9-445a-b991-ca21ca157dc2")) IDxcOperationResult : public IUnknown
{
	virtual HRESULT STDMETHODCALLTYPE GetStatus(_Out_ HRESULT* pStatus) = 0;
	virtual HRESULT STDMETHODCALLTYPE GetResult(_COM_Outptr_result_maybenull_ IDxcBlob** ppResult) = 0;
	virtual HRESULT STDMETHODCALLTYPE GetErrorBuffer(_COM_Outptr_result_maybenull_ IDxcBlobEncoding** ppErrors) = 0;
};

struct __declspec(uuid("58346cda-dde7-4497-9461-6f87af5e0659")) IDxcResult : public IDxcOperationResult
{
	virtual BOOL STDMETHODCALLTYPE HasOutput(_In_ DXC_OUT_KIND dxcOutKind) = 0;
	virtual HRESULT STDMETHODCALLTYPE GetOutput(
		_In_ DXC_OUT_KIND dxcOutKind,
		_In_ REFIID iid,
		_COM_Outptr_opt_result_maybenull_ void** ppvObject,
		_COM_Outptr_ IDxcBlobWide** ppOutputName) = 0;
	virtual UINT32 STDMETHODCALLTYPE GetNumOutputs() = 0;
	virtual DXC_OUT_KIND STDMETHODCALLTYPE GetOutputByIndex(UINT32 Index) = 0;
	virtual DXC_OUT_KIND STDMETHODCALLTYPE PrimaryOutput() = 0;
};

struct __declspec(uuid("4605c4cb-2019-492a-ada4-65f20bb7d67f")) IDxcUtils : public IUnknown
{
	virtual HRESULT STDMETHODCALLTYPE CreateBlobFromBlob(
		_In_ IDxcBlob* pBlob,
		UINT32 offset,
		UINT32 length,
		_COM_Outptr_ IDxcBlob** ppResult) = 0;

	virtual HRESULT STDMETHODCALLTYPE CreateBlobFromPinned(
		_In_bytecount_(size) LPCVOID pData,
		UINT32 size,
		UINT32 codePage,
		_COM_Outptr_ IDxcBlobEncoding** pBlobEncoding) = 0;

	virtual HRESULT STDMETHODCALLTYPE MoveToBlob(
		_In_bytecount_(size) LPCVOID pData,
		IMalloc* pIMalloc,
		UINT32 size,
		UINT32 codePage,
		_COM_Outptr_ IDxcBlobEncoding** pBlobEncoding) = 0;

	virtual HRESULT STDMETHODCALLTYPE CreateBlob(
		_In_bytecount_(size) LPCVOID pData,
		UINT32 size,
		UINT32 codePage,
		_COM_Outptr_ IDxcBlobEncoding** pBlobEncoding) = 0;

	virtual HRESULT STDMETHODCALLTYPE LoadFile(
		_In_z_ LPCWSTR pFileName,
		_In_opt_ UINT32* pCodePage,
		_COM_Outptr_ IDxcBlobEncoding** pBlobEncoding) = 0;

	virtual HRESULT STDMETHODCALLTYPE CreateReadOnlyStreamFromBlob(
		_In_ IDxcBlob* pBlob,
		_COM_Outptr_ IStream** ppStream) = 0;

	virtual HRESULT STDMETHODCALLTYPE CreateDefaultIncludeHandler(
		_COM_Outptr_ IDxcIncludeHandler** ppResult) = 0;

	virtual HRESULT STDMETHODCALLTYPE GetBlobAsUtf8(
		_In_ IDxcBlob* pBlob,
		_COM_Outptr_ IDxcBlobUtf8** pBlobEncoding) = 0;

	virtual HRESULT STDMETHODCALLTYPE GetBlobAsWide(
		_In_ IDxcBlob* pBlob,
		_COM_Outptr_ IDxcBlobWide** pBlobEncoding) = 0;

	virtual HRESULT STDMETHODCALLTYPE GetDxilContainerPart(
		_In_ const DxcBuffer* pShader,
		_In_ UINT32 DxcPart,
		_Outptr_result_nullonfailure_ void** ppPartData,
		_Out_ UINT32* pPartSizeInBytes) = 0;

	virtual HRESULT STDMETHODCALLTYPE CreateReflection(
		_In_ const DxcBuffer* pData,
		REFIID iid,
		void** ppvReflection) = 0;

	virtual HRESULT STDMETHODCALLTYPE BuildArguments(
		_In_opt_z_ LPCWSTR pSourceName,
		_In_opt_z_ LPCWSTR pEntryPoint,
		_In_z_ LPCWSTR pTargetProfile,
		_In_opt_count_(argCount) LPCWSTR* pArguments,
		_In_ UINT32 argCount,
		_In_count_(defineCount) const DxcDefine* pDefines,
		_In_ UINT32 defineCount,
		_COM_Outptr_ IDxcCompilerArgs** ppArgs) = 0;

	virtual HRESULT STDMETHODCALLTYPE GetPDBContents(
		_In_ IDxcBlob* pPDBBlob,
		_COM_Outptr_ IDxcBlob** ppHash,
		_COM_Outptr_ IDxcBlob** ppContainer) = 0;
};

struct __declspec(uuid("228b4687-5a6a-4730-900c-9702b2203f54")) IDxcCompiler3 : public IUnknown
{
	virtual HRESULT STDMETHODCALLTYPE Compile(
		_In_ const DxcBuffer* pSource,
		_In_opt_count_(argCount) LPCWSTR* pArguments,
		_In_ UINT32 argCount,
		_In_opt_ IDxcIncludeHandler* pIncludeHandler,
		_In_ REFIID riid,
		_Out_ LPVOID* ppResult) = 0;

	virtual HRESULT STDMETHODCALLTYPE Disassemble(
		_In_ const DxcBuffer* pObject,
		_In_ REFIID riid,
		_Out_ LPVOID* ppResult) = 0;
};

#endif  // __DXC_API__
